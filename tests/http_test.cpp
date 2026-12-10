// ===========================================================================
// HTTP 协议工具测试
//
// 覆盖 mws_http.hpp / mws_str.hpp 里的纯函数（不需要起服务器）：
//   1. Content-Type 参数解析（含 quoted-string）
//   2. Range 解析
//   3. ETag 归一化 / 条件请求匹配
//   4. 数值解析（严格语义）
//   5. 布尔解析
//
// 这些是全 SDK 共用的实现 —— 一份实现，所有入口行为一致。
// ===========================================================================
#include <cstdio>
#include <string>

#include "mws.hpp"
#include "mws_http.hpp"
#include "mws_str.hpp"

using namespace mws;
using namespace mws::detail;

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (cond) {                                                         \
            ++g_pass;                                                       \
        } else {                                                            \
            ++g_fail;                                                       \
            std::printf("  [FAIL] %s  (%s:%d)\n", std::string(msg).c_str(), __FILE__, __LINE__); \
            std::fflush(stdout);                                            \
        }                                                                   \
    } while (0)

#define SECTION(name)                       \
    do {                                     \
        std::printf("== %s ==\n", name);    \
        std::fflush(stdout);                 \
    } while (0)

// ===========================================================================
// 1. Content-Type 参数解析
// ===========================================================================
static void test_content_type() {
    SECTION("Content-Type 参数解析");

    // media type
    CHECK(content_type_media("text/plain; charset=utf-8") == "text/plain",
          "media type 去掉参数");
    CHECK(content_type_media("text/plain") == "text/plain",
          "media type 无参数");
    CHECK(content_type_media("application/json") == "application/json",
          "media type json");

    // 普通参数
    CHECK(content_type_param("text/plain; charset=utf-8", "charset") ==
              "utf-8",
          "charset 参数");
    CHECK(content_type_param("text/plain;charset=utf-8", "charset") ==
              "utf-8",
          "charset 参数（无空格）");
    CHECK(content_type_param("text/plain; charset=utf-8", "CHARSET") ==
              "utf-8",
          "参数名大小写不敏感");

    // 多参数
    CHECK(content_type_param(
              "application/json; charset=utf-8; foo=bar", "foo") == "bar",
          "多参数里取第二个");
    CHECK(content_type_param(
              "application/json; charset=utf-8; foo=bar", "charset") ==
              "utf-8",
          "多参数里取第一个");

    // 带空白的参数
    CHECK(content_type_param("text/plain;   charset = utf-8  ", "charset") ==
              "utf-8",
          "参数周围有空白");

    // quoted-string
    CHECK(content_type_param("text/plain; charset=\"utf-8\"", "charset") ==
              "utf-8",
          "quoted-string 去掉引号");
    CHECK(content_type_param("multipart/form-data; boundary=\"abc\"",
                             "boundary") == "abc",
          "quoted boundary");
    // quoted-string 里的 ';' 不是分隔符 —— 这就是不能简单按 ';' 切的原因
    CHECK(content_type_param("multipart/form-data; boundary=\"a;b\"",
                             "boundary") == "a;b",
          "quoted-string 里的分号不分割");
    CHECK(content_type_param("multipart/form-data; boundary=\"a;b\"", "other")
              .empty(),
          "quoted-string 里的分号不会误匹配别的参数");

    // 找不到
    CHECK(content_type_param("text/plain", "charset").empty(),
          "没有 charset 参数");
    CHECK(content_type_param("", "charset").empty(), "空 Content-Type");
    CHECK(content_type_param("text/plain; charset", "charset").empty(),
          "畸形参数（没有 =）");

    // charset 快捷方式
    CHECK(content_type_charset("text/plain; charset=UTF-8") == "UTF-8",
          "charset 快捷方式");
    CHECK(content_type_charset("text/plain").empty(),
          "没有 charset 时返回空");

    // boundary 快捷方式
    CHECK(content_type_boundary(
              "multipart/form-data; boundary=----WebKitFormBoundaryXYZ") ==
              "----WebKitFormBoundaryXYZ",
          "boundary 快捷方式（不加引号）");
    CHECK(content_type_boundary(
              "multipart/form-data; boundary=\"----XYZ\"") == "----XYZ",
          "boundary 快捷方式（加引号）");
    CHECK(content_type_boundary("application/json").empty(),
          "非 multipart 没有 boundary");

    // boundary 后面跟别的参数
    CHECK(content_type_boundary(
              "multipart/form-data; charset=utf-8; boundary=XYZ") == "XYZ",
          "boundary 不在第一个参数位");
}

// ===========================================================================
// 2. Range 解析
// ===========================================================================
static void test_range() {
    SECTION("Range 解析");

    auto r = parse_range("bytes=0-499", 1000);
    CHECK(r.valid && r.offset == 0 && r.length == 500, "bytes=0-499");

    r = parse_range("bytes=500-999", 1000);
    CHECK(r.valid && r.offset == 500 && r.length == 500, "bytes=500-999");

    r = parse_range("bytes=-500", 1000);
    CHECK(r.valid && r.offset == 500 && r.length == 500, "bytes=-500（后缀）");

    r = parse_range("bytes=500-", 1000);
    CHECK(r.valid && r.offset == 500 && r.length == 500, "bytes=500-（开区间）");

    r = parse_range("bytes=0-", 1000);
    CHECK(r.valid && r.offset == 0 && r.length == 1000, "bytes=0-（全部）");

    // 越界
    r = parse_range("bytes=2000-3000", 1000);
    CHECK(!r.valid, "起点越界 -> invalid");

    r = parse_range("bytes=500-9999", 1000);
    CHECK(r.valid && r.length == 500, "终点越界 -> 截断到文件末尾");

    // 格式错误
    CHECK(!parse_range("items=0-10", 1000).valid, "不是 bytes= -> invalid");
    CHECK(!parse_range("", 1000).valid, "空 Range -> invalid");
    CHECK(!parse_range("bytes=abc-def", 1000).valid, "非数字 -> invalid");
    CHECK(!parse_range("bytes=10-5", 1000).valid, "起点 > 终点 -> invalid");

    // Content-Range 生成
    ByteRange br{};
    br.offset = 100;
    br.length = 200;
    br.valid = true;
    CHECK(make_content_range(br, 1000) == "bytes 100-299/1000",
          "make_content_range");
}

// ===========================================================================
// 3. ETag / 条件请求
// ===========================================================================
static void test_etag() {
    SECTION("ETag / 条件请求");

    CHECK(normalize_etag("\"abc\"") == "abc", "去掉双引号");
    CHECK(normalize_etag("W/\"abc\"") == "abc", "去掉 W/ 前缀");
    CHECK(normalize_etag("  \"abc\"  ") == "abc", "去掉两端空白");
    CHECK(normalize_etag("w/\"abc\"") == "abc", "小写 w/ 前缀");

    CHECK(if_none_match("\"abc\"", "abc"), "If-None-Match 精确匹配");
    CHECK(if_none_match("\"abc\"", "\"abc\""), "If-None-Match 带引号匹配");
    CHECK(if_none_match("\"x\", \"abc\"", "abc"), "If-None-Match 列表匹配");
    CHECK(if_none_match("*", "abc"), "If-None-Match: *");
    CHECK(!if_none_match("\"x\"", "abc"), "If-None-Match 不匹配");
    CHECK(!if_none_match("", "abc"), "空 If-None-Match 不匹配");

    CHECK(if_range_ok("", "abc"), "空 If-Range -> 允许 Range");
    CHECK(if_range_ok("\"abc\"", "abc"), "强 ETag 匹配");
    CHECK(!if_range_ok("W/\"abc\"", "abc"), "弱 ETag 不能用于 If-Range");
    CHECK(!if_range_ok("\"x\"", "abc"), "ETag 不匹配");
}

// ===========================================================================
// 4. 数值解析（严格语义）
// ===========================================================================
static void test_numbers() {
    SECTION("数值解析");

    // 整数
    CHECK(num::parse_int<int>("42").value_or(0) == 42, "parse_int 正常");
    CHECK(!num::parse_int<int>("42abc"), "parse_int 拒绝尾部垃圾");
    CHECK(!num::parse_int<int>(""), "parse_int 拒绝空串");
    CHECK(!num::parse_int<int>("abc"), "parse_int 拒绝非数字");
    CHECK(!num::parse_int<int>(" 42"), "parse_int 拒绝前导空白");
    CHECK(!num::parse_int<int>("4.2"), "parse_int 拒绝小数");
    CHECK(num::parse_int<int>("-5").value_or(0) == -5, "parse_int 负数");
    CHECK(!num::parse_int<unsigned>("-5"), "parse_int<unsigned> 拒绝负数");
    CHECK(num::parse_int<long long>("9999999999").value_or(0) == 9999999999LL,
          "parse_int<long long> 大数");

    // 浮点
    CHECK(num::parse_double("3.14").value_or(0) == 3.14, "parse_double 正常");
    CHECK(num::parse_double("42").value_or(0) == 42.0, "parse_double 整数");
    CHECK(!num::parse_double("3.14abc"), "parse_double 拒绝尾部垃圾");
    CHECK(!num::parse_double(""), "parse_double 拒绝空串");
    CHECK(!num::parse_double("abc"), "parse_double 拒绝非数字");
    CHECK(!num::parse_double("inf"), "parse_double 拒绝 inf");
    CHECK(!num::parse_double("nan"), "parse_double 拒绝 nan");
}

// ===========================================================================
// 5. 布尔解析
// ===========================================================================
static void test_bool() {
    SECTION("布尔解析");

    CHECK(parse_bool("true").value_or(false), "true");
    CHECK(parse_bool("TRUE").value_or(false), "TRUE（大小写不敏感）");
    CHECK(parse_bool("1").value_or(false), "1");
    CHECK(parse_bool("yes").value_or(false), "yes");
    CHECK(parse_bool("on").value_or(false), "on");
    CHECK(!parse_bool("false").value_or(true), "false");
    CHECK(!parse_bool("0").value_or(true), "0");
    CHECK(!parse_bool("no").value_or(true), "no");
    CHECK(!parse_bool("off").value_or(true), "off");
    CHECK(!parse_bool(""), "空串不是布尔值");
    CHECK(!parse_bool("maybe"), "maybe 不是布尔值");
    CHECK(!parse_bool("truthy"), "truthy 不是布尔值");
}

// ===========================================================================
// 6. 字符串工具
// ===========================================================================
static void test_strings() {
    SECTION("字符串工具");

    CHECK(iequals("Content-Type", "content-type"), "iequals 大小写不敏感");
    CHECK(iequals("ABC", "abc"), "iequals 全大写");
    CHECK(!iequals("abc", "abcd"), "iequals 长度不同");
    CHECK(!iequals("abc", "abd"), "iequals 内容不同");

    CHECK(trim("  hello  ") == "hello", "trim 两端空白");
    CHECK(trim("hello") == "hello", "trim 无空白");
    CHECK(trim("") == "", "trim 空串");
    CHECK(trim_crlf("  hi\r\n") == "hi", "trim_crlf");

    CHECK(to_lower("ABC") == "abc", "to_lower");

    // ---- has_token（逗号分隔的 token 列表）----
    //
    // HTTP 里 Connection / Accept-Encoding / Transfer-Encoding
    // 都是逗号分隔的 token 列表，而且 token 大小写不敏感。
    CHECK(has_token("keep-alive, close", "close"), "has_token 列表里有 close");
    CHECK(has_token("close", "close"), "has_token 单个 close");
    CHECK(has_token("Close", "close"), "has_token 大小写不敏感 (Close)");
    CHECK(has_token("CLOSE", "close"), "has_token 大小写不敏感 (CLOSE)");
    CHECK(has_token("keep-alive, Close", "close"), "has_token 列表里混合大小写");
    CHECK(!has_token("keep-alive", "close"), "has_token 没有 close");
    CHECK(!has_token("", "close"), "has_token 空串");
    CHECK(!has_token("xclose", "close"), "has_token 不误匹配子串 xclose");
    CHECK(!has_token("notclosed", "close"), "has_token 不误匹配子串 notclosed");
    CHECK(!has_token("close", ""), "has_token 空 token 返回 false");
    CHECK(has_token("gzip, deflate, br", "br"), "has_token Accept-Encoding");
    CHECK(has_token("chunked", "chunked"), "has_token Transfer-Encoding");
    CHECK(has_token("  gzip  ,  br  ", "gzip"), "has_token 忽略空白");
}

// ---- HeaderBlock（HTTP 头部块迭代器）----
//
// 这是 HTTP 客户端和 WS 客户端**共用**的头部解析实现 ——
// 改一处就两边都生效，所以这里要把边界情况钉死。
static void test_header_block() {
    SECTION("HeaderBlock 头部块迭代器");

    // 正常情况：状态行被跳过，头部按顺序返回
    {
        std::string raw =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/html\r\n"
            "Content-Length: 42\r\n";
        size_t n = 0;
        std::string first_name, first_val;
        for (const auto& h : HeaderBlock(raw)) {
            if (n == 0) {
                first_name = std::string(h.name);
                first_val = std::string(h.value);
            }
            ++n;
        }
        CHECK(n == 2, "HeaderBlock 解析出 2 个头");
        CHECK(first_name == "Content-Type", "HeaderBlock 第一个头名正确");
        CHECK(first_val == "text/html", "HeaderBlock 第一个头值正确");
    }

    // 头名保持原样（不转小写）—— 用 iequals 比较
    {
        std::string raw = "HTTP/1.1 200 OK\r\nX-Custom-Header: v\r\n";
        bool found = false;
        for (const auto& h : HeaderBlock(raw)) {
            if (iequals(h.name, "x-custom-header")) {
                found = true;
                CHECK(h.value == "v", "HeaderBlock 大小写不敏感匹配成功");
            }
        }
        CHECK(found, "HeaderBlock iequals 能找到头");
    }

    // 值的首尾空白（OWS）要去掉
    {
        std::string raw = "HTTP/1.1 200 OK\r\nX-A:   spaced   \r\n";
        for (const auto& h : HeaderBlock(raw)) {
            CHECK(h.value == "spaced", "HeaderBlock 去掉头值两端空白");
        }
    }

    // 头名两端的空白也要去掉
    {
        std::string raw = "HTTP/1.1 200 OK\r\n  X-B  : v\r\n";
        for (const auto& h : HeaderBlock(raw)) {
            CHECK(h.name == "X-B", "HeaderBlock 去掉头名两端空白");
        }
    }

    // 没有冒号的畸形行要跳过（不能崩、不能产生空头）
    {
        std::string raw = "HTTP/1.1 200 OK\r\n"
                          "malformed-line-no-colon\r\n"
                          "X-Good: ok\r\n";
        size_t n = 0;
        for (const auto& h : HeaderBlock(raw)) {
            CHECK(!h.name.empty(), "HeaderBlock 不产出空头名");
            ++n;
        }
        CHECK(n == 1, "HeaderBlock 跳过畸形行");
    }

    // 头名为空（": value"）也是畸形行 —— 要跳过
    {
        std::string raw = "HTTP/1.1 200 OK\r\n"
                          ": novalue\r\n"
                          "X-Good: ok\r\n";
        size_t n = 0;
        for (const auto& h : HeaderBlock(raw)) {
            CHECK(!h.name.empty(), "HeaderBlock 不产出空头名(无名头)");
            ++n;
        }
        CHECK(n == 1, "HeaderBlock 跳过无名头");
    }

    // 裸 LF（没有 CR）也要能解析
    {
        std::string raw = "HTTP/1.1 200 OK\nX-Lf: v\n";
        size_t n = 0;
        for (const auto& h : HeaderBlock(raw)) {
            CHECK(h.value == "v", "HeaderBlock 支持裸 LF");
            ++n;
        }
        CHECK(n == 1, "HeaderBlock 裸 LF 解析出 1 个头");
    }

    // 空输入 / 只有状态行 —— 不能崩
    {
        size_t n = 0;
        for (const auto& h : HeaderBlock(std::string_view{})) { (void)h; ++n; }
        CHECK(n == 0, "HeaderBlock 空输入不产出字段");

        n = 0;
        for (const auto& h : HeaderBlock(std::string_view{"HTTP/1.1 200 OK\r\n"})) {
            (void)h; ++n;
        }
        CHECK(n == 0, "HeaderBlock 只有状态行不产出字段");
    }

    // 最后一个头没有结尾 CRLF —— 也要能取到
    {
        std::string raw = "HTTP/1.1 200 OK\r\nX-Tail: last";
        size_t n = 0;
        for (const auto& h : HeaderBlock(raw)) {
            CHECK(h.value == "last", "HeaderBlock 最后一个无 CRLF 的头");
            ++n;
        }
        CHECK(n == 1, "HeaderBlock 末尾无 CRLF 也能解析");
    }

    // 值里带冒号 —— 只按第一个冒号切
    {
        std::string raw = "HTTP/1.1 200 OK\r\nX-Url: http://a.b/c\r\n";
        for (const auto& h : HeaderBlock(raw)) {
            CHECK(h.value == "http://a.b/c", "HeaderBlock 值里的冒号保留");
        }
    }
}

static void test_case_helpers() {
    SECTION("大小写不敏感前缀 / Expect");
    CHECK(istarts_with("HTTP://example.com/", "http://"), "scheme 大小写不敏感 http");
    CHECK(istarts_with("HtTpS://example.com/", "https://"), "scheme 大小写不敏感 https");
    CHECK(!istarts_with("http:/x", "http://"), "scheme 前缀不完整不匹配");
    CHECK(!istarts_with("xhttp://a", "http://"), "scheme 非前缀不匹配");
    CHECK(content_type_is("Application/JSON; charset=utf-8", "application/json"),
          "content_type_is 大小写不敏感且去参数");
    CHECK(content_type_is_json("Application/Vnd.Api+JSON; charset=utf-8"),
          "content_type_is_json +json 大小写不敏感");
    CHECK(expect_continue_value("100-Continue"), "Expect 100-continue 大小写不敏感");
    CHECK(expect_continue_value("100-continue; foo"), "Expect 带参数仍识别");
    CHECK(!expect_continue_value("100-cont"), "Expect 短值不匹配");
    CHECK(!expect_continue_value("x100-continue"), "Expect 非前缀不匹配");
}

int main() {
    std::printf("========== HTTP 协议工具测试 ==========\n");

    test_content_type();
    test_range();
    test_etag();
    test_numbers();
    test_bool();
    test_strings();
    test_header_block();
    test_case_helpers();

    std::printf("\n==================================\n");
    std::printf("通过 %d, 失败 %d\n", g_pass, g_fail);
    std::printf("==================================\n");

    return g_fail == 0 ? 0 : 1;
}
