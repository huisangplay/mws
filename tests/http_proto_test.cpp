// ===========================================================================
// HTTP 协议辅助函数测试（纯函数，不起服务器）
//
// 覆盖本轮修复的问题：
//   1. Cookie 路径匹配（RFC 6265 §5.1.4）
//      - 漏了「cookie-path 以 '/' 结尾也匹配」这条 -> "/foo/" 匹配不上 "/foo/bar"
//   2. Cookie 域名匹配（RFC 6265 §5.1.3）
//   3. 绝对 URL 解析（query 保留、fragment 去掉、端口、IPv6、user:pass）
//   4. 重定向 Location 解析（绝对 / 协议相对 / 绝对路径 / 相对路径）
//   5. Content-Type 参数解析（quoted-string 去转义）
//   6. Range 解析（空文件的后缀范围、零长度范围）
//   7. parse_double 前导空白（与 parse_int 行为一致）
//
// ===========================================================================
#include <cstdio>
#include <string>

#include "mws.hpp"
#include "mws_client.hpp"

using namespace mws;

static int g_pass = 0, g_fail = 0;

static void check(bool cond, const char* name, const std::string& extra = "") {
    if (cond) {
        ++g_pass;
        std::printf("  [PASS] %s\n", name);
    } else {
        ++g_fail;
        std::printf("  [FAIL] %s  %s\n", name, extra.c_str());
    }
    std::fflush(stdout);
}

#define SECTION(name)                    \
    do {                                  \
        std::printf("== %s ==\n", name); \
        std::fflush(stdout);              \
    } while (0)

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    // =====================================================================
    SECTION("1. Cookie 路径匹配（RFC 6265 §5.1.4）");
    {
        // 基本规则
        check(http::cookie_path_match("/foo", "/foo"), "/foo 匹配 /foo");
        check(http::cookie_path_match("/foo/bar", "/foo"), "/foo 匹配 /foo/bar");
        check(http::cookie_path_match("/foo/", "/foo"), "/foo 匹配 /foo/");
        check(!http::cookie_path_match("/foobar", "/foo"),
              "/foo **不**匹配 /foobar（关键的安全规则）");
        check(!http::cookie_path_match("/bar", "/foo"), "/foo 不匹配 /bar");

        // 回归：cookie-path 以 '/' 结尾时也应该匹配
        //   RFC 6265 §5.1.4 有两个条件，满足其一即可：
        //     1) cookie-path 以 '/' 结尾
        //     2) 第一个不在 cookie-path 里的字符是 '/'
        //   之前只实现了 2)，漏了 1)：
        //     cookie-path="/foo/" 匹配不上 "/foo/bar"
        check(http::cookie_path_match("/foo/bar", "/foo/"),
              "回归: /foo/ 匹配 /foo/bar（cookie-path 以 '/' 结尾）");
        check(http::cookie_path_match("/foo/baz", "/foo/"),
              "回归: /foo/ 匹配 /foo/baz");
        check(http::cookie_path_match("/foo/", "/foo/"), "/foo/ 匹配 /foo/");
        check(!http::cookie_path_match("/foo", "/foo/"),
              "/foo/ 不匹配 /foo（少一个斜杠）");

        // 根路径匹配一切
        check(http::cookie_path_match("/anything/at/all", "/"),
              "cookie-path=/ 匹配一切");
        check(http::cookie_path_match("/x", ""), "空 cookie-path 匹配一切");
    }

    // =====================================================================
    SECTION("2. Cookie 域名匹配（RFC 6265 §5.1.3）");
    {
        check(http::cookie_domain_match("example.com", "example.com"),
              "host == domain 匹配");
        check(http::cookie_domain_match("www.example.com", "example.com"),
              "子域匹配");
        check(http::cookie_domain_match("www.example.com", ".example.com"),
              "子域匹配（domain 带前导点）");
        check(!http::cookie_domain_match("notexample.com", "example.com"),
              "notexample.com 不匹配 example.com（关键）");
        check(!http::cookie_domain_match("example.com.evil.com", "example.com"),
              "example.com.evil.com 不匹配 example.com");
        check(http::cookie_domain_match("anything.com", ""),
              "空 domain 匹配一切（host-only 之外的简化行为）");
    }

    // =====================================================================
    SECTION("3. 绝对 URL 解析");
    {
        std::string host, path, scheme;
        int port = 0;

        check(http::split_absolute_url("http://example.com/a/b?x=1", host, path,
                                       port, scheme),
              "解析成功");
        check(scheme == "http", "scheme 正确", scheme);
        check(host == "example.com", "host 正确", host);
        check(path == "/a/b?x=1", "path 保留 query", path);
        check(port == 0, "没写端口 -> port=0", std::to_string(port));

        // 端口
        check(http::split_absolute_url("http://example.com:8080/x", host, path,
                                       port, scheme),
              "带端口解析成功");
        check(port == 8080, "端口正确", std::to_string(port));
        check(host == "example.com", "带端口时 host 正确", host);

        // user:pass@
        check(http::split_absolute_url("http://u:p@example.com/x", host, path,
                                       port, scheme),
              "带凭据解析成功");
        check(host == "example.com", "凭据被剥离", host);

        // fragment 去掉，query 保留
        check(http::split_absolute_url("http://example.com/p?a=1#frag", host,
                                       path, port, scheme),
              "带 fragment 解析成功");
        check(path == "/p?a=1", "fragment 去掉、query 保留", path);

        // 只有 query 没 path
        check(http::split_absolute_url("http://example.com?only=1", host, path,
                                       port, scheme),
              "只有 query 解析成功");
        check(path == "/?only=1", "空 path -> /?only=1", path);

        // IPv6
        check(http::split_absolute_url("http://[::1]:8080/x", host, path, port,
                                       scheme),
              "IPv6 解析成功");
        check(host == "[::1]", "IPv6 host 保留方括号（Host 头需要）", host);
        check(port == 8080, "IPv6 端口正确", std::to_string(port));
        check(http::strip_ipv6_brackets(host) == "::1",
              "去掉方括号后可以连 socket");

        check(http::split_absolute_url("http://[::1]/x", host, path, port, scheme),
              "IPv6 无端口解析成功");
        check(host == "[::1]", "IPv6 无端口 host 正确", host);
        check(port == 0, "IPv6 无端口 -> port=0", std::to_string(port));

        // IPv6 不能被误判成「host:port」
        //   之前 "[::1]:8080" 会因为 authority 里有 ']' 而跳过拆端口，
        //   结果 host = "[::1]:8080"、port = 0 —— 根本连不上
        check(http::split_absolute_url("http://[2001:db8::1]:9000/x", host, path,
                                       port, scheme),
              "IPv6 完整地址解析成功");
        check(host == "[2001:db8::1]", "IPv6 完整地址 host 正确", host);
        check(port == 9000, "IPv6 完整地址端口正确", std::to_string(port));

        // 相对路径 -> false
        check(!http::split_absolute_url("/just/a/path", host, path, port, scheme),
              "相对路径不是绝对 URL");
        check(!http::split_absolute_url("path", host, path, port, scheme),
              "相对路径不是绝对 URL（无斜杠）");
    }

    // =====================================================================
    SECTION("4. 重定向 Location 解析");
    {
        // 绝对 URL -> 只取 path
        check(http::resolve_location("/old", "http://other.com/new?x=1") == "/new?x=1",
              "绝对 URL 取 path");
        check(http::resolve_location("/old", "http://other.com") == "/",
              "绝对 URL 无 path -> /");

        // 回归：协议相对 URL "//host/path"
        //   之前被当成**路径**处理，发到当前主机（语义完全错）
        check(http::resolve_location("/old", "//other.com/new") == "/new",
              "回归: 协议相对 URL 取 path（不当作路径）");
        check(http::resolve_location("/old", "//other.com") == "/",
              "回归: 协议相对 URL 无 path -> /");

        // 绝对路径
        check(http::resolve_location("/old", "/new") == "/new", "绝对路径原样返回");

        // 相对路径（相对于当前目录）
        check(http::resolve_location("/a/b/old", "new") == "/a/b/new",
              "相对路径基于当前目录");
        check(http::resolve_location("/old", "new") == "/new",
              "相对路径（根目录下）");
    }

    // =====================================================================
    SECTION("5. Content-Type 参数解析（quoted-string 去转义）");
    {
        using namespace mws::detail;

        check(content_type_param("text/plain; charset=utf-8", "charset") == "utf-8",
              "普通参数");
        check(content_type_param("text/plain; CHARSET=UTF-8", "charset") == "UTF-8",
              "参数名大小写不敏感");

        // quoted-string
        check(content_type_param("multipart/form-data; boundary=XYZ", "boundary") == "XYZ",
              "未加引号的 boundary");
        check(content_type_param("multipart/form-data; boundary=\"XYZ\"", "boundary") == "XYZ",
              "加引号的 boundary");
        check(content_type_param("multipart/form-data; boundary=\"a;b\"", "boundary") == "a;b",
              "quoted-string 里的 ';' 不算分隔符");

        // 回归：quoted-string 里的转义引号
        //   RFC 9110 §8.3.1: quoted-pair = "\" ( HTAB / SP / VCHAR / obs-text )
        //   之前只跳过反斜杠，返回值里还留着 "\" -> 拿到 a\"b 而不是 a"b
        check(content_type_param("text/plain; boundary=\"a\\\"b\"", "boundary") == "a\"b",
              "回归: quoted-string 去转义");
    }

    // =====================================================================
    SECTION("6. Range 解析");
    {
        using namespace mws::detail;

        auto r1 = parse_range("bytes=0-499", 1000);
        check(r1.valid && r1.offset == 0 && r1.length == 500,
              "bytes=0-499");

        auto r2 = parse_range("bytes=500-999", 1000);
        check(r2.valid && r2.offset == 500 && r2.length == 500,
              "bytes=500-999");

        auto r3 = parse_range("bytes=-500", 1000);
        check(r3.valid && r3.offset == 500 && r3.length == 500,
              "bytes=-500（后缀范围）");

        auto r4 = parse_range("bytes=500-", 1000);
        check(r4.valid && r4.offset == 500 && r4.length == 500,
              "bytes=500-（开区间）");

        check(!parse_range("bytes=2000-", 1000).valid,
              "起始越界 -> 不可满足");

        // 回归：空文件的后缀范围
        //   之前 n 会被夹到 total_size(0)，于是得到「长度 0 的合法范围」
        check(!parse_range("bytes=-500", 0).valid,
              "回归: 空文件的后缀范围不可满足");
        check(!parse_range("bytes=0-", 0).valid,
              "回归: 空文件的任何范围都不可满足");

        // make_content_range 不该产生非法头
        ByteRange zero{0, 0, true};
        check(make_content_range(zero, 0) == "bytes */0",
              "回归: 零长度范围 -> bytes */0（不是 bytes 0--1/0）");
    }

    // =====================================================================
    SECTION("7. parse_double 与 parse_int 行为一致");
    {
        using namespace mws::detail;

        // 回归：strtod 会跳过前导空白，而 from_chars 不会
        //   之前 parse_double(" 12") 返回 12.0，parse_int(" 12") 返回 nullopt
        check(!num::parse_double(" 12").has_value(),
              "回归: parse_double 拒绝前导空白");
        check(!num::parse_int<int>(" 12").has_value(),
              "parse_int 拒绝前导空白");
        check(num::parse_double("12").has_value(), "parse_double 接受普通数字");
        check(!num::parse_double("12abc").has_value(),
              "parse_double 必须消费完整个串");
        check(!num::parse_double("nan").has_value(), "parse_double 拒绝 NaN");
        check(!num::parse_double("inf").has_value(), "parse_double 拒绝 Inf");
    }

    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
