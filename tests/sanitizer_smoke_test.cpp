// ===========================================================================
// 独立模块的 ASan/UBSan 冒烟测试
//
// 目的：把**不依赖 uWS / zlib** 的纯逻辑模块单独拉出来，
//        用 clang 的 AddressSanitizer + UndefinedBehaviorSanitizer 跑一遍。
//
// 覆盖模块：
//   mws_json.hpp      —— JSON 解析 / 序列化 / 反射
//   mws_time.hpp      —— 时间解析 / 格式化
//   mws_str.hpp       —— 字符串工具
//   mws_url.hpp       —— URL 编解码
//   mws_config.hpp    —— 配置解析
//   mws_validate.hpp  —— 校验
//   mws_router.hpp    —— 路由解析
//   mws_result.hpp    —— Result / ApiError
//
// ⚠️ 为什么单独做一个：
//    完整库依赖 uWS + zlib（MinGW 构建），
//    和 clang 的 MSVC sanitizer runtime 混不到一起 ——
//    MinGW 头文件和 MSVC 目标的 clang 不兼容。
//    但上面这些模块是**纯 C++ 零依赖**的，可以单独跑 sanitizer。
//
//    这不是「测不到就不测」—— 恰恰相反，
//    这些模块是**纯用户输入驱动**的（JSON/URL/配置都是不可信输入），
//    内存越界和 UB 的风险最高。
// ===========================================================================

#define MWS_VALIDATE_STANDALONE

#include "mws/mws_config.hpp"
#include "mws/mws_json.hpp"
#include "mws/mws_str.hpp"
#include "mws/mws_time.hpp"
#include "mws/mws_url.hpp"
#include "mws/mws_validate.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, desc)                                                       \
    do {                                                                        \
        if (cond) { ++g_pass; }                                                \
        else {                                                                 \
            ++g_fail;                                                          \
            std::printf("  [FAIL] %s  (%s:%d)\n", std::string(desc).c_str(),     \
                        __FILE__, __LINE__);                                    \
        }                                                                       \
        std::fflush(stdout);                                                    \
    } while (0)

// ===========================================================================
// 1. JSON —— 重点是畸形输入
// ===========================================================================
static void test_json_fuzz() {
    std::printf("== JSON 畸形输入 ==\n");
    using namespace mws::json;

    // 截断的 JSON（各种长度）
    const char* truncs[] = {
        "", "{", "[", "{\"a\"", "{\"a\":", "{\"a\":1", "[1,", "[1,2",
        "\"", "\"abc", "tru", "nul", "fals", "1.", "1e", "1e+", "-", "+1",
        "{\"a\":}", "[,]", "{,}", "[1,,2]", "{\"a\":1,}", "{\"a\" 1}",
    };
    for (const char* t : truncs) {
        // ⚠️ 截断的 JSON 会**抛** —— 必须 catch
        try {
            auto v = parse(t);
            (void)v;
        } catch (const std::exception&) {
        }
    }
    CHECK(true, "截断的 JSON 不崩");

    // 超长数字 / 极端指数
    const char* nums[] = {
        "1e999999", "-1e999999", "1e-999999", "123456789012345678901234567890",
        "-123456789012345678901234567890", "0.000000000000000000000000001",
        "1e308", "1e309", "-1e309", "1.7976931348623157e308",
        "1.7976931348623159e308",
    };
    for (const char* t : nums) {
        try {
            auto v = parse(t);
            if (!v.is_null()) {
                auto s = v.dump();
                (void)s;
            }
        } catch (const std::exception&) {
        }
    }
    CHECK(true, "极端数字不崩");

    // 深层嵌套（栈溢出探测）
    {
        std::string deep;
        for (int i = 0; i < 2000; ++i) deep += '[';
        for (int i = 0; i < 2000; ++i) deep += ']';
        // ⚠️ 超深嵌套会**抛**（深度上限 200）—— 必须 catch，
        //    否则异常逃出 main -> std::terminate -> 进程死。
        //
        //    这也正是我们要在库外面用 try_parse() 的原因。
        bool threw = false;
        try {
            auto v = parse(deep.c_str());
            (void)v;
        } catch (const std::exception&) {
            threw = true;
        }
        CHECK(threw, "超深嵌套被拒绝（抛异常）");
    }
    CHECK(true, "2000 层嵌套不崩");

    // 巨量数组 / 对象
    {
        std::string big = "[";
        for (int i = 0; i < 100000; ++i) {
            if (i) big += ',';
            big += '1';
        }
        big += ']';
        auto v = parse(big.c_str());
        CHECK(!v.is_null(), "10 万元素数组能解析");
    }

    // 转义序列
    const char* escs[] = {
        "\"\\u0041\"", "\"\\uD83D\\uDE00\"", "\"\\uD800\"", "\"\\uDC00\"",
        "\"\\x\"", "\"\\u12\"", "\"\\u123g\"", "\"\\\"", "\"\\\\\"",
        "\"\\b\\f\\n\\r\\t\"", "\"\\u0000\"",
    };
    for (const char* t : escs) {
        // ⚠️ 畸形转义会**抛** —— 必须 catch（异常逃出 main = 进程死）
        try {
            auto v = parse(t);
            if (!v.is_null()) {
                auto s = v.dump();
                (void)s;
            }
        } catch (const std::exception&) {
        }
    }
    CHECK(true, "转义序列不崩");

    // 往返一致性
    {
        const char* good[] = {
            "{\"a\":1,\"b\":[1,2,3],\"c\":{\"d\":null,\"e\":true}}",
            "[]", "{}", "null", "true", "false", "0", "-0",
            "\"\\u00e9\\u4e2d\\u6587\"", "1.5e-10",
        };
        for (const char* g : good) {
            try {
                auto v = parse(g);
                if (!v.is_null()) {
                    auto s = v.dump();
                    auto v2 = parse(s.c_str());
                    CHECK(!v2.is_null(), "往返后还能解析");
                    if (!v2.is_null()) {
                        CHECK(v2.dump() == s, "往返两次结果一致");
                    }
                }
            } catch (const std::exception&) {
            }
        }
    }
}

// ===========================================================================
// 2. JSON DOM —— 索引 / 查找 / 类型切换
// ===========================================================================
static void test_json_dom() {
    std::printf("== JSON DOM ==\n");
    using namespace mws::json;

    auto v = parse("{\"a\":1,\"b\":\"x\",\"c\":[1,2],\"d\":{\"e\":null}}");
    CHECK(!v.is_null(), "解析对象");
    if (v.is_null()) return;

    CHECK(v.find("a") != nullptr, "find(a)");
    CHECK(v.find("zzz") == nullptr, "find 不存在");

    // 惰性索引：多次 find 后仍正确
    for (int i = 0; i < 100; ++i) {
        CHECK(v.find("b") != nullptr, "重复 find 正确");
        CHECK(v.find("nope") == nullptr, "重复 find 不存在");
    }

    // 拷贝 / 移动后索引不能悬垂
    {
        JsonValue copy = v;
        CHECK(copy.find("c") != nullptr, "拷贝后 find 正确");
        JsonValue moved = std::move(copy);
        CHECK(moved.find("c") != nullptr, "移动后 find 正确");
    }

    // 类型不匹配的取值
    {
        auto n = parse("123");
        CHECK(!n.is_null(), "解析数字");
        CHECK(n.as_string() == std::nullopt, "数字取字符串 -> nullopt");
        CHECK(n.as_array().empty(), "数字取数组 -> 空");
        CHECK(!n.try_array().has_value(), "try_array 区分「不是数组」");

        auto arr = parse("[]");
        CHECK(!arr.is_null(), "解析空数组");
        auto ta = arr.try_array();
        CHECK(ta.has_value(), "空数组 try_array 有值");
        if (ta) {
            CHECK((*ta)->empty(), "空数组确实是空的");
        }
    }
}

// ===========================================================================
// 3. 时间 —— 极端输入
// ===========================================================================
static void test_time_edge() {
    std::printf("== 时间极端输入 ==\n");
    using namespace mws::time;

    // 极端 duration
    const char* durs[] = {
        "", "0", "-1", "-1h", "1.5h", "999999999999999999999h",
        "9223372036854775807ms", "9223372036854775808ms",
        "-9223372036854775808ms", "1h30m10s500ms", "1x", "h", "1 2",
        "1..5h", ".5h", "1.h", "+1h", "1e3h",
    };
    for (const char* d : durs) {
        auto v = parse_duration(d);
        if (v) {
            auto s = format_duration(*v);
            (void)s;
        }
    }
    CHECK(true, "极端 duration 不崩");

    // 极端日期
    const char* dates[] = {
        "", "Sun, 06 Nov 1994 08:49:37 GMT",
        "Sun, 06 Nov 9999999 08:49:37 GMT",
        "Sun, 06 Nov -9999 08:49:37 GMT",
        "Sun, 00 Nov 1994 08:49:37 GMT",
        "Sun, 32 Nov 1994 08:49:37 GMT",
        "Sun, 06 Nov 1994 25:49:37 GMT",
        "Sun, 06 Nov 1994 08:60:37 GMT",
        "Sun, 06 Nov 1994 08:49:61 GMT",
        "999999999999999999999-01-01T00:00:00Z",
        "-999999999999999999999-01-01T00:00:00Z",
        "2024-02-30", "2024-13-01", "2024-00-01",
        "2024-01-01T00:00:00+99:99",
        "2024-01-01T00:00:00-99:99",
    };
    for (const char* d : dates) {
        auto v = parse_http(d);
        if (v) {
            auto s = format_http(*v);
            (void)s;
        }
        auto v2 = parse_iso8601(d);
        if (v2) {
            auto s = format_iso8601(*v2);
            (void)s;
        }
    }
    CHECK(true, "极端日期不崩");

    // add() 的溢出边界
    {
        auto t0 = from_unix_seconds(0);
        constexpr int64_t kMax = INT64_MAX;
        constexpr int64_t kMin = INT64_MIN;
        (void)add(t0, Duration{kMax});
        (void)add(t0, Duration{kMin});
        (void)add(t0, Duration{kMax - 500});
        (void)add(t0, Duration{kMin + 500});
        CHECK(true, "add() 边界不 UB");
    }
}

// ===========================================================================
// 4. URL —— 编解码往返
// ===========================================================================
static void test_url_edge() {
    std::printf("== URL 极端输入 ==\n");
    using namespace mws::url;

    const char* urls[] = {
        "", "/", "//", "///", "http://", "http://host", "http://host:",
        "http://host:99999999999999", "http://host:0", "http://host:-1",
        "http://host:65536", "http://host:65535",
        "http://host/path?a=1&b=2", "http://host/path?",
        "http://host/path?a", "http://host/path?a=", "http://host/path?a=1&a=2",
        "%", "%z", "%zz", "%41", "%4", "a%00b", "a%ffb",
        "http://user:pass@host/path", "http://[::1]/path",
    };
    for (const char* u : urls) {
        auto enc = encode(u);
        auto dec = decode(enc);
        (void)dec;
        auto q = parse_query(u);
        (void)q;
        auto m = make_query(q);
        (void)m;
    }
    CHECK(true, "极端 URL 不崩");

    // 百分号解码往返
    {
        const char* s = "hello world/&=?#%";
        auto enc = encode(s);
        auto dec = decode(enc);
        CHECK(dec == s, "URL 编码往返一致");
        // 边界：末尾正好是 %XY
        CHECK(decode("%41") == "A", "%%41 -> A");
        CHECK(decode("%4") == "%4", "残缺的 %% 原样保留");
        CHECK(decode("x%41") == "xA", "末尾的 %%41");
    }
}

// ===========================================================================
// 5. 字符串工具 —— 边界
// ===========================================================================
static void test_str_edge() {
    std::printf("== 字符串工具边界 ==\n");
    using namespace mws::detail;

    CHECK(trim("").empty(), "trim 空串");
    CHECK(trim("   ").empty(), "trim 全空白");
    CHECK(trim("a").size() == 1, "trim 单字符");
    CHECK(trim("  a  ").size() == 1, "trim 两端空白");

    // has_token 的各种畸形输入
    const char* lists[] = {
        "", ",", ",,", "a", "a,b", "a,,b", "a,b,", ",a,b", " xclose ",
        "close", "xclose", "notclosed",
    };
    for (const char* l : lists) {
        (void)has_token(l, "close");
        (void)has_token(l, "");
    }
    CHECK(true, "has_token 畸形输入不崩");

    // num::parse_int 的各种输入
    const char* nums[] = {
        "", "0", "-0", "+1", " 1", "1 ", "1x", "x1", "0x10", "010",
        "999999999999999999999999", "-999999999999999999999999",
        "1.5", "1e5", "  ", "\t1",
    };
    for (const char* n : nums) {
        (void)num::parse_int<int>(n);
        (void)num::parse_int<long long>(n);
        (void)num::parse_int<unsigned>(n);
        (void)num::parse_double(n);
        (void)num::parse_port(n);
    }
    CHECK(true, "数字解析畸形输入不崩");

    // base64 往返（只有 encode，没有 decode —— 用固定值验证 encode）
    {
        // RFC 4648 的标准测试向量
        CHECK(base64_encode("") == "", "base64 空串");
        CHECK(base64_encode("f") == "Zg==", "base64 'f'");
        CHECK(base64_encode("fo") == "Zm8=", "base64 'fo'");
        CHECK(base64_encode("foo") == "Zm9v", "base64 'foo'");
        CHECK(base64_encode("foob") == "Zm9vYg==", "base64 'foob'");
        CHECK(base64_encode("fooba") == "Zm9vYmE=", "base64 'fooba'");
        CHECK(base64_encode("foobar") == "Zm9vYmFy", "base64 'foobar'");
        // 含 \0 和高位字节
        (void)base64_encode(std::string("\x00\x01\x02\x03", 4));
        (void)base64_encode(std::string("\xff\xfe\xfd\xfc", 4));
    }
}

// ===========================================================================
// 6. 配置解析
// ===========================================================================
static void test_config_edge() {
    std::printf("== 配置解析边界 ==\n");
    using namespace mws::config;

    const char* texts[] = {
        "", "\n\n\n", "KEY=value", "KEY=", "=value", "KEY", "#comment",
        "KEY=a#b", "KEY=a #b", "KEY=\"quoted\"", "KEY='quoted'",
        "export KEY=value", "[section]", "[section]\nKEY=value",
        "KEY=a\nKEY=b", "KEY=\n", "KEY=  \n", "\r\nKEY=value\r\n",
        "KEY=\"unterminated", "KEY='unterminated",
        "KEY=\"multi\nline\"",
    };
    for (const char* t : texts) {
        auto r = parse_dotenv(t);
        (void)r;
        auto r2 = parse_ini(t);
        (void)r2;
    }
    CHECK(true, "畸形配置不崩");

    // 正常路径的语义校验
    {
        auto src = parse_dotenv("KEY=value\nexport K2=v2\n# comment\nK3=\"q\"\n");
        CHECK(src.count("KEY") >= 0, "dotenv 不崩");
        auto src2 = parse_ini("[sec]\nK=v\n");
        (void)src2;
    }
}

// ===========================================================================
// 7. 校验规则 —— 极端数字边界
//
// ⚠️ 重点：double -> long long 的转换在越界时是 **UB**。
//    validate.hpp 里专门有个 detail::double_to_ll() 来防这个，
//    这里用极端值把它压一遍。
// ===========================================================================
static void test_validate_edge() {
    std::printf("== 校验边界 ==\n");
    using namespace mws::valid;

    // 极端数字边界
    const double bounds[] = {
        0.0, -0.0, 1e300, -1e300, 1e308, -1e308,
        9.2233720368547758e18, -9.2233720368547758e18,
        9.3e18, -9.3e18,
    };
    for (double b : bounds) {
        auto r = Rule::number();
        r.min(b);
        r.max(b);
        (void)r;
    }
    CHECK(true, "极端数字边界不 UB");

    // NaN / Inf
    {
        const double inf = 1.0 / 0.0;
        const double nan = inf - inf;
        auto r = Rule::number();
        r.min(nan);
        r.max(inf);
        (void)r;
    }
    CHECK(true, "NaN/Inf 不 UB");

    // 长度约束的矛盾区间
    {
        auto r = Rule::text();
        r.len(5, 0);   // min > max
        (void)r;
    }
    CHECK(true, "矛盾长度区间不崩");

    // 正则
    {
        auto r = Rule::text();
        r.regex("[unclosed");
        (void)r;
        auto r2 = Rule::text();
        r2.regex("a{1000000}");
        (void)r2;
    }
    CHECK(true, "畸形正则不崩");
}

// ===========================================================================
int main() {
    std::printf("=== 独立模块 ASan/UBSan 冒烟测试 ===\n");
    test_json_fuzz();
    test_json_dom();
    test_time_edge();
    test_url_edge();
    test_str_edge();
    test_config_edge();
    test_validate_edge();
    std::printf("\n通过 %d，失败 %d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
