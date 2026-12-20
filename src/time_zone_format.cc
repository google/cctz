// Copyright 2016 Google Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//   https://www.apache.org/licenses/LICENSE-2.0
//
//   Unless required by applicable law or agreed to in writing, software
//   distributed under the License is distributed on an "AS IS" BASIS,
//   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
//   See the License for the specific language governing permissions and
//   limitations under the License.

#if !defined(HAS_STRPTIME)
# if defined(_MSC_VER) || defined(__MINGW32__) || defined(__VXWORKS__)
#  define HAS_STRPTIME 0
# else
#  define HAS_STRPTIME 1  // Assume everyone else has strptime().
# endif
#endif

#if HAS_STRPTIME
# if !defined(_XOPEN_SOURCE) && !defined(__FreeBSD__) && !defined(__OpenBSD__) && \
     !defined(__APPLE__)
#  define _XOPEN_SOURCE 500  // Exposes definitions for SUSv2 (UNIX 98).
# endif
#endif

#include "cctz/time_zone.h"

// Include time.h directly since, by C++ standards, ctime doesn't have to
// declare strptime.
#include <time.h>

#include <cassert>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>
#if !HAS_STRPTIME
#include <iomanip>
#include <sstream>
#endif

#include "cctz/civil_time.h"
#include "time_zone_if.h"

namespace cctz {
namespace detail {

namespace {

// The ctype functions have undefined behavior for negative char values,
// so these helpers ensure the argument is always in the unsigned-char domain.
bool isdigit(char ch) {
  return std::isdigit(static_cast<unsigned char>(ch)) != 0;
}

bool isspace(char ch) {
  return std::isspace(static_cast<unsigned char>(ch)) != 0;
}

#if !HAS_STRPTIME
// Build a strptime() using C++11's std::get_time().
char* strptime(const char* s, const char* fmt, std::tm* tm) {
  std::istringstream input(s);
  input >> std::get_time(tm, fmt);
  if (input.fail()) return nullptr;
  return const_cast<char*>(s) +
         (input.eof() ? strlen(s) : static_cast<std::size_t>(input.tellg()));
}
#endif

// Convert a cctz::weekday to a tm_wday value (0-6, Sunday = 0).
int ToTmWday(weekday wd) {
  switch (wd) {
    case weekday::sunday:
      return 0;
    case weekday::monday:
      return 1;
    case weekday::tuesday:
      return 2;
    case weekday::wednesday:
      return 3;
    case weekday::thursday:
      return 4;
    case weekday::friday:
      return 5;
    case weekday::saturday:
      return 6;
  }
  return 0; /*NOTREACHED*/
}

// Convert a tm_wday value (0-6, Sunday = 0) to a cctz::weekday.
weekday FromTmWday(int tm_wday) {
  switch (tm_wday) {
    case 0:
      return weekday::sunday;
    case 1:
      return weekday::monday;
    case 2:
      return weekday::tuesday;
    case 3:
      return weekday::wednesday;
    case 4:
      return weekday::thursday;
    case 5:
      return weekday::friday;
    case 6:
      return weekday::saturday;
  }
  return weekday::sunday; /*NOTREACHED*/
}

std::tm ToTM(const time_zone::absolute_lookup& al) {
  std::tm tm{};
  tm.tm_sec = al.cs.second();
  tm.tm_min = al.cs.minute();
  tm.tm_hour = al.cs.hour();
  tm.tm_mday = al.cs.day();
  tm.tm_mon = al.cs.month() - 1;

  // Saturate tm.tm_year in cases of over/underflow.
  if (al.cs.year() < std::numeric_limits<int>::min() + 1900) {
    tm.tm_year = std::numeric_limits<int>::min();
  } else if (al.cs.year() - 1900 > std::numeric_limits<int>::max()) {
    tm.tm_year = std::numeric_limits<int>::max();
  } else {
    tm.tm_year = static_cast<int>(al.cs.year() - 1900);
  }

  tm.tm_wday = ToTmWday(get_weekday(al.cs));
  tm.tm_yday = get_yearday(al.cs) - 1;
  tm.tm_isdst = al.is_dst ? 1 : 0;
  return tm;
}

// Returns the week of the year [0:53] given a civil day and the day on
// which weeks are defined to start.
int ToWeek(const civil_day& cd, weekday week_start) {
  const civil_day d(cd.year() % 400, cd.month(), cd.day());
  return static_cast<int>((d - prev_weekday(civil_year(d), week_start)) / 7);
}

const char kDigits[] = "0123456789";

// Formats a 64-bit integer in the given field width.  Note that it is up
// to the caller of Format64() [and Format02d()/FormatOffset()] to ensure
// that there is sufficient space before ep to hold the conversion.
char* Format64(char* ep, int width, std::int_fast64_t v) {
  using UInt = std::make_unsigned<std::int_fast64_t>::type;
  bool neg = false;
  UInt u;
  if (v < 0) {
    --width;
    neg = true;
    // Avoid signed overflow when negating the minimum value.
    u = static_cast<UInt>(-(v + 1)) + 1u;
  } else {
    u = static_cast<UInt>(v);
  }
  while (u >= 100) {
    const unsigned r = static_cast<unsigned>(u % 100);
    *--ep = kDigits[r % 10];
    *--ep = kDigits[r / 10];
    u /= 100;
    width -= 2;
  }
  if (u >= 10) {
    const unsigned r = static_cast<unsigned>(u);
    *--ep = kDigits[r % 10];
    *--ep = kDigits[r / 10];
    width -= 2;
  } else {
    --width;
    *--ep = kDigits[static_cast<std::size_t>(u)];
  }
  while (--width >= 0) *--ep = '0';  // zero pad
  if (neg) *--ep = '-';
  return ep;
}

// Formats [0 .. 99] as %02d.
char* Format02d(char* ep, int v) {
  const unsigned u = static_cast<unsigned>(v);
  *--ep = kDigits[u % 10];
  *--ep = kDigits[(u / 10) % 10];
  return ep;
}

// Formats a UTC offset, like +00:00.
char* FormatOffset(char* ep, int offset, const char* mode) {
  // TODO: Follow the RFC3339 "Unknown Local Offset Convention" and
  // generate a "negative zero" when we're formatting a zero offset
  // as the result of a failed load_time_zone().
  char sign = '+';
  if (offset < 0) {
    offset = -offset;  // bounded by -25h so no overflow
    sign = '-';
  }
  const int seconds = offset % 60;
  const int minutes = (offset /= 60) % 60;
  const int hours = offset /= 60;
  const char sep = mode[0];
  const bool ext = (sep != '\0' && mode[1] == '*');
  const bool ccc = (ext && mode[2] == ':');
  if (ext && (!ccc || seconds != 0)) {
    ep = Format02d(ep, seconds);
    *--ep = sep;
  } else {
    // If we're not rendering seconds, sub-minute negative offsets
    // should get a positive sign (e.g., offset=-10s => "+00:00").
    if (hours == 0 && minutes == 0) sign = '+';
  }
  if (!ccc || minutes != 0 || seconds != 0) {
    ep = Format02d(ep, minutes);
    if (sep != '\0') *--ep = sep;
  }
  ep = Format02d(ep, hours);  // bounded by 26h so fits in two digits
  *--ep = sign;
  return ep;
}

#if defined(__GNUC__) || defined(__clang__)
#define CCTZ_FORMAT_COLD __attribute__((noinline))
#elif defined(_MSC_VER)
#define CCTZ_FORMAT_COLD __declspec(noinline)
#else
#define CCTZ_FORMAT_COLD
#endif

// Small stack-backed output buffer avoiding repeated std::string growth checks
// and reallocations for typical format() outputs. Outputs longer than the SSO
// capacity allocate once in finish(), or spill to out_ on overflow / FormatTM.
class FormatBuffer {
 public:
  FormatBuffer() = default;
  FormatBuffer(const FormatBuffer&) = delete;
  FormatBuffer& operator=(const FormatBuffer&) = delete;

  void push_back(char ch) {
    if (avail_ != 0) {
      *pos_++ = ch;
      --avail_;
      return;
    }
    push_back_slow(ch);
  }

  void append(const char* data, std::size_t len) {
    if (len == 0) return;
    if (len <= avail_) {
      char* dst = pos_;
      pos_ += len;
      avail_ -= len;
      if (len <= 16) {
        for (std::size_t i = 0; i < len; ++i) dst[i] = data[i];
      } else {
        std::memcpy(dst, data, len);
      }
      return;
    }
    append_slow(data, len);
  }

  void append(const char* first, const char* last) {
    append(first, static_cast<std::size_t>(last - first));
  }

  void append(const char* str) { append(str, std::strlen(str)); }

  std::string* spill() {
    if (!spilled_) spill_to_out(0);
    return &out_;
  }

  std::string finish() {
    if (!spilled_) {
      return std::string(buf_, static_cast<std::size_t>(pos_ - buf_));
    }
    return std::move(out_);
  }

 private:
  void spill_to_out(std::size_t extra) {
    const std::size_t used = static_cast<std::size_t>(pos_ - buf_);
    if (extra != 0 && extra <= out_.max_size() - used) {
      out_.reserve(used + extra);
    }
    if (used != 0) out_.assign(buf_, used);
    avail_ = 0;
    spilled_ = true;
  }

  CCTZ_FORMAT_COLD void push_back_slow(char ch) {
    if (!spilled_) spill_to_out(1);
    out_.push_back(ch);
  }

  CCTZ_FORMAT_COLD void append_slow(const char* data, std::size_t len) {
    if (!spilled_) spill_to_out(len);
    out_.append(data, len);
  }

  char buf_[256];
  char* pos_ = buf_;
  std::size_t avail_ = sizeof(buf_);
  std::string out_{};
  bool spilled_ = false;
};

#undef CCTZ_FORMAT_COLD

// Formats a std::tm using strftime(3).
void FormatTM(std::string* out, const std::string& fmt, const std::tm& tm) {
  // We assume that 16 times the length of the format string will
  // be sufficient to store the result.  The extreme case appears
  // to be "%c" (2 chars), which, in the POSIX locale, produces
  // "Thu Jan 1 00:00:00 1970" (24 chars).
  auto out_size = out->size();
  auto buf_size = (16 * fmt.size()) + 1;
  out->resize(out_size + buf_size);
  auto len = strftime(&(*out)[out_size], buf_size, fmt.c_str(), &tm);
  out->resize(out_size + len);
}

// Used for %E#S/%E#f specifiers and for data values in parse().
template <typename T>
const char* ParseInt(const char* dp, int width, T min, T max, T* vp) {
  if (dp != nullptr) {
    const T kmin = std::numeric_limits<T>::min();
    bool erange = false;
    bool neg = false;
    T value = 0;
    if (*dp == '-') {
      neg = true;
      if (width <= 0 || --width != 0) {
        ++dp;
      } else {
        dp = nullptr;  // width was 1
      }
    }
    if (const char* const bp = dp) {
      while (const char* cp = strchr(kDigits, *dp)) {
        int d = static_cast<int>(cp - kDigits);
        if (d >= 10) break;
        if (value < kmin / 10) {
          erange = true;
          break;
        }
        value *= 10;
        if (value < kmin + d) {
          erange = true;
          break;
        }
        value -= d;
        dp += 1;
        if (width > 0 && --width == 0) break;
      }
      if (dp != bp && !erange && (neg || value != kmin)) {
        if (!neg || value != 0) {
          if (!neg) value = -value;  // make positive
          if (min <= value && value <= max) {
            *vp = value;
          } else {
            dp = nullptr;
          }
        } else {
          dp = nullptr;
        }
      } else {
        dp = nullptr;
      }
    }
  }
  return dp;
}

// The number of base-10 digits that can be represented by a signed 64-bit
// integer.  That is, 10^kDigits10_64 <= 2^63 - 1 < 10^(kDigits10_64 + 1).
const int kDigits10_64 = 18;

// 10^n for everything that can be represented by a signed 64-bit integer.
const std::int_fast64_t kExp10[kDigits10_64 + 1] = {
    1,
    10,
    100,
    1000,
    10000,
    100000,
    1000000,
    10000000,
    100000000,
    1000000000,
    10000000000,
    100000000000,
    1000000000000,
    10000000000000,
    100000000000000,
    1000000000000000,
    10000000000000000,
    100000000000000000,
    1000000000000000000,
};

}  // namespace

// Uses strftime(3) to format the given Time.  The following extended format
// specifiers are also supported:
//
//   - %Ez  - RFC3339-compatible numeric UTC offset (+hh:mm or -hh:mm)
//   - %E*z - Full-resolution numeric UTC offset (+hh:mm:ss or -hh:mm:ss)
//   - %E#S - Seconds with # digits of fractional precision
//   - %E*S - Seconds with full fractional precision (a literal '*')
//   - %E4Y - Four-character years (-999 ... -001, 0000, 0001 ... 9999)
//   - %ET  - The RFC3339 "date-time" separator "T"
//
// The standard specifiers from RFC3339_* (%Y, %m, %d, %H, %M, and %S) are
// handled internally for performance reasons.  strftime(3) is slow due to
// a POSIX requirement to respect changes to ${TZ}.
//
// The TZ/GNU %s extension is handled internally because strftime() has
// to use mktime() to generate it, and that assumes the local time zone.
//
// We also handle the %z and %Z specifiers to accommodate platforms that do
// not support the tm_gmtoff and tm_zone extensions to std::tm.
//
// Requires that zero() <= fs < seconds(1).
std::string format(const std::string& format, const time_point<seconds>& tp,
                   const detail::femtoseconds& fs, const time_zone& tz) {
  if (format.empty()) return std::string();

  const char* const begin = format.data();
  const char* cur = begin;
  const char* const end = begin + format.size();
  if (*cur != '%') {
    const char* pct = static_cast<const char*>(
        std::memchr(cur + 1, '%', static_cast<std::size_t>(end - (cur + 1))));
    if (pct == nullptr) return format;
    cur = pct;
  }

  const time_zone::absolute_lookup al = tz.lookup(tp);
  FormatBuffer result;
  if (cur != begin) result.append(begin, cur);
  std::tm tm;
  bool have_tm = false;
  auto format_tm = [&](const char* first, const char* last) {
    if (!have_tm) {
      tm = ToTM(al);
      have_tm = true;
    }
    FormatTM(result.spill(), std::string(first, last), tm);
  };

  // Scratch buffer for internal conversions.
  char buf[6 + (kDigits10_64 + 2)];  // enough for longest conversion (%F)
  char* const ep = buf + sizeof(buf);
  char* bp;  // works back from ep

  // Maintain three, disjoint subsequences that span format.
  //   [format.begin() ... pending) : already formatted into result
  //   [pending ... cur) : formatting pending, but no internal cases
  //   [cur ... format.end()) : unexamined
  const char* pending = cur;

  while (cur != end) {  // while something is unexamined
    // Moves cur to the next percent sign.
    if (pending == cur) {
      // No unhandled specifier is pending, so copy ordinary text directly
      // (including any embedded NUL bytes).
      if (*cur != '%') {
        if (cur + 1 == end || cur[1] == '%') {
          result.push_back(*cur++);
        } else {
          const char* const start = cur;
          const char* pct = static_cast<const char*>(std::memchr(
              cur + 2, '%', static_cast<std::size_t>(end - (cur + 2))));
          cur = (pct != nullptr) ? pct : end;
          result.append(start, cur);
        }
        pending = cur;
        if (cur == end) break;
      }
    } else {
      const char* scan_end = (end - cur > 16) ? cur + 16 : end;
      while (cur != scan_end && *cur != '%' && *cur != '\0') ++cur;
      if (cur != end && *cur != '%' && *cur != '\0') {
        const char* pct = static_cast<const char*>(
            std::memchr(cur, '%', static_cast<std::size_t>(end - cur)));
        const char* stop = (pct != nullptr) ? pct : end;
        const char* nul = static_cast<const char*>(
            std::memchr(cur, '\0', static_cast<std::size_t>(stop - cur)));
        cur = (nul != nullptr) ? nul : stop;
      }
      if (cur != end && *cur == '\0') {
        format_tm(pending, cur);
        result.push_back('\0');
        pending = ++cur;
        continue;
      }
      format_tm(pending, cur);
      pending = cur;
      if (cur == end) break;
    }

    // Span the sequential percent signs.
    if (cur + 1 != end && cur[1] != '%') {
      ++cur;
    } else {
      while (cur != end && *cur == '%') ++cur;
      // Copy out one percent for every matched pair, then skip those pairs.
      const std::size_t escaped = static_cast<std::size_t>(cur - pending) / 2;
      result.append(pending, escaped);
      pending += escaped * 2;
      // Also copy out a single trailing percent.
      if (pending != cur && cur == end) {
        result.push_back(*pending++);
      }
      // Loop unless an unescaped percent remains before a specifier.
      if (pending == cur) continue;
    }

    // Simple specifiers that we handle ourselves.
    bool handled = true;
    switch (*cur) {
      case '\0':
        // Because we allow NULs in the format string, we must give
        // some meaning to the "%\0" specifier.  We choose the common
        // (but undefined) strftime() behavior of echoing unknown
        // specifiers.
        result.push_back('%');
        result.push_back('\0');
        break;
      case 'Y':
        // This avoids the tm.tm_year overflow problem for %Y, however
        // tm.tm_year will still be used by other specifiers like %D.
        bp = Format64(ep, 0, al.cs.year());
        result.append(bp, ep);
        break;
      case 'm':
        bp = Format02d(ep, al.cs.month());
        result.append(bp, ep);
        break;
      case 'd':
      case 'e':
        bp = Format02d(ep, al.cs.day());
        if (*cur == 'e' && *bp == '0') *bp = ' ';  // for Windows
        result.append(bp, ep);
        break;
      case 'F':
        bp = Format02d(ep, al.cs.day());
        *--bp = '-';
        bp = Format02d(bp, al.cs.month());
        *--bp = '-';
        bp = Format64(bp, 0, al.cs.year());
        result.append(bp, ep);
        break;
      case 'U':
        bp = Format02d(ep, ToWeek(civil_day(al.cs), weekday::sunday));
        result.append(bp, ep);
        break;
      case 'u': {
        const int wday = have_tm ? tm.tm_wday : ToTmWday(get_weekday(al.cs));
        result.push_back(kDigits[wday ? wday : 7]);
        break;
      }
      case 'W':
        bp = Format02d(ep, ToWeek(civil_day(al.cs), weekday::monday));
        result.append(bp, ep);
        break;
      case 'w':
        result.push_back(
            kDigits[have_tm ? tm.tm_wday : ToTmWday(get_weekday(al.cs))]);
        break;
      case 'H':
        bp = Format02d(ep, al.cs.hour());
        result.append(bp, ep);
        break;
      case 'M':
        bp = Format02d(ep, al.cs.minute());
        result.append(bp, ep);
        break;
      case 'S':
        bp = Format02d(ep, al.cs.second());
        result.append(bp, ep);
        break;
      case 'T':
        bp = Format02d(ep, al.cs.second());
        *--bp = ':';
        bp = Format02d(bp, al.cs.minute());
        *--bp = ':';
        bp = Format02d(bp, al.cs.hour());
        result.append(bp, ep);
        break;
      case 'z':
        bp = FormatOffset(ep, al.offset, "");
        result.append(bp, ep);
        break;
      case 'Z':
        result.append(al.abbr);
        break;
      case 's':
        bp = Format64(ep, 0, ToUnixSeconds(tp));
        result.append(bp, ep);
        break;
      default:
        handled = false;
        break;
    }
    if (handled) {
      pending = ++cur;
      continue;
    }

    // More complex specifiers that we handle ourselves.
    if (*cur == ':' && cur + 1 != end) {
      if (*(cur + 1) == 'z') {
        // Formats %:z.
        bp = FormatOffset(ep, al.offset, ":");
        result.append(bp, ep);
        pending = cur += 2;
        continue;
      }
      if (*(cur + 1) == ':' && cur + 2 != end) {
        if (*(cur + 2) == 'z') {
          // Formats %::z.
          bp = FormatOffset(ep, al.offset, ":*");
          result.append(bp, ep);
          pending = cur += 3;
          continue;
        }
        if (*(cur + 2) == ':' && cur + 3 != end) {
          if (*(cur + 3) == 'z') {
            // Formats %:::z.
            bp = FormatOffset(ep, al.offset, ":*:");
            result.append(bp, ep);
            pending = cur += 4;
            continue;
          }
        }
      }
    }

    // Loop if there is no E modifier.
    if (*cur != 'E' || ++cur == end) continue;

    // Format our extensions.
    if (*cur == 'T') {
      // Formats %ET.
      result.push_back('T');
      pending = ++cur;
    } else if (*cur == 'z') {
      // Formats %Ez.
      bp = FormatOffset(ep, al.offset, ":");
      result.append(bp, ep);
      pending = ++cur;
    } else if (*cur == '*' && cur + 1 != end && *(cur + 1) == 'z') {
      // Formats %E*z.
      bp = FormatOffset(ep, al.offset, ":*");
      result.append(bp, ep);
      pending = cur += 2;
    } else if (*cur == '*' && cur + 1 != end &&
               (*(cur + 1) == 'S' || *(cur + 1) == 'f')) {
      // Formats %E*S or %E*f.
      char* cp = ep;
      const std::int_fast64_t count = fs.count();
      if (count == 0) {
        bp = cp;
      } else {
        int digits = 15;
        std::int_fast64_t f = count;
        if (f > 0 && f % 1000000 == 0) {
          // Peel trailing zero groups so ns/us/ms values skip extra digits.
          f /= 1000000;
          digits = 9;
          while (digits > 3 && f % 1000 == 0) {
            f /= 1000;
            digits -= 3;
          }
        }
        bp = Format64(cp, digits, f);
        while (cp != bp && cp[-1] == '0') --cp;
      }
      switch (*(cur + 1)) {
        case 'S':
          if (cp != bp) *--bp = '.';
          bp = Format02d(bp, al.cs.second());
          break;
        case 'f':
          if (cp == bp) *--bp = '0';
          break;
      }
      result.append(bp, cp);
      pending = cur += 2;
    } else if (*cur == '4' && cur + 1 != end && *(cur + 1) == 'Y') {
      // Formats %E4Y.
      bp = Format64(ep, 4, al.cs.year());
      result.append(bp, ep);
      pending = cur += 2;
    } else if (isdigit(*cur)) {
      // Possibly found %E#S or %E#f.
      int n = 0;
      const char* np = cur;
      while (np != end && *np >= '0' && *np <= '9') {
        n = n * 10 + (*np - '0');
        if (n > 1024) break;
        ++np;
      }
      if (n <= 1024 && np != end && (*np == 'S' || *np == 'f')) {
        // Formats %E#S or %E#f.
        bp = ep;
        if (n > 0) {
          if (n > kDigits10_64) n = kDigits10_64;
          bp = Format64(bp, n,
                        (n > 15) ? fs.count() * kExp10[n - 15]
                                 : fs.count() / kExp10[15 - n]);
          if (*np == 'S') *--bp = '.';
        }
        if (*np == 'S') bp = Format02d(bp, al.cs.second());
        result.append(bp, ep);
        pending = cur = ++np;
      }
    }
  }

  // Formats any remaining data.
  if (pending != end) {
    format_tm(pending, end);
  }

  return result.finish();
}

namespace {

const char* ParseOffset(const char* dp, const char* mode, int* offset) {
  if (dp != nullptr) {
    const char first = *dp++;
    if (first == '+' || first == '-') {
      char sep = mode[0];
      int hours = 0;
      int minutes = 0;
      int seconds = 0;
      const char* ap = ParseInt(dp, 2, 0, 23, &hours);
      if (ap != nullptr && ap - dp == 2) {
        dp = ap;
        if (sep != '\0' && *ap == sep) ++ap;
        const char* bp = ParseInt(ap, 2, 0, 59, &minutes);
        if (bp != nullptr && bp - ap == 2) {
          dp = bp;
          if (sep != '\0' && *bp == sep) ++bp;
          const char* cp = ParseInt(bp, 2, 0, 59, &seconds);
          if (cp != nullptr && cp - bp == 2) dp = cp;
        }
        *offset = ((hours * 60 + minutes) * 60) + seconds;
        if (first == '-') *offset = -*offset;
      } else {
        dp = nullptr;
      }
    } else if (first == 'Z' || first == 'z') {  // Zulu
      *offset = 0;
    } else {
      dp = nullptr;
    }
  }
  return dp;
}

const char* ParseZone(const char* dp, std::string* zone) {
  zone->clear();
  if (dp != nullptr) {
    while (*dp != '\0' && !isspace(*dp)) zone->push_back(*dp++);
    if (zone->empty()) dp = nullptr;
  }
  return dp;
}

const char* ParseSubSeconds(const char* dp, detail::femtoseconds* subseconds) {
  if (dp != nullptr) {
    std::int_fast64_t v = 0;
    std::int_fast64_t exp = 0;
    const char* const bp = dp;
    while (const char* cp = strchr(kDigits, *dp)) {
      int d = static_cast<int>(cp - kDigits);
      if (d >= 10) break;
      if (exp < 15) {
        exp += 1;
        v *= 10;
        v += d;
      }
      ++dp;
    }
    if (dp != bp) {
      v *= kExp10[15 - exp];
      *subseconds = detail::femtoseconds(v);
    } else {
      dp = nullptr;
    }
  }
  return dp;
}

// Parses a string into a std::tm using strptime(3).
const char* ParseTM(const char* dp, const char* fmt, std::tm* tm) {
  if (dp != nullptr) {
    dp = strptime(dp, fmt, tm);
  }
  return dp;
}

// Sets year, tm_mon and tm_mday given the year, week_num, and tm_wday,
// and the day on which weeks are defined to start.  Returns false if year
// would need to move outside its bounds.
bool FromWeek(int week_num, weekday week_start, year_t* year, std::tm* tm) {
  const civil_year y(*year % 400);
  civil_day cd = prev_weekday(y, week_start);  // week 0
  cd = next_weekday(cd - 1, FromTmWday(tm->tm_wday)) + (week_num * 7);
  if (const year_t shift = cd.year() - y.year()) {
    if (shift > 0) {
      if (*year > std::numeric_limits<year_t>::max() - shift) return false;
    } else {
      if (*year < std::numeric_limits<year_t>::min() - shift) return false;
    }
    *year += shift;
  }
  tm->tm_mon = cd.month() - 1;
  tm->tm_mday = cd.day();
  return true;
}

}  // namespace

// Uses strptime(3) to parse the given input.  Supports the same extended
// format specifiers as format(), although %E#S and %E*S are treated
// identically (and similarly for %E#f and %E*f).  %Ez and %E*z also accept
// the same inputs. %ET accepts either 'T' or 't'.
//
// The standard specifiers from RFC3339_* (%Y, %m, %d, %H, %M, and %S) are
// handled internally so that we can normally avoid strptime() altogether
// (which is particularly helpful when the native implementation is broken).
//
// The TZ/GNU %s extension is handled internally because strptime() has to
// use localtime_r() to generate it, and that assumes the local time zone.
//
// We also handle the %z specifier to accommodate platforms that do not
// support the tm_gmtoff extension to std::tm.  %Z is parsed but ignored.
bool parse(const std::string& format, const std::string& input,
           const time_zone& tz, time_point<seconds>* sec,
           detail::femtoseconds* fs, std::string* err) {
#if !defined(__cpp_lib_chrono) || __cpp_lib_chrono < 201907L
  // Assert that the std::chrono::system_clock epoch is the Unix epoch.
  // This is required by C++20, but was also ubiquitous before that.
  // We use this in join_seconds() to simplify overflow detection.
  assert(std::chrono::system_clock::from_time_t(0).time_since_epoch() ==
         std::chrono::system_clock::duration::zero());
#endif

  // The unparsed input.  Even though we allow NULs in input, and
  // match them against corresponding NULs in format, we depend on
  // *edata being a NUL so that we can call strptime().  This also
  // makes our handling of input easier.
  const char* data = input.c_str();  // NUL terminated
  const char* const edata = data + input.size();

  // Skips leading whitespace.
  while (isspace(*data)) ++data;

  const year_t kyearmax = std::numeric_limits<year_t>::max();
  const year_t kyearmin = std::numeric_limits<year_t>::min();

  // Sets default values for unspecified fields.
  bool saw_year = false;
  year_t year = 1970;
  std::tm tm{};
  tm.tm_year = 1970 - 1900;
  tm.tm_mon = 1 - 1;  // Jan
  tm.tm_mday = 1;
  tm.tm_hour = 0;
  tm.tm_min = 0;
  tm.tm_sec = 0;
  tm.tm_wday = 4;  // Thu
  tm.tm_yday = 0;
  tm.tm_isdst = 0;
  auto subseconds = detail::femtoseconds::zero();
  bool saw_offset = false;
  int offset = 0;  // No offset from passed tz.
  std::string zone = "UTC";

  // Even though we allow NULs in format, and match them against
  // corresponding NULs in input, we simplify its handling by also
  // ensuring that *efmt is a NUL.
  const char* fmt = format.c_str();  // NUL terminated
  const char* const efmt = fmt + format.size();
  bool twelve_hour = false;
  bool afternoon = false;
  int week_num = -1;
  weekday week_start = weekday::sunday;

  bool saw_percent_s = false;
  std::int_fast64_t percent_s = 0;

  // Steps through format, one specifier at a time.
  while (data != nullptr && fmt != efmt) {
    if (isspace(*fmt)) {
      while (isspace(*data)) ++data;
      while (isspace(*++fmt)) continue;
      continue;
    }

    if (*fmt != '%') {
      if (data != edata && *data == *fmt) {
        ++data;
        ++fmt;
      } else {
        data = nullptr;
      }
      continue;
    }

    const char* const percent = fmt;
    if (++fmt == efmt) {
      data = nullptr;
      continue;
    }
    switch (*fmt++) {
      case '\0':
        // Because we allow NULs in the format string, we must give
        // some meaning to the "%\0" specifier.  We choose the common
        // (but undefined) strptime() behavior of failing on unknown
        // specifiers.
        data = nullptr;
        continue;
      case 'Y':
        // Symmetrically with format(), directly handing %Y avoids the
        // tm.tm_year overflow problem.  However, tm.tm_year will still be
        // used by other specifiers like %D.
        data = ParseInt(data, 0, kyearmin, kyearmax, &year);
        if (data != nullptr) saw_year = true;
        continue;
      case 'm':
        data = ParseInt(data, 2, 1, 12, &tm.tm_mon);
        if (data != nullptr) tm.tm_mon -= 1;
        week_num = -1;
        continue;
      case 'd':
      case 'e':
        data = ParseInt(data, 2, 1, 31, &tm.tm_mday);
        week_num = -1;
        continue;
      case 'F':
        data = ParseInt(data, 0, kyearmin, kyearmax, &year);
        if (data != nullptr) {
          saw_year = true;
          data = (*data == '-' ? data + 1 : nullptr);
        }
        data = ParseInt(data, 2, 1, 12, &tm.tm_mon);
        if (data != nullptr) {
          tm.tm_mon -= 1;
          data = (*data == '-' ? data + 1 : nullptr);
        }
        data = ParseInt(data, 2, 1, 31, &tm.tm_mday);
        week_num = -1;
        continue;
      case 'U':
        data = ParseInt(data, 0, 0, 53, &week_num);
        week_start = weekday::sunday;
        continue;
      case 'W':
        data = ParseInt(data, 0, 0, 53, &week_num);
        week_start = weekday::monday;
        continue;
      case 'u':
        data = ParseInt(data, 0, 1, 7, &tm.tm_wday);
        if (data != nullptr) tm.tm_wday %= 7;
        continue;
      case 'w':
        data = ParseInt(data, 0, 0, 6, &tm.tm_wday);
        continue;
      case 'H':
        data = ParseInt(data, 2, 0, 23, &tm.tm_hour);
        twelve_hour = false;
        continue;
      case 'M':
        data = ParseInt(data, 2, 0, 59, &tm.tm_min);
        continue;
      case 'S':
        data = ParseInt(data, 2, 0, 60, &tm.tm_sec);
        continue;
      case 'T':
        data = ParseInt(data, 2, 0, 23, &tm.tm_hour);
        twelve_hour = false;
        data = (data != nullptr && *data == ':' ? data + 1 : nullptr);
        data = ParseInt(data, 2, 0, 59, &tm.tm_min);
        data = (data != nullptr && *data == ':' ? data + 1 : nullptr);
        data = ParseInt(data, 2, 0, 60, &tm.tm_sec);
        continue;
      case 'I':
      case 'l':
      case 'r':  // probably uses %I
        twelve_hour = true;
        break;
      case 'R':  // uses %H
      case 'c':  // probably uses %H
      case 'X':  // probably uses %H
        twelve_hour = false;
        break;
      case 'z':
        data = ParseOffset(data, "", &offset);
        if (data != nullptr) saw_offset = true;
        continue;
      case 'Z':  // ignored; zone abbreviations are ambiguous
        data = ParseZone(data, &zone);
        continue;
      case 's':
        data = ParseInt(data, 0,
                        std::numeric_limits<std::int_fast64_t>::min(),
                        std::numeric_limits<std::int_fast64_t>::max(),
                        &percent_s);
        if (data != nullptr) saw_percent_s = true;
        continue;
      case ':':
        if (fmt[0] == 'z' ||
            (fmt[0] == ':' &&
             (fmt[1] == 'z' || (fmt[1] == ':' && fmt[2] == 'z')))) {
          data = ParseOffset(data, ":", &offset);
          if (data != nullptr) saw_offset = true;
          fmt += (fmt[0] == 'z') ? 1 : (fmt[1] == 'z') ? 2 : 3;
          continue;
        }
        break;
      case '%':
        data = (*data == '%' ? data + 1 : nullptr);
        continue;
      case 'E':
        if (fmt[0] == 'T') {
          if (*data == 'T' || *data == 't') {
            ++data;
            ++fmt;
          } else {
            data = nullptr;
          }
          continue;
        }
        if (fmt[0] == 'z' || (fmt[0] == '*' && fmt[1] == 'z')) {
          data = ParseOffset(data, ":", &offset);
          if (data != nullptr) saw_offset = true;
          fmt += (fmt[0] == 'z') ? 1 : 2;
          continue;
        }
        if (fmt[0] == '*' && fmt[1] == 'S') {
          data = ParseInt(data, 2, 0, 60, &tm.tm_sec);
          if (data != nullptr && *data == '.') {
            data = ParseSubSeconds(data + 1, &subseconds);
          }
          fmt += 2;
          continue;
        }
        if (fmt[0] == '*' && fmt[1] == 'f') {
          if (data != nullptr && isdigit(*data)) {
            data = ParseSubSeconds(data, &subseconds);
          }
          fmt += 2;
          continue;
        }
        if (fmt[0] == '4' && fmt[1] == 'Y') {
          const char* bp = data;
          data = ParseInt(data, 4, year_t{-999}, year_t{9999}, &year);
          if (data != nullptr) {
            if (data - bp == 4) {
              saw_year = true;
            } else {
              data = nullptr;  // stopped too soon
            }
          }
          fmt += 2;
          continue;
        }
        if (isdigit(*fmt)) {
          int n = 0;  // value ignored
          if (const char* np = ParseInt(fmt, 0, 0, 1024, &n)) {
            if (*np == 'S') {
              data = ParseInt(data, 2, 0, 60, &tm.tm_sec);
              if (data != nullptr && *data == '.') {
                data = ParseSubSeconds(data + 1, &subseconds);
              }
              fmt = ++np;
              continue;
            }
            if (*np == 'f') {
              if (data != nullptr && isdigit(*data)) {
                data = ParseSubSeconds(data, &subseconds);
              }
              fmt = ++np;
              continue;
            }
          }
        }
        if (*fmt == 'c') twelve_hour = false;  // probably uses %H
        if (*fmt == 'X') twelve_hour = false;  // probably uses %H
        if (*fmt != '\0') ++fmt;
        break;
      case 'O':
        if (*fmt == 'H') twelve_hour = false;
        if (*fmt == 'I') twelve_hour = true;
        if (*fmt != '\0') ++fmt;
        break;
    }

    // Parses the current specifier.
    const char* const orig_data = data;
    std::string spec(percent, fmt);
    data = ParseTM(data, spec.c_str(), &tm);

    // If we successfully parsed %p we need to remember whether the result
    // was AM or PM so that we can adjust tm_hour before time_zone::lookup().
    // So reparse the input with a known AM hour, and check if it is shifted
    // to a PM hour.
    if (spec == "%p" && data != nullptr) {
      std::string test_input = "1";
      test_input.append(orig_data, data);
      std::tm tmp{};
      ParseTM(test_input.c_str(), "%I%p", &tmp);
      afternoon = (tmp.tm_hour == 13);
    }
  }

  // Adjust a 12-hour tm_hour value if it should be in the afternoon.
  if (twelve_hour && afternoon && tm.tm_hour < 12) {
    tm.tm_hour += 12;
  }

  if (data == nullptr) {
    if (err != nullptr) *err = "Failed to parse input";
    return false;
  }

  // Skip any remaining whitespace.
  while (isspace(*data)) ++data;

  // parse() must consume the entire input string.
  if (data != edata) {
    if (err != nullptr) *err = "Illegal trailing data in input string";
    return false;
  }

  // If we saw %s then we ignore anything else and return that time.
  if (saw_percent_s) {
    *sec = FromUnixSeconds(percent_s);
    *fs = detail::femtoseconds::zero();
    return true;
  }

  // If we saw %z, %Ez, or %E*z then we want to interpret the parsed fields
  // in UTC and then shift by that offset.  Otherwise we want to interpret
  // the fields directly in the passed time_zone.
  time_zone ptz = saw_offset ? utc_time_zone() : tz;

  // Allows a leap second of 60 to normalize forward to the following ":00".
  if (tm.tm_sec == 60) {
    tm.tm_sec -= 1;
    offset -= 1;
    subseconds = detail::femtoseconds::zero();
  }

  if (!saw_year) {
    year = year_t{tm.tm_year};
    if (year > kyearmax - 1900) {
      // Platform-dependent, maybe unreachable.
      if (err != nullptr) *err = "Out-of-range year";
      return false;
    }
    year += 1900;
  }

  // Compute year, tm.tm_mon and tm.tm_mday if we parsed a week number.
  if (week_num != -1) {
    if (!FromWeek(week_num, week_start, &year, &tm)) {
      if (err != nullptr) *err = "Out-of-range field";
      return false;
    }
  }

  const int month = tm.tm_mon + 1;
  civil_second cs(year, month, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);

  // parse() should not allow normalization. Due to the restricted field
  // ranges above (see ParseInt()), the only possibility is for days to roll
  // into months. That is, parsing "Sep 31" should not produce "Oct 1".
  if (cs.month() != month || cs.day() != tm.tm_mday) {
    if (err != nullptr) *err = "Out-of-range field";
    return false;
  }

  // Accounts for the offset adjustment before converting to absolute time.
  if ((offset < 0 && cs > civil_second::max() + offset) ||
      (offset > 0 && cs < civil_second::min() + offset)) {
    if (err != nullptr) *err = "Out-of-range field";
    return false;
  }
  cs -= offset;

  const auto tp = ptz.lookup(cs).pre;
  // Checks for overflow/underflow and returns an error as necessary.
  if (tp == time_point<seconds>::max()) {
    const auto al = ptz.lookup(time_point<seconds>::max());
    if (cs > al.cs) {
      if (err != nullptr) *err = "Out-of-range field";
      return false;
    }
  }
  if (tp == time_point<seconds>::min()) {
    const auto al = ptz.lookup(time_point<seconds>::min());
    if (cs < al.cs) {
      if (err != nullptr) *err = "Out-of-range field";
      return false;
    }
  }

  *sec = tp;
  *fs = subseconds;
  return true;
}

}  // namespace detail
}  // namespace cctz
