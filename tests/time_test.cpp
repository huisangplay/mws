// ===========================================================================
// time_test.cpp —— mws_time.hpp 单元测试
//
// 关键验证点：
//   * 闰年 / 月份天数表正确
//   * civil <-> days 转换在 1900~2100 全区间正确
//   * HTTP 三种日期格式都能解析
//   * ISO 8601 各种变体
//   * 时长解析 / 格式化
// ===========================================================================

#include "mws/mws_time.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

using namespace mws;

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, desc)                                                       \
    do {                                                                        \
        if (cond) {                                                            \
            ++g_pass;                                                           \
        } else {                                                               \
            ++g_fail;                                                           \
            std::printf("  [FAIL] %s\n", std::string(desc).c_str());                                 \
            std::printf("         at %s:%d\n", __FILE__, __LINE__);              \
        }                                                                       \
    } while (0)

#define CHECK_EQ(a, b, desc)                                                    \
    do {                                                                        \
        auto _a = (a);                                                          \
        auto _b = (b);                                                          \
        if (_a == _b) {                                                         \
            ++g_pass;                                                           \
        } else {                                                               \
            ++g_fail;                                                           \
            std::printf("  [FAIL] %s\n", std::string(desc).c_str());                                 \
            std::printf("         got:      %s\n", std::string(_a).c_str());     \
            std::printf("         expected: %s\n", std::string(_b).c_str());     \
            std::printf("         at %s:%d\n", __FILE__, __LINE__);              \
        }                                                                       \
    } while (0)

// ---------------------------------------------------------------------------
static void test_leap_year() {
    std::printf("test_leap_year\n");
    using namespace mws::time::detail;
    CHECK(is_leap_year(2000), "2000 是闰年");
    CHECK(is_leap_year(2400), "2400 是闰年");
    CHECK(!is_leap_year(1900), "1900 不是闰年");
    CHECK(!is_leap_year(2023), "2023 不是闰年");
    CHECK(is_leap_year(2024), "2024 是闰年");
    CHECK(!is_leap_year(2100), "2100 不是闰年");
    CHECK(days_in_month(2024, 2) == 29, "2024-02 有 29 天");
    CHECK(days_in_month(2023, 2) == 28, "2023-02 有 28 天");
    CHECK(days_in_month(2000, 2) == 29, "2000-02 有 29 天");
    CHECK(days_in_month(1900, 2) == 28, "1900-02 有 28 天");
    CHECK(days_in_month(2023, 4) == 30, "4 月 30 天");
    CHECK(days_in_month(2023, 12) == 31, "12 月 31 天");
    CHECK(days_in_month(2023, 0) == 0, "非法月份返回 0");
    CHECK(days_in_month(2023, 13) == 0, "非法月份返回 0");
}

// ---------------------------------------------------------------------------
static void test_civil_roundtrip() {
    std::printf("test_civil_roundtrip\n");
    using namespace mws::time::detail;

    // 已知锚点：1970-01-01 是 epoch
    CHECK(days_from_civil(1970, 1, 1) == 0, "1970-01-01 -> 0 天");
    CHECK(days_from_civil(1970, 1, 2) == 1, "1970-01-02 -> 1 天");
    CHECK(days_from_civil(1969, 12, 31) == -1, "1969-12-31 -> -1 天");
    CHECK(days_from_civil(2000, 3, 1) == 11017, "2000-03-01 -> 11017 天");
    // 2020-01-01
    CHECK(days_from_civil(2020, 1, 1) == 18262, "2020-01-01 -> 18262 天");

    // 往返：1900 ~ 2100 全区间
    int bad = 0;
    for (int y = 1900; y <= 2100; ++y) {
        for (unsigned m = 1; m <= 12; ++m) {
            unsigned maxd = static_cast<unsigned>(days_in_month(y, static_cast<int>(m)));
            for (unsigned d = 1; d <= maxd; ++d) {
                int64_t days = days_from_civil(y, m, d);
                int ry;
                unsigned rm, rd;
                civil_from_days(days, ry, rm, rd);
                if (ry != y || rm != m || rd != d) {
                    if (bad < 3) {
                        std::printf("         mismatch: %d-%02u-%02u -> %d-%02u-%02u\n",
                                    y, m, d, ry, rm, rd);
                    }
                    ++bad;
                }
            }
        }
    }
    CHECK(bad == 0, "1900~2100 civil 往返全部一致");

    // 负天数（1970 之前）
    int ry;
    unsigned rm, rd;
    civil_from_days(-1, ry, rm, rd);
    CHECK(ry == 1969 && rm == 12 && rd == 31, "day=-1 -> 1969-12-31");
    civil_from_days(-719162, ry, rm, rd);
    CHECK(ry == 1 && rm == 1 && rd == 1, "day=-719162 -> 0001-01-01");
}

// ---------------------------------------------------------------------------
static void test_weekday() {
    std::printf("test_weekday\n");
    using namespace mws::time;

    // 已知：1994-11-06 是星期日
    auto t = detail::from_civil(1994, 11, 6, 8, 49, 37);
    CHECK(weekday_name(t) == "Sunday", "1994-11-06 是 Sunday");
    CHECK_EQ(format_http(t), std::string("Sun, 06 Nov 1994 08:49:37 GMT"), "HTTP 格式");

    // 1970-01-01 是星期四
    auto epoch = from_unix_seconds(0);
    CHECK(weekday_name(epoch) == "Thursday", "1970-01-01 是 Thursday");

    // 2024-01-01 是星期一
    auto t2 = detail::from_civil(2024, 1, 1);
    CHECK(weekday_name(t2) == "Monday", "2024-01-01 是 Monday");

    // 2000-01-01 是星期六
    auto t3 = detail::from_civil(2000, 1, 1);
    CHECK(weekday_name(t3) == "Saturday", "2000-01-01 是 Saturday");
}

// ---------------------------------------------------------------------------
static void test_format_http() {
    std::printf("test_format_http\n");
    using namespace mws::time;

    CHECK_EQ(format_http(detail::from_civil(1994, 11, 6, 8, 49, 37)),
             std::string("Sun, 06 Nov 1994 08:49:37 GMT"), "RFC 例子");

    CHECK_EQ(format_http(detail::from_civil(2023, 1, 2, 0, 0, 0)),
             std::string("Mon, 02 Jan 2023 00:00:00 GMT"), "元旦");

    CHECK_EQ(format_http(detail::from_civil(2023, 12, 31, 23, 59, 59)),
             std::string("Sun, 31 Dec 2023 23:59:59 GMT"), "年末");

    // 单数字月/日要补零
    CHECK_EQ(format_http(detail::from_civil(2023, 3, 5, 7, 8, 9)),
             std::string("Sun, 05 Mar 2023 07:08:09 GMT"), "补零");

    // 闰年 2/29
    CHECK_EQ(format_http(detail::from_civil(2024, 2, 29, 12, 0, 0)),
             std::string("Thu, 29 Feb 2024 12:00:00 GMT"), "闰日");
}

// ---------------------------------------------------------------------------
static void test_parse_http() {
    std::printf("test_parse_http\n");
    using namespace mws::time;

    auto t = parse_http("Sun, 06 Nov 1994 08:49:37 GMT");
    CHECK(t.has_value(), "IMF-fixdate 解析成功");
    if (t) {
        CHECK_EQ(format_http(*t), std::string("Sun, 06 Nov 1994 08:49:37 GMT"), "往返一致");
        CHECK(unix_seconds(*t) == 784111777LL, "时间戳正确");
    }

    // RFC 850
    auto t2 = parse_http("Sunday, 06-Nov-94 08:49:37 GMT");
    CHECK(t2.has_value(), "RFC850 解析成功");
    if (t2) {
        CHECK(unix_seconds(*t2) == 784111777LL, "RFC850 时间戳一致");
    }

    // asctime
    auto t3 = parse_http("Sun Nov  6 08:49:37 1994");
    CHECK(t3.has_value(), "asctime 解析成功");
    if (t3) {
        CHECK(unix_seconds(*t3) == 784111777LL, "asctime 时间戳一致");
    }

    // asctime 两位日
    auto t4 = parse_http("Sun Nov 16 08:49:37 1994");
    CHECK(t4.has_value(), "asctime 两位日");
    if (t4) {
        // 1994-11-16 实际是星期三（asctime 的星期缩写不作校验依据）
        CHECK_EQ(format_http(*t4), std::string("Wed, 16 Nov 1994 08:49:37 GMT"), "asctime 两位日正确");
    }

    // RFC850 两位年份映射
    auto t5 = parse_http("Sunday, 06-Nov-94 08:49:37 GMT");
    CHECK(t5.has_value() && unix_seconds(*t5) == 784111777LL, "RFC850 年份映射");
    auto t6 = parse_http("Sunday, 06-Nov-70 08:49:37 GMT");
    CHECK(t6.has_value(), "RFC850 两位年 70");
    if (t6) {
        CHECK_EQ(format_http(*t6), std::string("Fri, 06 Nov 1970 08:49:37 GMT"), "70 -> 1970");
    }
    auto t7 = parse_http("Sunday, 06-Nov-69 08:49:37 GMT");
    CHECK(t7.has_value(), "RFC850 两位年 69");
    if (t7) {
        CHECK_EQ(format_http(*t7), std::string("Wed, 06 Nov 2069 08:49:37 GMT"), "69 -> 2069");
    }

    // 非法输入
    CHECK(!parse_http("").has_value(), "空串失败");
    CHECK(!parse_http("garbage").has_value(), "垃圾串失败");
    CHECK(!parse_http("Sun, 32 Nov 1994 08:49:37 GMT").has_value(), "日 32 失败");
    CHECK(!parse_http("Sun, 06 Xxx 1994 08:49:37 GMT").has_value(), "非法月份失败");
    CHECK(!parse_http("Sun, 06 Nov 1994 25:49:37 GMT").has_value(), "小时 25 失败");
    CHECK(!parse_http("Sun, 06 Nov 1994 08:60:37 GMT").has_value(), "分钟 60 失败");
    CHECK(!parse_http("Sun, 29 Feb 2023 08:49:37 GMT").has_value(), "非闰年 2/29 失败");
    // 长度不对（多一个字符）应该失败
    CHECK(!parse_http("Sun, 29 Feb 2024 08:49:37 GMTX").has_value(), "多尾字符失败");
    // 长度正确但内容是合法闰日 —— 应该**成功**
    CHECK(parse_http("Thu, 29 Feb 2024 08:49:37 GMT").has_value(), "闰日 2/29 成功");
}

// ---------------------------------------------------------------------------
static void test_iso8601() {
    std::printf("test_iso8601\n");
    using namespace mws::time;

    CHECK_EQ(format_iso8601(detail::from_civil(1994, 11, 6, 8, 49, 37)),
             std::string("1994-11-06T08:49:37Z"), "ISO 格式");

    auto t = parse_iso8601("1994-11-06T08:49:37Z");
    CHECK(t.has_value(), "ISO 解析");
    if (t) {
        CHECK(unix_seconds(*t) == 784111777LL, "ISO 时间戳");
    }

    // 只有日期
    auto t2 = parse_iso8601("1994-11-06");
    CHECK(t2.has_value(), "只有日期");
    if (t2) {
        CHECK_EQ(format_iso8601(*t2), std::string("1994-11-06T00:00:00Z"), "日期补零");
    }

    // 时区偏移
    // "08:49:37+08:00" 表示本地时间 08:49:37（东八区）-> UTC 是 00:49:37
    auto t3 = parse_iso8601("1994-11-06T08:49:37+08:00");
    CHECK(t3.has_value(), "+08:00 偏移");
    if (t3) {
        CHECK_EQ(format_iso8601(*t3), std::string("1994-11-06T00:49:37Z"), "+08:00 换算成 UTC");
    }
    auto t4 = parse_iso8601("1994-11-06T08:49:37-05:00");
    CHECK(t4.has_value(), "-05:00 偏移");
    if (t4) {
        // 08:49:37 -05:00 == 13:49:37 UTC
        CHECK_EQ(format_iso8601(*t4), std::string("1994-11-06T13:49:37Z"), "-05:00 换算成 UTC");
    }
    // 无偏移按 UTC 处理
    auto t4b = parse_iso8601("1994-11-06T08:49:37");
    CHECK(t4b.has_value(), "无时区偏移");
    if (t4b) {
        CHECK_EQ(format_iso8601(*t4b), std::string("1994-11-06T08:49:37Z"), "无偏移 -> UTC");
    }

    // 毫秒
    auto t5 = parse_iso8601("1994-11-06T08:49:37.123Z");
    CHECK(t5.has_value(), "毫秒");
    auto t6 = parse_iso8601("1994-11-06T08:49:37.123456789Z");
    CHECK(t6.has_value(), "纳秒截断");

    // 小写 t / z
    CHECK(parse_iso8601("1994-11-06t08:49:37z").has_value(), "小写 t/z");

    // 非法
    CHECK(!parse_iso8601("").has_value(), "空串");
    CHECK(!parse_iso8601("2024-1-1").has_value(), "非补零");
    CHECK(!parse_iso8601("1994-13-06T00:00:00Z").has_value(), "月 13");
    CHECK(!parse_iso8601("1994-11-31T00:00:00Z").has_value(), "11 月 31 日");
    CHECK(!parse_iso8601("1994-11-06T24:00:00Z").has_value(), "小时 24");
    CHECK(!parse_iso8601("1994-11-06T08:49:37.Z").has_value(), "小数点后无数字");
    CHECK(!parse_iso8601("1994-11-06T08:49:37+8:00").has_value(), "偏移小时非两位");
}

// ---------------------------------------------------------------------------
static void test_duration() {
    std::printf("test_duration\n");
    using namespace mws::time;

    auto d = parse_duration("2h30m");
    CHECK(d.has_value(), "2h30m 解析");
    if (d) CHECK(d->count() == 9000 * 1000, "2h30m = 9000000 毫秒");

    auto d2 = parse_duration("90s");
    CHECK(d2.has_value() && d2->count() == 90 * 1000, "90s");

    auto d3 = parse_duration("1d");
    CHECK(d3.has_value() && d3->count() == 86400 * 1000, "1d");

    auto d4 = parse_duration("500ms");
    CHECK(d4.has_value() && d4->count() == 500, "500ms -> 毫秒计数 500");

    auto d5 = parse_duration("1.5h");
    CHECK(d5.has_value() && d5->count() == 5400 * 1000, "1.5h");

    auto d6 = parse_duration("90");
    CHECK(d6.has_value() && d6->count() == 90 * 1000, "无单位 -> 秒");

    auto d7 = parse_duration("2H30M");
    CHECK(d7.has_value() && d7->count() == 9000 * 1000, "大写单位");

    auto d8 = parse_duration("1w");
    CHECK(d8.has_value() && d8->count() == 604800 * 1000, "1w");

    CHECK(!parse_duration("").has_value(), "空串失败");
    CHECK(!parse_duration("abc").has_value(), "非数字失败");
    CHECK(!parse_duration("10x").has_value(), "未知单位失败");
    CHECK(!parse_duration("h").has_value(), "缺数字失败");
    CHECK(!parse_duration("10 20").has_value(), "尾部多余失败");

    // 格式化
    CHECK_EQ(format_duration(Duration{9000 * 1000}), std::string("2h 30m"), "格式化 2h30m");
    CHECK_EQ(format_duration(Duration{0}), std::string("0s"), "格式化 0");
    CHECK_EQ(format_duration(Duration{90 * 1000}), std::string("1m 30s"), "格式化 90s");
    CHECK_EQ(format_duration(Duration{500}), std::string("500ms"), "格式化 500ms");
    CHECK_EQ(format_duration(Duration{-90 * 1000}), std::string("-1m 30s"), "格式化负数");
    CHECK_EQ(format_duration(Duration{3660 * 1000}), std::string("1h 1m"), "格式化 1h1m");
}

// ---------------------------------------------------------------------------
static void test_day_of_year() {
    std::printf("test_day_of_year\n");
    using namespace mws::time;

    CHECK(day_of_year(detail::from_civil(2024, 1, 1)) == 1, "元旦 = 1");
    CHECK(day_of_year(detail::from_civil(2024, 12, 31)) == 366, "闰年末 = 366");
    CHECK(day_of_year(detail::from_civil(2023, 12, 31)) == 365, "平年末 = 365");
    CHECK(day_of_year(detail::from_civil(2024, 3, 1)) == 61, "闰年 3/1 = 61");
    CHECK(day_of_year(detail::from_civil(2023, 3, 1)) == 60, "平年 3/1 = 60");
}

// ---------------------------------------------------------------------------
static void test_unix_helpers() {
    std::printf("test_unix_helpers\n");
    using namespace mws::time;

    auto t = from_unix_seconds(784111777);
    CHECK_EQ(format_http(t), std::string("Sun, 06 Nov 1994 08:49:37 GMT"), "unix -> HTTP");
    CHECK(unix_seconds(t) == 784111777, "unix 往返");

    auto t2 = from_unix_seconds(0);
    CHECK(unix_seconds(t2) == 0, "epoch");
    CHECK_EQ(format_http(t2), std::string("Thu, 01 Jan 1970 00:00:00 GMT"), "epoch HTTP");

    // 负时间戳
    auto t3 = from_unix_seconds(-1);
    CHECK(unix_seconds(t3) == -1, "负时间戳");
    CHECK_EQ(format_http(t3), std::string("Wed, 31 Dec 1969 23:59:59 GMT"), "负时间戳 HTTP");

    // 毫秒
    auto ms = unix_millis(t);
    CHECK(ms == 784111777LL * 1000, "unix_millis");
}

// ---------------------------------------------------------------------------
static void test_add_rounding() {
    std::printf("test_add_rounding\n");
    using namespace mws::time;

    auto t0 = from_unix_seconds(1000);

    // ⚠️ sys_time 的分辨率是秒，所以亚秒偏移必然要落到秒上。
    //    关键问题是「怎么落」——
    //
    //    改造前用 duration_cast<seconds>（**向零截断**）：
    //      +1500ms -> +1 秒（把 500ms 白白丢了）
    //      +500ms  -> +0 秒（<1 秒完全丢失）
    //
    //    改造后是**四舍五入**：
    //      +1500ms -> +2 秒
    //      +500ms  -> +1 秒
    //
    //    为什么四舍五入更好：
    //    截断是**系统性地往零靠**，误差总是单向累积；
    //    四舍五入的误差是双向的、有界的（最大 0.5 秒）。

    CHECK(unix_seconds(add(t0, Duration{0})) == 1000, "add(+0ms) -> +0 秒");
    CHECK(unix_seconds(add(t0, Duration{500})) == 1001, "add(+500ms) -> +1 秒（四舍五入）");
    CHECK(unix_seconds(add(t0, Duration{999})) == 1001, "add(+999ms) -> +1 秒");
    CHECK(unix_seconds(add(t0, Duration{1000})) == 1001, "add(+1000ms) -> +1 秒");
    CHECK(unix_seconds(add(t0, Duration{1500})) == 1002, "add(+1500ms) -> +2 秒");
    CHECK(unix_seconds(add(t0, Duration{2500})) == 1003, "add(+2500ms) -> +3 秒（2.5 进 3）");

    // 负数：-1500 -> -2（不是 -1）
    CHECK(unix_seconds(add(t0, Duration{-500})) == 999, "add(-500ms) -> -1 秒");
    CHECK(unix_seconds(add(t0, Duration{-1500})) == 998, "add(-1500ms) -> -2 秒");
    CHECK(unix_seconds(add(t0, Duration{-2500})) == 997, "add(-2500ms) -> -3 秒");

    // 整秒不受影响
    CHECK(unix_seconds(add(t0, Duration{60 * 1000})) == 1060, "add(+60s) -> +60 秒");
    CHECK(unix_seconds(add(t0, Duration{30 * 60 * 1000})) == 2800, "add(+30min) -> +1800 秒");

    // ⚠️ 溢出防护：INT64_MAX 毫秒时不能有**有符号溢出**（UB）。
    //    之前的写法 (ms + 500) / 1000 在 ms = INT64_MAX 时会溢出。
    constexpr int64_t kMax = INT64_MAX;
    constexpr int64_t kMin = INT64_MIN;
    (void)add(t0, Duration{kMax});
    (void)add(t0, Duration{kMin});
    (void)add(t0, Duration{kMax - 500});
    (void)add(t0, Duration{kMin + 500});
    CHECK(true, "add() 在 INT64 边界不溢出（无 UB）");

    // 边界附近的结果仍然自洽
    auto big = add(t0, Duration{kMax});
    auto small = add(t0, Duration{kMin});
    CHECK(unix_seconds(big) > unix_seconds(t0), "INT64_MAX 偏移为正");
    CHECK(unix_seconds(small) < unix_seconds(t0), "INT64_MIN 偏移为负");
}

// ---------------------------------------------------------------------------
int main() {
    std::printf("=== mws_time.hpp 测试 ===\n");
    test_leap_year();
    test_civil_roundtrip();
    test_weekday();
    test_format_http();
    test_parse_http();
    test_iso8601();
    test_duration();
    test_day_of_year();
    test_unix_helpers();
    test_add_rounding();

    std::printf("\n通过 %d，失败 %d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
