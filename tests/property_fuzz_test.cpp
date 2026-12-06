// ===========================================================================
// 属性测试（Property-Based Testing）/ 模糊测试
//
// 为什么需要这个
// --------------
// 普通的单元测试只能验证「作者想到的那些情况」。
// 属性测试验证的是**不变量（invariant）**——
// 只要不变量成立，任何随机输入都必须满足它。
//
// 这类测试特别擅长发现：
//   * 边界 off-by-one（0、1、最大值、最大值+1、负数）
//   * 编码/解码不对称
//   * 整数溢出 / 截断
//   * 空输入、超长输入、畸形输入
//   * 幂等性被破坏
//
// 覆盖的纯逻辑模块
// ----------------
//   * mws::detail::url     —— URL 百分号编码/解码 往返一致性
//   * mws::detail::time    —— 民用日期转换 往返一致性
//   * mws::detail::str     —— base64 编码 / trim / cookie
//   * mws::json            —— JSON 解析/序列化 往返幂等
//   * mws::detail_route    —— 路由路径解析
//
// 随机源
// ------
// 用固定种子 -> 失败可复现；环境变量 MWS_FUZZ_SEED 可换种子做「模糊搜索」。
// ===========================================================================

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "mws/mws.hpp"
#include "mws/mws_json.hpp"
#include "mws/mws_router.hpp"
#include "mws/mws_str.hpp"
#include "mws/mws_time.hpp"
#include "mws/mws_url.hpp"

static int g_pass = 0;
static int g_fail = 0;
static std::string g_ctx;

// ---- 随机数发生器 ----
//
// ⚠️ 必须在使用它的函数**之前**声明 ——
//    属性函数都在上面，main 在下面。
static std::mt19937 g_rng_storage;
static std::mt19937* g_rng_ptr() { return &g_rng_storage; }

#define CHECK_CTX(cond, msg)                                                 \
    do {                                                                     \
        if (cond) {                                                          \
            ++g_pass;                                                        \
        } else {                                                             \
            ++g_fail;                                                        \
            std::printf("  [FAIL] %s\n", msg);                               \
            std::printf("         输入: %s\n", g_ctx.c_str());                \
            std::fflush(stdout);                                             \
        }                                                                    \
    } while (0)

// ---------------------------------------------------------------------------
// 随机数据生成器
// ---------------------------------------------------------------------------

static std::string rand_bytes(std::mt19937& rng, size_t max_len) {
    std::uniform_int_distribution<size_t> len_dist(0, max_len);
    std::uniform_int_distribution<int> byte_dist(0, 255);
    const size_t n = len_dist(rng);
    std::string s;
    s.resize(n);
    for (size_t i = 0; i < n; ++i) {
        s[i] = static_cast<char>(byte_dist(rng));
    }
    return s;
}

static std::string rand_text(std::mt19937& rng, size_t max_len) {
    std::uniform_int_distribution<size_t> len_dist(0, max_len);
    std::uniform_int_distribution<int> ch_dist(32, 126);
    const size_t n = len_dist(rng);
    std::string s;
    s.resize(n);
    for (size_t i = 0; i < n; ++i) {
        s[i] = static_cast<char>(ch_dist(rng));
    }
    return s;
}

// 生成可能包含 URL 特殊字符的串
static std::string rand_url_ish(std::mt19937& rng, size_t max_len) {
    static const char* specials = "%/?#&=+:;@[]!$'()*,<>{}|\\^`~\"";
    const size_t n_special = std::strlen(specials);
    std::uniform_int_distribution<size_t> len_dist(0, max_len);
    std::uniform_int_distribution<int> kind(0, 9);
    std::uniform_int_distribution<int> byte_dist(0, 255);
    std::uniform_int_distribution<size_t> sp_dist(0, n_special - 1);

    const size_t n = len_dist(rng);
    std::string s;
    s.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        if (kind(rng) % 2 == 0) {
            s += specials[sp_dist(rng)];
        } else {
            s += static_cast<char>(byte_dist(rng));
        }
    }
    return s;
}

// ===========================================================================
// 属性 1：URL 百分号编码 / 解码 往返一致
//
// 不变量：decode(encode(s)) == s
// ===========================================================================
static void prop_url_roundtrip() {
    std::printf("== 属性：URL 编解码往返 ==\n");
    auto& rng = *g_rng_ptr();

    int violations = 0;
    for (int iter = 0; iter < 20000; ++iter) {
        const std::string s = rand_url_ish(rng, 40);
        g_ctx = "s=\"" + s + "\"";

        const std::string encoded = mws::url::encode(s);
        const std::string decoded = mws::url::decode(encoded);

        if (decoded != s) {
            if (violations++ < 3) {
                CHECK_CTX(false, "URL 编解码往返不一致");
            }
        }

        // 不变量 2：编码结果里的 '%' 一定后面跟两个十六进制位
        for (size_t i = 0; i < encoded.size(); ++i) {
            if (encoded[i] == '%') {
                if (i + 2 >= encoded.size() ||
                    !std::isxdigit(static_cast<unsigned char>(encoded[i + 1])) ||
                    !std::isxdigit(static_cast<unsigned char>(encoded[i + 2]))) {
                    CHECK_CTX(false, "编码结果里有非法的 % 转义");
                    violations++;
                    break;
                }
                i += 2;
            }
        }
    }
    CHECK_CTX(violations == 0, "URL 编解码往返一致（20000 例）");
}

// ===========================================================================
// 属性 2：URL 编码稳定性
//
// 不变量：encode 之后，unreserved 字符仍然原样保留
// ===========================================================================
static void prop_url_stable() {
    std::printf("== 属性：URL 编码稳定性 ==\n");
    auto& rng = *g_rng_ptr();

    int violations = 0;
    for (int iter = 0; iter < 10000; ++iter) {
        const std::string s = rand_url_ish(rng, 40);
        g_ctx = "s=\"" + s + "\"";

        const std::string e1 = mws::url::encode(s);
        const std::string e2 = mws::url::encode(e1);

        for (char c : e1) {
            const auto u = static_cast<unsigned char>(c);
            if (std::isalnum(u) || c == '-' || c == '_' || c == '.' || c == '~') {
                if (e2.find(c) == std::string::npos) {
                    CHECK_CTX(false, "URL 编码不稳定：unreserved 字符丢失");
                    violations++;
                    break;
                }
            }
        }
    }
    CHECK_CTX(violations == 0, "URL 编码稳定（10000 例）");
}

// ===========================================================================
// 属性 3：base64 长度不变量
//
// 不变量：|base64(s)| == 4 * ceil(|s| / 3)
// ===========================================================================
static void prop_base64_length() {
    std::printf("== 属性：base64 长度 ==\n");
    auto& rng = *g_rng_ptr();

    int violations = 0;
    for (int iter = 0; iter < 20000; ++iter) {
        const std::string s = rand_bytes(rng, 200);
        g_ctx = "len=" + std::to_string(s.size());

        const std::string enc = mws::detail::base64_encode(s);
        const size_t expect = ((s.size() + 2) / 3) * 4;
        if (enc.size() != expect) {
            CHECK_CTX(false, "base64 编码长度不符合 4*ceil(n/3)");
            violations++;
        }
        // 不变量：输出只含 base64 字母表 + '='
        for (char c : enc) {
            const bool ok = std::isalnum(static_cast<unsigned char>(c)) ||
                            c == '+' || c == '/' || c == '=';
            if (!ok) {
                CHECK_CTX(false, "base64 输出含非法字符");
                violations++;
                break;
            }
        }
    }
    CHECK_CTX(violations == 0, "base64 长度/字符集不变量成立（20000 例）");
}

// ===========================================================================
// 属性 4：民用日期转换 往返一致
//
// 不变量：days_from_civil(civil_from_days(n)) == n
// ===========================================================================
static void prop_civil_roundtrip() {
    std::printf("== 属性：日期转换往返 ==\n");
    auto& rng = *g_rng_ptr();

    std::uniform_int_distribution<int64_t> dist(-100000, 100000);
    int violations = 0;

    for (int iter = 0; iter < 100000; ++iter) {
        const int64_t n = dist(rng);
        int y = 0;
        unsigned mo = 0;
        unsigned d = 0;
        mws::time::detail::civil_from_days(n, y, mo, d);
        const int64_t back = mws::time::detail::days_from_civil(y, mo, d);
        g_ctx = "n=" + std::to_string(n) + " -> y=" + std::to_string(y) +
                " m=" + std::to_string(mo) + " d=" + std::to_string(d);

        if (back != n) {
            CHECK_CTX(false, "日期转换往返不一致");
            violations++;
        }
        if (mo < 1 || mo > 12 || d < 1 || d > 31) {
            CHECK_CTX(false, "转换出的月/日越界");
            violations++;
        }
    }
    CHECK_CTX(violations == 0, "日期转换往返一致（100000 例）");
}

// ===========================================================================
// 属性 5：ISO 8601 格式化 -> 解析 往返一致
// ===========================================================================
static void prop_iso_roundtrip() {
    std::printf("== 属性：ISO 8601 往返 ==\n");
    auto& rng = *g_rng_ptr();

    std::uniform_int_distribution<int64_t> ts_dist(-2000000000LL, 4000000000LL);
    int violations = 0;

    for (int iter = 0; iter < 20000; ++iter) {
        const int64_t ts = ts_dist(rng);
        const std::chrono::sys_time t{std::chrono::seconds{ts}};
        const auto c = mws::time::detail::to_civil(t);

        std::string iso;
        mws::time::detail::put_civil_datetime(iso, c);

        const auto parsed = mws::time::parse_iso8601(iso);
        g_ctx = "ts=" + std::to_string(ts) + " iso=" + iso;

        if (!parsed) {
            CHECK_CTX(false, "自己生成的 ISO 串解析失败");
            violations++;
            continue;
        }
        const int64_t back = std::chrono::duration_cast<std::chrono::seconds>(
                                 parsed->time_since_epoch())
                                 .count();
        if (back != ts) {
            CHECK_CTX(false, "ISO 往返不一致");
            violations++;
        }
    }
    CHECK_CTX(violations == 0, "ISO 8601 往返一致（20000 例）");
}

// ===========================================================================
// 属性 6：JSON 序列化 -> 解析 -> 序列化 幂等
// ===========================================================================
static std::string rand_json_value(std::mt19937& rng, int depth);

static std::string rand_json_text(std::mt19937& rng, int depth) {
    std::uniform_int_distribution<int> kind(0, depth < 3 ? 6 : 4);
    switch (kind(rng)) {
        case 0:
            return "null";
        case 1:
            return "true";
        case 2:
            return "false";
        case 3: {
            std::uniform_int_distribution<int> d(0, 1000000);
            return std::to_string(d(rng));
        }
        case 4: {
            std::uniform_real_distribution<double> d(-1e9, 1e9);
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.6g", d(rng));
            return buf;
        }
        case 5: {
            const std::string s = rand_text(rng, 30);
            return mws::json::to_json(s);
        }
        default: {
            // 对象
            std::uniform_int_distribution<int> n(0, 5);
            std::uniform_int_distribution<int> keys(0, 4);
            std::string out = "{";
            const int cnt = n(rng);
            for (int i = 0; i < cnt; ++i) {
                if (i) out += ",";
                const std::string k = "k" + std::to_string(keys(rng));
                out += mws::json::to_json(k);
                out += ":";
                out += rand_json_value(rng, depth + 1);
            }
            out += "}";
            return out;
        }
    }
}

static std::string rand_json_value(std::mt19937& rng, int depth) {
    std::uniform_int_distribution<int> kind(0, depth < 3 ? 6 : 4);
    switch (kind(rng)) {
        case 0:
            return "null";
        case 1:
            return "true";
        case 2:
            return "false";
        case 3: {
            std::uniform_int_distribution<int> d(0, 1000000);
            return std::to_string(d(rng));
        }
        case 4: {
            std::uniform_real_distribution<double> d(-1e9, 1e9);
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.6g", d(rng));
            return buf;
        }
        case 5: {
            const std::string s = rand_text(rng, 30);
            return mws::json::to_json(s);
        }
        default: {
            // 数组
            std::uniform_int_distribution<int> n(0, 5);
            std::string out = "[";
            const int cnt = n(rng);
            for (int i = 0; i < cnt; ++i) {
                if (i) out += ",";
                out += rand_json_value(rng, depth + 1);
            }
            out += "]";
            return out;
        }
    }
}

static void prop_json_idempotent() {
    std::printf("== 属性：JSON 往返幂等 ==\n");
    auto& rng = *g_rng_ptr();

    int violations = 0;
    for (int iter = 0; iter < 10000; ++iter) {
        const std::string raw = rand_json_text(rng, 0);
        g_ctx = "raw=" + raw;

        auto parsed = mws::json::try_parse(raw);
        if (!parsed) {
            CHECK_CTX(false, "随机生成的 JSON 解析失败");
            violations++;
            continue;
        }
        const std::string d1 = parsed->dump();
        auto parsed2 = mws::json::try_parse(d1);
        if (!parsed2) {
            CHECK_CTX(false, "dump 后的结果解析失败");
            violations++;
            continue;
        }
        const std::string d2 = parsed2->dump();
        if (d1 != d2) {
            CHECK_CTX(false, "JSON dump 不幂等");
            violations++;
        }
    }
    CHECK_CTX(violations == 0, "JSON dump 幂等（10000 例）");
}

// ===========================================================================
// 属性 7：畸形 JSON 输入绝不能崩溃
// ===========================================================================
static void prop_json_fuzz_no_crash() {
    std::printf("== 属性：畸形 JSON 不崩溃 ==\n");
    auto& rng = *g_rng_ptr();

    static const char* fragments[] = {
        "{",  "}",  "[",  "]",  "\"",  ":",   ",",  "null", "true",
        "false", "0", "-", "1e", "1e+", "\\u", "\\uD", "\"\\u", "1.2.3",
        "--", "/*", "//", "\x01", "\x7f",
    };
    const size_t nfrag = sizeof(fragments) / sizeof(fragments[0]);

    int parsed_ok = 0;
    int rejected = 0;
    int violations = 0;

    for (int iter = 0; iter < 30000; ++iter) {
        std::uniform_int_distribution<int> cnt(1, 6);
        std::uniform_int_distribution<size_t> frag(0, nfrag - 1);
        std::string s;
        const int c = cnt(rng);
        for (int i = 0; i < c; ++i) {
            s += fragments[frag(rng)];
        }
        g_ctx = "s=\"" + s + "\"";

        auto p = mws::json::try_parse(s);
        if (!p) {
            ++rejected;
            continue;
        }
        ++parsed_ok;
        const std::string d = p->dump();
        auto p2 = mws::json::try_parse(d);
        if (!p2) {
            CHECK_CTX(false, "畸形输入解析成功后 dump 反而解析失败");
            violations++;
            continue;
        }
        if (p2->dump() != d) {
            CHECK_CTX(false, "畸形输入解析成功后的 dump 不幂等");
            violations++;
        }
    }
    CHECK_CTX(violations == 0, "畸形 JSON 处理完成（30000 例，无崩溃）");
    std::printf("         （其中 %d 例被接受，%d 例被拒绝）\n",
                parsed_ok, rejected);
}

// ===========================================================================
// 属性 8：随机字节串喂给各种解析器，绝不能崩溃
// ===========================================================================
static void prop_fuzz_parsers() {
    std::printf("== 属性：随机字节喂解析器 ==\n");
    auto& rng = *g_rng_ptr();

    for (int iter = 0; iter < 20000; ++iter) {
        const std::string s = rand_bytes(rng, 60);
        g_ctx = "len=" + std::to_string(s.size());

        (void)mws::json::try_parse(s);
        (void)mws::time::parse_iso8601(s);
        (void)mws::detail_route::parse_path(s);
    }
    CHECK_CTX(true, "随机字节喂解析器无崩溃（20000 例）");
}

// ===========================================================================
// 属性 9：路由路径解析 —— 段数守恒
//
// ⚠️ 正确的不变量（见 mws_router.hpp 的 parse_path）：
//    空段会被**跳过**（`if (!part.empty())`），
//    所以段数 == **非空**的 '/' 分隔段数，而不是 '/' 的个数。
// ===========================================================================
static void prop_route_segments() {
    std::printf("== 属性：路由路径解析 ==\n");
    auto& rng = *g_rng_ptr();

    int violations = 0;
    for (int iter = 0; iter < 10000; ++iter) {
        std::uniform_int_distribution<int> seg_count(0, 6);
        std::uniform_int_distribution<int> seg_len(0, 8);
        std::uniform_int_distribution<int> kind(0, 9);

        std::string path;
        const int n = seg_count(rng);
        for (int i = 0; i < n; ++i) {
            path += "/";
            const int k = kind(rng);
            if (k == 0) {
                path += ":id";
            } else if (k == 1) {
                path += "*";
            } else if (k == 2) {
                path += "";  // 空段（连续 '/'）
            } else {
                const int len = seg_len(rng);
                for (int j = 0; j < len; ++j) {
                    path += static_cast<char>('a' + (kind(rng) % 26));
                }
            }
        }
        g_ctx = "path=\"" + path + "\"";

        // 期望段数 = 非空段数
        size_t expect = 0;
        {
            size_t start = 0;
            while (start <= path.size()) {
                const size_t slash = path.find('/', start);
                const std::string_view part =
                    (slash == std::string_view::npos)
                        ? std::string_view(path).substr(start)
                        : std::string_view(path).substr(start, slash - start);
                if (!part.empty()) ++expect;
                if (slash == std::string_view::npos) break;
                start = slash + 1;
            }
        }

        const auto segs = mws::detail_route::parse_path(path);
        if (segs.size() != expect) {
            CHECK_CTX(false, "路由段数与非空段数不符");
            violations++;
            continue;
        }

        // 不变量：参数段的 param_name 非空且不以 ':' 开头
        for (const auto& s : segs) {
            if (s.is_param) {
                if (s.param_name.empty() || s.param_name.front() == ':') {
                    CHECK_CTX(false, "参数段的 param_name 不合法");
                    violations++;
                    break;
                }
            }
        }
    }
    CHECK_CTX(violations == 0, "路由段数守恒（10000 例）");
}

// ===========================================================================
// 属性 10：JSON 数字往返
//
// 不变量：整数 -> dump -> 解析，数值相等（用 double 比较，
//         对 |v| <= 2^53 的整数是精确的）
// ===========================================================================
static void prop_json_number_roundtrip() {
    std::printf("== 属性：JSON 数字往返 ==\n");
    auto& rng = *g_rng_ptr();

    // 2^53 以内的整数（double 能精确表示）
    std::uniform_int_distribution<int64_t> dist(-9007199254740992LL,
                                                9007199254740992LL);
    int violations = 0;

    for (int iter = 0; iter < 20000; ++iter) {
        const int64_t v = dist(rng);
        const std::string s = std::to_string(v);
        g_ctx = "v=" + s;

        auto p = mws::json::try_parse(s);
        if (!p) {
            CHECK_CTX(false, "整数解析失败");
            violations++;
            continue;
        }
        const auto num = p->as_number();
        if (!num || static_cast<int64_t>(*num) != v) {
            CHECK_CTX(false, "整数往返丢精度");
            violations++;
            continue;
        }
        const std::string d = p->dump();
        auto p2 = mws::json::try_parse(d);
        if (!p2) {
            CHECK_CTX(false, "整数 dump 后解析失败");
            violations++;
            continue;
        }
        const auto num2 = p2->as_number();
        if (!num2 || *num2 != *num) {
            CHECK_CTX(false, "整数 dump 往返不一致");
            violations++;
        }
    }
    CHECK_CTX(violations == 0, "JSON 数字往返无损（20000 例）");
}

// ===========================================================================
// 属性 11：trim 的基本不变量
//
// ⚠️ trim 的契约（见 mws_str.hpp）：
//    trim()      —— 只去「空格 / 制表符」
//    trim_crlf() —— 去「空格 / 制表符 / CR / LF」
//    所以这里必须分别验证，不能混用。
// ===========================================================================
static void prop_str_trim() {
    std::printf("== 属性：字符串 trim ==\n");
    auto& rng = *g_rng_ptr();

    int violations = 0;
    for (int iter = 0; iter < 10000; ++iter) {
        std::string s = rand_text(rng, 40);
        static const char* ws = " \t\n\r";
        s = std::string(1 + (rng() % 3), ws[rng() % 4]) + s +
            std::string(1 + (rng() % 3), ws[rng() % 4]);
        g_ctx = "s=\"" + s + "\"";

        // ---- trim：只去 空格 / 制表符 ----
        const std::string_view t = mws::detail::trim(s);
        if (!t.empty()) {
            const auto f = static_cast<unsigned char>(t.front());
            const auto b = static_cast<unsigned char>(t.back());
            if (f == ' ' || f == '\t' || b == ' ' || b == '\t') {
                CHECK_CTX(false, "trim 后两端还有空格/制表符");
                violations++;
                continue;
            }
        }
        if (mws::detail::trim(t) != t) {
            CHECK_CTX(false, "trim 不幂等");
            violations++;
            continue;
        }
        if (s.find(t) == std::string::npos) {
            CHECK_CTX(false, "trim 改变了内部内容");
            violations++;
            continue;
        }

        // ---- trim_crlf：去所有常见空白 ----
        const std::string_view tc = mws::detail::trim_crlf(s);
        if (!tc.empty()) {
            const auto f = static_cast<unsigned char>(tc.front());
            const auto b = static_cast<unsigned char>(tc.back());
            if (std::isspace(f) || std::isspace(b)) {
                CHECK_CTX(false, "trim_crlf 后两端还有空白");
                violations++;
                continue;
            }
        }
        if (mws::detail::trim_crlf(tc) != tc) {
            CHECK_CTX(false, "trim_crlf 不幂等");
            violations++;
            continue;
        }
    }
    CHECK_CTX(violations == 0, "trim 不变量成立（10000 例）");
}

// ===========================================================================
// 属性 12：cookie 编码 —— 只含合法字符，且不含分隔符
// ===========================================================================
static void prop_cookie_encode() {
    std::printf("== 属性：cookie 编码 ==\n");
    auto& rng = *g_rng_ptr();

    int violations = 0;
    for (int iter = 0; iter < 10000; ++iter) {
        const std::string s = rand_text(rng, 40);
        g_ctx = "s=\"" + s + "\"";

        std::string enc;
        mws::detail::cookie_encode_into(enc, s);

        // 不变量：编码结果里不含 cookie 分隔符（; , 空格 等）
        for (char c : enc) {
            if (c == ';' || c == ',' || c == ' ' || c == '\t') {
                CHECK_CTX(false, "cookie 编码结果含分隔符");
                violations++;
                break;
            }
        }
        // 不变量：编码结果非空（空输入 -> 空输出）
        if (s.empty() != enc.empty()) {
            CHECK_CTX(false, "cookie 编码的空/非空不一致");
            violations++;
        }
    }
    CHECK_CTX(violations == 0, "cookie 编码不变量成立（10000 例）");
}

// ===========================================================================
// 属性 13：query 串解析往返
//
// 不变量：make_query(params) -> parse_query() 得到的键值对完全一致
// ===========================================================================
static void prop_query_roundtrip() {
    std::printf("== 属性：query 串往返 ==\n");
    auto& rng = *g_rng_ptr();

    int violations = 0;
    for (int iter = 0; iter < 10000; ++iter) {
        std::uniform_int_distribution<int> n(0, 8);
        std::uniform_int_distribution<int> len(0, 15);

        std::vector<std::pair<std::string, std::string>> params;
        const int cnt = n(rng);
        for (int i = 0; i < cnt; ++i) {
            std::string k, v;
            const int kl = len(rng), vl = len(rng);
            for (int j = 0; j < kl; ++j) k += static_cast<char>('a' + (rng() % 26));
            for (int j = 0; j < vl; ++j) v += static_cast<char>('a' + (rng() % 26));
            params.emplace_back(std::move(k), std::move(v));
        }
        g_ctx = "n=" + std::to_string(cnt);

        const std::string q = mws::url::make_query(params);
        const auto parsed = mws::url::parse_query(q);

        if (parsed.size() != params.size()) {
            CHECK_CTX(false, "query 往返数量不符");
            violations++;
            continue;
        }
        for (size_t i = 0; i < params.size(); ++i) {
            if (parsed[i].first != params[i].first ||
                parsed[i].second != params[i].second) {
                CHECK_CTX(false, "query 往返内容不符");
                violations++;
                break;
            }
        }
    }
    CHECK_CTX(violations == 0, "query 往返一致（10000 例）");
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main() {
    std::printf("========== 属性 / 模糊测试 ==========\n");

    uint32_t seed = 0xC0FFEEu;
    if (const char* env = std::getenv("MWS_FUZZ_SEED")) {
        seed = static_cast<uint32_t>(std::strtoul(env, nullptr, 0));
    }
    std::printf("随机种子：%u\n", seed);
    g_rng_storage.seed(seed);

    prop_url_roundtrip();
    prop_url_stable();
    prop_base64_length();
    prop_civil_roundtrip();
    prop_iso_roundtrip();
    prop_json_idempotent();
    prop_json_number_roundtrip();
    prop_json_fuzz_no_crash();
    prop_fuzz_parsers();
    prop_route_segments();
    prop_str_trim();
    prop_cookie_encode();
    prop_query_roundtrip();

    std::printf("==================================\n");
    std::printf("通过 %d, 失败 %d\n", g_pass, g_fail);
    std::printf("==================================\n");
    return g_fail == 0 ? 0 : 1;
}
