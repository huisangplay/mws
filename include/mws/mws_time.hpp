#pragma once

#ifndef MWS_MOD_TIME
#define MWS_MOD_TIME

// ===========================================================================
// mws_time.hpp —— 日期 / 时间工具
//
//   #include "mws_time.hpp"     // 独立可用，不依赖 mws.hpp
//
// 为什么需要这个文件：
//   std::chrono 只提供「时间点 / 时长」的计算，**不提供格式化输出**，
//   也不认识 HTTP 里那套日期格式。
//
//   而 HTTP 里到处都要日期：
//     * Date / Expires / Last-Modified / If-Modified-Since
//       —— RFC 7231 规定的是 **IMF-fixdate**
//          "Sun, 06 Nov 1994 08:49:37 GMT"
//     * Cookie 的 Expires 属性
//     * 缓存控制 Cache-Control: max-age=... / expires=...
//     * 日志时间戳、限流器窗口、access log 的时间列
//
//   这些格式每次手写都要：
//     * 年份闰年判断
//     * 月份天数表
//     * "GMT" / "UTC" 的处理
//     * 解析时还要考虑各家的怪格式（RFC 850 / asctime）
//
// 本文件把这些**一次性做对**，零依赖（只用 std::chrono + 标准库）。
//
// ---------------------------------------------------------------------------
// 提供什么
//
//   时长（duration）解析 / 格式化
//
//     mws::time::parse_duration("2h30m")      -> 9000000 毫秒（= 150 分钟）
//     mws::time::format_duration(mws::time::Duration{90000}) -> "1m 30s"
//
//     ⚠️ Duration 的基准单位是**毫秒**（不是秒）——
//        传 std::chrono::seconds(90) 编译不过（不同 duration 类型不能隐式转换）。
//        要用秒就写 Duration{90000}，或者用 duration_cast。
//
//   HTTP 日期（IMF-fixdate）
//     mws::time::format_http(now)             -> "Sun, 06 Nov 1994 08:49:37 GMT"
//     mws::time::parse_http(s)                -> optional<sys_time>
//
//   ISO 8601 / RFC 3339
//     mws::time::format_iso8601(now)          -> "1994-11-06T08:49:37Z"
//     mws::time::parse_iso8601(s)             -> optional<sys_time>
//
//   其它
//     mws::time::now()                        -> 当前 UTC 时间
//     mws::time::unix_seconds(t)              -> Unix 时间戳
//     mws::time::from_unix_seconds(1234567890)
//     mws::time::weekday_name(t)              -> "Sunday"
//
// ---------------------------------------------------------------------------
// 关于时区
//
//   本文件**只处理 UTC**。这是有意为之：
//     * HTTP 头里的日期一律是 GMT（RFC 7231 强制要求）
//     * 本地时区需要 tzdata（Windows / Linux 各一套），
//       零依赖做不到
//   需要本地时间就自己用 std::chrono::localtime 转换。
//
//   ⚠️ 重要：`std::chrono::localtime` 在 **MinGW / MSVC 上不是线程安全的**
//   （返回指向共享 static buffer 的指针）。
//   多线程场景请用 `std::chrono::current_zone()` 或自己做加锁。
//
// ===========================================================================

#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mws {
namespace time {

// ===========================================================================
// 类型别名
// ===========================================================================

using seconds = std::chrono::seconds;
using milliseconds = std::chrono::milliseconds;
using minutes = std::chrono::minutes;
using hours = std::chrono::hours;

// system_clock 的 time_point。
//
// ⚠️ 不能直接写 `using sys_time = std::chrono::sys_time;` ——
//    `std::chrono::sys_time` 是个**模板别名**（带 duration 参数），
//    不是具体类型。必须像标准库自己那样把 duration 也展开。
using sys_time = std::chrono::time_point<std::chrono::system_clock, seconds>;

// 通用时长类型。
//
// ⚠️ 单位是**毫秒**，不是秒。
//    `std::chrono::duration<int64_t>` 的默认 ratio 是 1（秒），
//    但那样就没法表示 "500ms" 这种亚秒精度 —— 而解析 "500ms"、
//    格式化回 "500ms" 都需要它。
//
//    用毫秒做基准单位，两个方向都无损：
//      parse_duration("1.5h") -> Duration(5400000)   // 毫秒
//      format_duration(Duration(5400000)) -> "1h 30m"
using Duration = std::chrono::duration<int64_t, std::milli>;

// ===========================================================================
// 内部工具
// ===========================================================================
namespace detail {

// 一年 12 个月的天数（平年）。闰年的 2 月由 is_leap_year 处理。
inline constexpr std::array<int, 12> kMonthDays = {
    31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
};

[[nodiscard]] inline constexpr bool is_leap_year(int y) noexcept {
    // 闰年规则：能被 4 整除，且（不被 100 整除 或 能被 400 整除）
    return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

[[nodiscard]] inline constexpr int days_in_month(int y, int m) noexcept {
    // m 是 1..12
    if (m < 1 || m > 12) return 0;
    if (m == 2 && is_leap_year(y)) return 29;
    return kMonthDays[static_cast<size_t>(m - 1)];
}

// 月份名（1..12），越界返回空
[[nodiscard]] inline constexpr std::string_view month_name(int m) noexcept {
    switch (m) {
        case 1:  return "Jan"; case 2:  return "Feb"; case 3:  return "Mar";
        case 4:  return "Apr"; case 5:  return "May"; case 6:  return "Jun";
        case 7:  return "Jul"; case 8:  return "Aug"; case 9:  return "Sep";
        case 10: return "Oct"; case 11: return "Nov"; case 12: return "Dec";
        default: return "";
    }
}

// 星期名。注意：**1970-01-01 是星期四**（Thursday）。
// 从 1970-01-01 起的天数 -> 星期名。
//
// 1970-01-01 是**星期四**。所以第 0 天的下标就是 "Thursday"。
inline constexpr std::array<std::string_view, 7> kWeekdayNames = {
    "Thursday", "Friday", "Saturday", "Sunday",
    "Monday", "Tuesday", "Wednesday"
};

// 从 1970-01-01 起的天数 -> 星期名
[[nodiscard]] inline constexpr std::string_view weekday_from_epoch_days(int64_t days) noexcept {
    // C++17 的 % 对负数返回负数，先修正到非负
    int64_t idx = (days % 7 + 7) % 7;
    // 数组下标 0 == 星期四（epoch 当天），所以这里**直接用 idx**，不再加 4
    return kWeekdayNames[static_cast<size_t>(idx)];
}

// 民用日期（年/月/日）-> 1970-01-01 起的天数。
// 算法：Howard Hinnant 的 days_from_civil（公历，闰年规则已内建）。
//
// ⚠️ 下面几处 `m > 2 ? -3 : 9` 是 **int**，
//    而 m 是 unsigned —— 相加时 int 会被转成 unsigned。
//    这是**有意为之**：算法本身依赖模运算
//    （m-3 在 m<=2 时会「回绕」成巨大的数，但整个除法把它抵消了）。
//    所以这里必须保持和原算法**逐位一致**，不能改成别的写法。
//    显式转换只是为了让意图清楚 + 消除 -Wsign-conversion 噪音。
[[nodiscard]] inline constexpr int64_t days_from_civil(int y, unsigned m, unsigned d) noexcept {
    y -= (m <= 2);
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);              // [0, 399]
    const unsigned doy = (153 * (m + static_cast<unsigned>(m > 2 ? -3 : 9)) + 2) / 5 + d - 1;  // [0, 365]
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;             // [0, 146096]
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

// 1970-01-01 起的天数 -> 民用日期（Howard Hinnant 的 civil_from_days）
inline constexpr void civil_from_days(int64_t z, int& y, unsigned& m, unsigned& d) noexcept {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);            // [0, 146096]
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t yy = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);           // [0, 365]
    const unsigned mp = (5 * doy + 2) / 153;                                // [0, 11]
    const unsigned dd = doy - (153 * mp + 2) / 5 + 1;                      // [1, 31]
    const unsigned mm = mp + (mp < 10 ? 3u : static_cast<unsigned>(-9));    // [1, 12]
    y = static_cast<int>(yy + (mm <= 2));
    m = mm;
    d = dd;
}

// 把 sys_time 拆成年月日时分秒（UTC）
struct Civil {
    int year;
    unsigned month;
    unsigned day;
    unsigned hour;
    unsigned minute;
    unsigned second;
};

[[nodiscard]] inline constexpr Civil to_civil(sys_time t) noexcept {
    auto secs = std::chrono::duration_cast<seconds>(t.time_since_epoch());
    int64_t days = secs.count() / 86400;
    int64_t rem = secs.count() % 86400;
    // C++17 的 % 对负数返回负数 —— 时间戳为负时（1970 之前）要修正
    if (rem < 0) {
        rem += 86400;
        days -= 1;
    }
    Civil c{};
    civil_from_days(days, c.year, c.month, c.day);
    c.hour = static_cast<unsigned>(rem / 3600);
    c.minute = static_cast<unsigned>((rem % 3600) / 60);
    c.second = static_cast<unsigned>(rem % 60);
    return c;
}

[[nodiscard]] inline constexpr sys_time from_civil(int y, unsigned mo, unsigned d,
                                     unsigned h = 0, unsigned mi = 0,
                                     unsigned s = 0) noexcept {
    int64_t days = days_from_civil(y, mo, d);
    int64_t total = days * 86400 + static_cast<int64_t>(h) * 3600 +
                    static_cast<int64_t>(mi) * 60 + static_cast<int64_t>(s);
    return sys_time{seconds{total}};
}

// 写 2 位数字（十位个位）
inline void put2(std::string& out, int v) noexcept {
    out += static_cast<char>('0' + (v / 10) % 10);
    out += static_cast<char>('0' + v % 10);
}

// 写 4 位数字（年份，假设 >= 1000；负年份按补零处理）
inline void put4(std::string& out, int v) noexcept {
    if (v < 0) v = 0;
    out += static_cast<char>('0' + (v / 1000) % 10);
    out += static_cast<char>('0' + (v / 100) % 10);
    out += static_cast<char>('0' + (v / 10) % 10);
    out += static_cast<char>('0' + v % 10);
}

// 写 ISO 8601 的日期时间前缀（"YYYY-MM-DDTHH:MM:SS"）。
//
// ⚠️ format_iso8601() 和 format_iso8601_ms() 共用此函数 ——
//    只有「毫秒部分」和结尾的 'Z' 不同。
inline void put_civil_datetime(std::string& out, const Civil& c) noexcept {
    put4(out, c.year);
    out += '-';
    put2(out, static_cast<int>(c.month));
    out += '-';
    put2(out, static_cast<int>(c.day));
    out += 'T';
    put2(out, static_cast<int>(c.hour));
    out += ':';
    put2(out, static_cast<int>(c.minute));
    out += ':';
    put2(out, static_cast<int>(c.second));
}

// 解析固定长度的纯数字 -> optional<int>
// 用于 "06" / "1994" 这种已知长度的小段
inline std::optional<int> parse_digits(std::string_view s, size_t pos, size_t n) noexcept {
    if (pos + n > s.size()) return std::nullopt;
    int v = 0;
    for (size_t i = 0; i < n; ++i) {
        char c = s[pos + i];
        if (c < '0' || c > '9') return std::nullopt;
        v = v * 10 + (c - '0');
    }
    return v;
}

// 找 3 字母月份名 -> 月份数字（1..12）。找不到返回 nullopt。
inline std::optional<int> month_from_name(std::string_view s) noexcept {
    if (s.size() != 3) return std::nullopt;
    for (int i = 0; i < 12; ++i) {
        if (month_name(i + 1) == s) return i + 1;
    }
    return std::nullopt;
}

}  // namespace detail

// ===========================================================================
// 当前时间
// ===========================================================================

// 当前 UTC 时间（system_clock）。
//
// ⚠️ 注意：system_clock 的 epoch 未必是 1970-01-01（标准允许任意 epoch）。
//    但主流实现（Windows / libstdc++ / libc++）都是 1970-01-01，
//    本文件的 unix_seconds() 依赖这一点。
[[nodiscard]] inline sys_time now() noexcept {
    // system_clock::now() 的精度取决于实现（常见是纳秒），
    // 这里显式截断到秒，和 sys_time 的 duration 对齐。
    return std::chrono::time_point_cast<seconds>(std::chrono::system_clock::now());
}

// Unix 时间戳（秒）
[[nodiscard]] inline int64_t unix_seconds(sys_time t) noexcept {
    return std::chrono::duration_cast<seconds>(t.time_since_epoch()).count();
}

// Unix 时间戳 -> sys_time
[[nodiscard]] inline sys_time from_unix_seconds(int64_t sec) noexcept {
    return sys_time{seconds{sec}};
}

// Unix 时间戳（毫秒）
[[nodiscard]] inline int64_t unix_millis(sys_time t) noexcept {
    return std::chrono::duration_cast<milliseconds>(t.time_since_epoch()).count();
}

// 星期名（"Sunday" 等）
[[nodiscard]] inline std::string_view weekday_name(sys_time t) noexcept {
    auto secs = std::chrono::duration_cast<seconds>(t.time_since_epoch());
    int64_t days = secs.count() / 86400;
    if (secs.count() % 86400 < 0) days -= 1;
    return detail::weekday_from_epoch_days(days);
}

// 一年中的第几天（1..366）
[[nodiscard]] inline int day_of_year(sys_time t) noexcept {
    auto c = detail::to_civil(t);
    int64_t days = detail::days_from_civil(c.year, c.month, c.day);
    int64_t jan1 = detail::days_from_civil(c.year, 1, 1);
    return static_cast<int>(days - jan1) + 1;
}

// ===========================================================================
// HTTP 日期（IMF-fixdate）—— RFC 7231 规定的唯一格式
//
//   "Sun, 06 Nov 1994 08:49:37 GMT"
//
// 注意这是**固定长度**的：所有 HTTP 日期头都是这个格式，
// 解析时可以走快路径。
// ===========================================================================

[[nodiscard]] inline std::string format_http(sys_time t) {
    auto c = detail::to_civil(t);
    std::string out;
    out.reserve(29);
    // 星期名，3 字母缩写。
    // ⚠️ 下标 0 必须是**星期四**（1970-01-01 当天），
    //    这样和 weekday_from_epoch_days 的下标约定完全一致 ——
    //    （下标 0 = 星期四 是这个文件里到处使用的约定）
    static constexpr std::array<std::string_view, 7> kAbbr = {
        "Thu", "Fri", "Sat", "Sun", "Mon", "Tue", "Wed"
    };
    int64_t days = detail::days_from_civil(c.year, c.month, c.day);
    int64_t idx = (days % 7 + 7) % 7;
    out += kAbbr[static_cast<size_t>(idx)];
    out += ", ";
    detail::put2(out, static_cast<int>(c.day));
    out += ' ';
    out += detail::month_name(static_cast<int>(c.month));
    out += ' ';
    detail::put4(out, c.year);
    out += ' ';
    detail::put2(out, static_cast<int>(c.hour));
    out += ':';
    detail::put2(out, static_cast<int>(c.minute));
    out += ':';
    detail::put2(out, static_cast<int>(c.second));
    out += " GMT";
    return out;
}

// 解析 HTTP 日期。
//
// 支持三种格式（RFC 7231 要求接收方至少支持前两种）：
//   1. IMF-fixdate        "Sun, 06 Nov 1994 08:49:37 GMT"
//   2. RFC 850            "Sunday, 06-Nov-94 08:49:37 GMT"
//   3. asctime             "Sun Nov  6 08:49:37 1994"
//
// 返回 nullopt 表示格式不对。
[[nodiscard]] inline std::optional<sys_time> parse_http(std::string_view s) {
    // 格式 1：Sun, 06 Nov 1994 08:49:37 GMT（长度 29）
    if (s.size() == 29 && s[3] == ',' && s[4] == ' ') {
        auto day = detail::parse_digits(s, 5, 2);
        if (!day || s[7] != ' ') return std::nullopt;
        auto mon = detail::month_from_name(s.substr(8, 3));
        if (!mon || s[11] != ' ') return std::nullopt;
        auto year = detail::parse_digits(s, 12, 4);
        if (!year || s[16] != ' ') return std::nullopt;
        auto hh = detail::parse_digits(s, 17, 2);
        if (!hh || s[19] != ':') return std::nullopt;
        auto mm = detail::parse_digits(s, 20, 2);
        if (!mm || s[22] != ':') return std::nullopt;
        auto ss = detail::parse_digits(s, 23, 2);
        if (!ss) return std::nullopt;
        // 尾部必须是 " GMT"（空格在 index 25，"GMT" 在 26..28）
        if (s.substr(25) != " GMT") return std::nullopt;
        // 范围校验
        if (*day < 1 || *day > detail::days_in_month(*year, *mon)) return std::nullopt;
        if (*hh > 23 || *mm > 59 || *ss > 60) return std::nullopt;
        return detail::from_civil(*year, static_cast<unsigned>(*mon),
                                  static_cast<unsigned>(*day),
                                  static_cast<unsigned>(*hh),
                                  static_cast<unsigned>(*mm),
                                  static_cast<unsigned>(*ss));
    }

    // 格式 2：Sunday, 06-Nov-94 08:49:37 GMT
    //   "Sunday, 06-Nov-94 08:49:37 GMT" 长度 30
    //   下标布局：
    //     0..6   "Sunday"（星期全名）
    //     6      ','
    //     7      ' '
    //     8..9   日（两位）
    //     10     '-'
    //     11..13 月份名
    //     14     '-'
    //     15..16 年（两位）
    //     17     ' '
    //     18..19 时
    //     20     ':'
    //     21..22 分
    //     23     ':'
    //     24..25 秒
    //     26     ' '
    //     27..29 "GMT"
    if (s.size() == 30 && s[6] == ',' && s[7] == ' ') {
        auto day = detail::parse_digits(s, 8, 2);
        if (!day || s[10] != '-') return std::nullopt;
        auto mon = detail::month_from_name(s.substr(11, 3));
        if (!mon || s[14] != '-') return std::nullopt;
        auto yy = detail::parse_digits(s, 15, 2);
        if (!yy || s[17] != ' ') return std::nullopt;
        auto hh = detail::parse_digits(s, 18, 2);
        if (!hh || s[20] != ':') return std::nullopt;
        auto mm = detail::parse_digits(s, 21, 2);
        if (!mm || s[23] != ':') return std::nullopt;
        auto ss = detail::parse_digits(s, 24, 2);
        if (!ss) return std::nullopt;
        // 尾部必须是 " GMT"（空格在 index 26，"GMT" 在 27..29）
        if (s.substr(26) != " GMT") return std::nullopt;
        // RFC 850 的两位年份：>= 70 视为 19xx，否则 20xx
        int year = (*yy >= 70) ? (1900 + *yy) : (2000 + *yy);
        if (*day < 1 || *day > detail::days_in_month(year, *mon)) return std::nullopt;
        if (*hh > 23 || *mm > 59 || *ss > 60) return std::nullopt;
        return detail::from_civil(year, static_cast<unsigned>(*mon),
                                  static_cast<unsigned>(*day),
                                  static_cast<unsigned>(*hh),
                                  static_cast<unsigned>(*mm),
                                  static_cast<unsigned>(*ss));
    }

    // 格式 3：asctime  "Sun Nov  6 08:49:37 1994"（注意日是空格补齐）
    //   长度 24
    //
    //   日是 1 位还是 2 位会影响后面所有字段的位置，所以这里
    //   先确定「时间部分」的起始下标 tpos，再从它往后推。
    //
    //   1 位日："Sun Nov  6 08:49:37 1994"
    //     0..2   星期缩写
    //     3      ' '
    //     4..6   月份名
    //     7      ' '
    //     8      ' '   <- 一位数日的补位空格
    //     9      日
    //     10     ' '
    //     11..12 时    <- tpos = 11
    //     13     ':'
    //     14..15 分
    //     16     ':'
    //     17..18 秒
    //     19     ' '
    //     20..23 年
    //
    //   2 位日："Sun Nov 16 08:49:37 1994"
    //     8..9   日
    //     10     ' '
    //     11..12 时    <- tpos = 11（和 1 位日一样！）
    //     ...
    if (s.size() == 24) {
        auto mon = detail::month_from_name(s.substr(4, 3));
        if (!mon || s[7] != ' ') return std::nullopt;
        // 日：1 位（前面补空格）或 2 位
        int day = 0;
        if (s[8] == ' ') {
            // 一位数：index 8 是补位空格，index 9 是数字
            if (s[9] < '0' || s[9] > '9') return std::nullopt;
            day = s[9] - '0';
        } else {
            auto d = detail::parse_digits(s, 8, 2);
            if (!d) return std::nullopt;
            day = *d;
        }
        // 无论 1 位还是 2 位，时间部分都从 index 11 开始
        constexpr size_t tpos = 11;
        if (s[tpos - 1] != ' ') return std::nullopt;
        auto hh = detail::parse_digits(s, tpos, 2);
        if (!hh || s[tpos + 2] != ':') return std::nullopt;
        auto mm = detail::parse_digits(s, tpos + 3, 2);
        if (!mm || s[tpos + 5] != ':') return std::nullopt;
        auto ss = detail::parse_digits(s, tpos + 6, 2);
        if (!ss) return std::nullopt;
        if (s[tpos + 8] != ' ') return std::nullopt;
        auto year = detail::parse_digits(s, tpos + 9, 4);
        if (!year) return std::nullopt;
        if (day < 1 || day > detail::days_in_month(*year, *mon)) return std::nullopt;
        if (*hh > 23 || *mm > 59 || *ss > 60) return std::nullopt;
        return detail::from_civil(*year, static_cast<unsigned>(*mon),
                                  static_cast<unsigned>(day),
                                  static_cast<unsigned>(*hh),
                                  static_cast<unsigned>(*mm),
                                  static_cast<unsigned>(*ss));
    }

    return std::nullopt;
}

// ===========================================================================
// ISO 8601 / RFC 3339
//
//   "1994-11-06T08:49:37Z"          （Z 表示 UTC）
//   "1994-11-06T08:49:37.123Z"       （带毫秒）
//   "1994-11-06T08:49:37+08:00"      （带时区偏移）
//   "1994-11-06T08:49:37"            （无时区 -> 按 UTC 处理）
//   "1994-11-06"                     （只有日期）
// ===========================================================================

[[nodiscard]] inline std::string format_iso8601(sys_time t) {
    auto c = detail::to_civil(t);
    std::string out;
    out.reserve(20);
    detail::put_civil_datetime(out, c);
    out += 'Z';
    return out;
}

// 带毫秒的 ISO 8601（"1994-11-06T08:49:37.123Z"）
//
// ⚠️ 和 format_iso8601() 共用 detail::put_civil_datetime() ——
//    早期两者各写了一份日期时间的拼接代码，
//    改了一处（比如换分隔符）忘了另一处，
//    于是两种格式悄悄不一致。
[[nodiscard]] inline std::string format_iso8601_ms(sys_time t) {
    auto ms = std::chrono::duration_cast<milliseconds>(t.time_since_epoch()).count() % 1000;
    if (ms < 0) ms += 1000;
    auto c = detail::to_civil(t);
    std::string out;
    out.reserve(24);
    detail::put_civil_datetime(out, c);
    out += '.';
    detail::put2(out, static_cast<int>(ms / 10));
    detail::put2(out, static_cast<int>(ms % 10));
    out += 'Z';
    return out;
}
// 解析 ISO 8601 / RFC 3339。
//
// 严格程度：接受上面列出的所有变体，但**拒绝**其它（比如 "2024-1-1"）。
// 返回 nullopt 表示格式不对。
[[nodiscard]] inline std::optional<sys_time> parse_iso8601(std::string_view s) {
    // 最短 "YYYY-MM-DD" = 10 字符
    if (s.size() < 10) return std::nullopt;

    auto year = detail::parse_digits(s, 0, 4);
    if (!year || s[4] != '-') return std::nullopt;
    auto mon = detail::parse_digits(s, 5, 2);
    if (!mon || s[7] != '-') return std::nullopt;
    auto day = detail::parse_digits(s, 8, 2);
    if (!day) return std::nullopt;
    if (*mon < 1 || *mon > 12) return std::nullopt;
    if (*day < 1 || *day > detail::days_in_month(*year, *mon)) return std::nullopt;

    // 只有日期
    if (s.size() == 10) {
        return detail::from_civil(*year, static_cast<unsigned>(*mon),
                                  static_cast<unsigned>(*day));
    }

    // 后面必须是时间部分
    if (s[10] != 'T' && s[10] != 't' && s[10] != ' ') return std::nullopt;
    if (s.size() < 16) return std::nullopt;

    auto hh = detail::parse_digits(s, 11, 2);
    if (!hh || s[13] != ':') return std::nullopt;
    auto mi = detail::parse_digits(s, 14, 2);
    if (!mi) return std::nullopt;
    if (*hh > 23 || *mi > 59) return std::nullopt;

    int sec = 0;
    size_t pos = 16;
    if (s.size() > 16) {
        if (s[16] != ':') return std::nullopt;
        if (s.size() < 19) return std::nullopt;
        auto ss = detail::parse_digits(s, 17, 2);
        if (!ss) return std::nullopt;
        if (*ss > 60) return std::nullopt;  // 60 = 闰秒
        sec = *ss;
        pos = 19;

        // 小数秒（任意位数，截断到毫秒）
        if (pos < s.size() && s[pos] == '.') {
            ++pos;
            size_t start = pos;
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
            if (pos == start) return std::nullopt;   // "." 后面必须有数字
            // 超过 3 位就截断（不四舍五入 —— 保持简单可预期）
        }
    }

    // 时区
    int offset_sec = 0;
    if (pos < s.size()) {
        char z = s[pos];
        if (z == 'Z' || z == 'z') {
            if (pos + 1 != s.size()) return std::nullopt;
        } else if (z == '+' || z == '-') {
            // +HH:MM / +HHMM / +HH
            if (pos + 3 > s.size()) return std::nullopt;
            auto oh = detail::parse_digits(s, pos + 1, 2);
            if (!oh) return std::nullopt;
            int om = 0;
            size_t opos = pos + 3;
            if (opos < s.size()) {
                if (s[opos] == ':') {
                    auto m = detail::parse_digits(s, opos + 1, 2);
                    if (!m) return std::nullopt;
                    om = *m;
                    opos += 3;
                } else if (s[opos] >= '0' && s[opos] <= '9') {
                    auto m = detail::parse_digits(s, opos, 2);
                    if (!m) return std::nullopt;
                    om = *m;
                    opos += 2;
                }
            }
            if (*oh > 23 || om > 59) return std::nullopt;
            offset_sec = *oh * 3600 + om * 60;
            if (z == '-') offset_sec = -offset_sec;
            if (opos != s.size()) return std::nullopt;
        } else {
            return std::nullopt;
        }
    }

    auto t = detail::from_civil(*year, static_cast<unsigned>(*mon),
                                static_cast<unsigned>(*day),
                                static_cast<unsigned>(*hh),
                                static_cast<unsigned>(*mi),
                                static_cast<unsigned>(sec));
    // 偏移为 +08:00 表示本地时间比 UTC 快 8 小时 -> UTC = local - offset
    return t - seconds{offset_sec};
}

// ===========================================================================
// 时长（duration）
// ===========================================================================

// 解析时长字符串："2h30m" / "90s" / "1d" / "500ms" / "1h30m10s"
//
// 支持单位：ms / s / m / h / d
//   - 大小写不敏感（"2H" 也行）
//   - 单位可省略，默认按 "秒" 处理（"90" -> 90 秒）
//   - 允许小数："1.5h"
//
// 返回 nullopt 表示格式不对或溢出。
[[nodiscard]] inline std::optional<Duration> parse_duration(std::string_view s) {
    if (s.empty()) return std::nullopt;

    // 整体用 double 累加，再转 int64 —— 便于支持小数
    double total = 0.0;
    bool any = false;

    size_t i = 0;
    while (i < s.size()) {
        // 跳过空白
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
        if (i >= s.size()) break;

        // 数字部分
        size_t num_start = i;
        bool has_dot = false;
        while (i < s.size()) {
            char c = s[i];
            if (c >= '0' && c <= '9') { ++i; continue; }
            if (c == '.' && !has_dot) { has_dot = true; ++i; continue; }
            break;
        }
        if (i == num_start) return std::nullopt;   // 期望数字

        double value = 0.0;
        {
            // 手动解析，避免依赖 locale
            std::string_view num = s.substr(num_start, i - num_start);
            bool neg = false;
            size_t p = 0;
            if (p < num.size() && (num[p] == '+' || num[p] == '-')) {
                neg = (num[p] == '-');
                ++p;
            }
            double intpart = 0.0, frac = 0.0, scale = 0.1;
            bool any_digit = false;
            for (; p < num.size(); ++p) {
                char c = num[p];
                if (c >= '0' && c <= '9') {
                    intpart = intpart * 10.0 + (c - '0');
                    any_digit = true;
                } else if (c == '.') {
                    break;
                }
            }
            if (p < num.size() && num[p] == '.') {
                ++p;
                for (; p < num.size(); ++p) {
                    char c = num[p];
                    if (c < '0' || c > '9') return std::nullopt;
                    frac += (c - '0') * scale;
                    scale *= 0.1;
                    any_digit = true;
                }
            }
            if (!any_digit) return std::nullopt;
            value = intpart + frac;
            if (neg) value = -value;
        }

        // 单位部分
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
        size_t unit_start = i;
        while (i < s.size()) {
            char c = s[i];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) { ++i; continue; }
            break;
        }
        std::string_view unit = s.substr(unit_start, i - unit_start);

        // 无单位的裸数字只允许出现在**最后一个**片段。
        //
        //   "90"    -> 90 秒      ✅
        //   "10 20" -> ???        ❌
        //
        // 允许 "10 20" 的话，"10 20" 和 "1020" 含义完全不同（30 秒 vs 1020 秒），
        // 太容易写错。直接判为非法更安全。
        if (unit.empty()) {
            // 后面不能再有内容了
            size_t j = i;
            while (j < s.size() && (s[j] == ' ' || s[j] == '\t')) ++j;
            if (j < s.size()) return std::nullopt;
        }

        // 大小写归一（单位名都是 ASCII，手写比较即可）
        std::string unit_lower;
        unit_lower.reserve(unit.size());
        for (char c : unit) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            unit_lower += c;
        }
        const std::string_view u(unit_lower);

        double mult = 1.0;
        if (u.empty()) {
            mult = 1.0;                    // 无单位 -> 秒
        } else if (u == "ms") {
            mult = 0.001;
        } else if (u == "s" || u == "sec" || u == "secs" ||
                   u == "second" || u == "seconds") {
            mult = 1.0;
        } else if (u == "m" || u == "min" || u == "mins" ||
                   u == "minute" || u == "minutes") {
            mult = 60.0;
        } else if (u == "h" || u == "hr" || u == "hrs" ||
                   u == "hour" || u == "hours") {
            mult = 3600.0;
        } else if (u == "d" || u == "day" || u == "days") {
            mult = 86400.0;
        } else if (u == "w" || u == "week" || u == "weeks") {
            mult = 604800.0;
        } else {
            return std::nullopt;           // 未知单位
        }

        total += value * mult;
        any = true;
    }

    if (!any) return std::nullopt;

    // 换算成毫秒（Duration 的基准单位）
    total *= 1000.0;

    // 溢出检查：double -> int64
    constexpr double kMax = 9.2233720368547758e18;  // 2^63
    if (total > kMax || total < -kMax) return std::nullopt;

    return Duration{static_cast<int64_t>(total)};
}

// 格式化时长：秒 -> "1h30m10s" / "500ms" / "0s"
//
// 只输出**有意义**的部分（跳过 0），但总是至少输出一个单位。
[[nodiscard]] inline std::string format_duration(Duration d) {
    int64_t total_ms = d.count();
    bool neg = total_ms < 0;
    // 注意 INT64_MIN 取绝对值会溢出
    uint64_t ms = neg ? (~static_cast<uint64_t>(total_ms) + 1)
                      : static_cast<uint64_t>(total_ms);

    uint64_t h = ms / 3600000ULL; ms %= 3600000ULL;
    uint64_t m = ms / 60000ULL;   ms %= 60000ULL;
    uint64_t sec = ms / 1000ULL;  ms %= 1000ULL;

    std::string out;
    if (neg) out += '-';

    bool any = false;
    auto emit = [&](uint64_t v, const char* unit) {
        if (v == 0) return;
        if (any) out += ' ';
        char buf[24];
        auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), v);
        out.append(buf, p);
        out += unit;
        any = true;
    };
    emit(h, "h");
    emit(m, "m");
    emit(sec, "s");
    emit(ms, "ms");

    if (!any) out += "0s";
    return out;
}

// ===========================================================================
// 时间点加减
// ===========================================================================

// 安全的偏移：加一个 duration 到时间点
//
// ⚠️ sys_time 的分辨率是**秒**（duration 固定为 seconds），
//    所以亚秒部分必然会丢。这里做**四舍五入**而不是截断 ——
//
//    截断的话：add(t, 1500ms) -> +1 秒（把 500ms 白白丢了）
//    四舍五入：add(t, 1500ms) -> +2 秒（更接近真实偏移）
//
//    负面情况同理：add(t, -1500ms) -> -2 秒（而不是 -1 秒）。
//
//    为什么用 round 而不是 trunc：
//    「等了 1.5 秒」比「等了 1 秒」更接近用户的预期；
//    而截断是**系统性地往零靠**，误差总是单向累积的。
[[nodiscard]] inline sys_time add(sys_time t, Duration d) noexcept {
    // duration_cast 会先截断到秒，这里得自己先四舍五入到毫秒。
    auto ms = std::chrono::duration_cast<milliseconds>(d).count();

    // 四舍五入到秒（毫秒 -> 秒）。
    //
    // ⚠️ 溢出防护：
    //    直接写 (ms + 500) / 1000 在 ms 接近 INT64_MAX 时会**有符号溢出**（UB）。
    //    所以先判断 magnitude，再决定加不加 500。
    constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
    constexpr int64_t kMin = std::numeric_limits<int64_t>::min();

    int64_t rounded = 0;
    if (ms > kMax - 500) {
        // 接近上界：直接除，截断即可（反正已经到头了）
        rounded = ms / 1000;
    } else if (ms < kMin + 500) {
        rounded = ms / 1000;
    } else if (ms >= 0) {
        rounded = (ms + 500) / 1000;
    } else {
        rounded = (ms - 500) / 1000;
    }
    return t + seconds{rounded};
}

// 现在 + duration
[[nodiscard]] inline sys_time now_plus(Duration d) noexcept {
    return add(now(), d);
}

// ===========================================================================
// 常用间隔常量
// ===========================================================================

namespace interval {
inline constexpr seconds sec{1};
inline constexpr minutes min{1};
inline constexpr hours hour{1};
inline constexpr hours day{24};
inline constexpr hours week{168};
}  // namespace interval

}  // namespace time
}  // namespace mws

#endif  // MWS_MOD_TIME
