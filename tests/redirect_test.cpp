// ===========================================================================
// 客户端重定向 URL 解析测试
//
// 覆盖 Client 内部的重定向 URL 处理：
//   1. 绝对 URL 的 query 必须保留（曾经的 bug：split_url 把 query 丢了）
//   2. fragment 必须去掉（不会发给服务器）
//   3. 相对路径（/path、path、?query、#frag）
//
// 用真实 HTTP 重定向验证（起了服务器）。
//
// ===========================================================================
#include <cstdio>
#include <string>
#include <thread>

#include "mws.hpp"
#include "mws_client.hpp"

using namespace mws;

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (cond) {                                                         \
            ++g_pass;                                                       \
        } else {                                                            \
            ++g_fail;                                                       \
            std::printf("  [FAIL] %s  (%s:%d)\n", msg, __FILE__, __LINE__); \
            std::fflush(stdout);                                            \
        }                                                                   \
    } while (0)

#define CHECKS(cond, msg, got)                                             \
    do {                                                                    \
        if (cond) {                                                         \
            ++g_pass;                                                       \
        } else {                                                            \
            ++g_fail;                                                       \
            std::printf("  [FAIL] %s (得到: %s)  (%s:%d)\n",                \
                        msg,                            \
                        std::string(got).c_str(),                            \
                        __FILE__, __LINE__);                                 \
            std::fflush(stdout);                                            \
        }                                                                   \
    } while (0)

#define SECTION(name)                    \
    do {                                  \
        std::printf("== %s ==\n", name); \
        std::fflush(stdout);              \
    } while (0)

// 服务器端口 —— 路由注册时要用，所以做成全局
// ⚠️ 端口必须全局唯一：ratelimit_ip_test 用的是 18291。
//    撞端口会导致其中一个测试连不上自己的服务器（随机失败）。
static uint16_t g_port = 18292;

static void setup_routes(Server& srv) {
    // 回显完整路径（含 query）
    srv.get("/echo-path", [](const Req& req, Res& res) {
        res.text(std::string("path=") + std::string(req.path()) +
                 " query=" + std::string(req.raw_query()));
    });

    // 根路径（"http://host?only=1" 按 RFC 3986 等价于 "/?only=1"）
    srv.get("/", [](const Req& req, Res& res) {
        res.text(std::string("path=") + std::string(req.path()) +
                 " query=" + std::string(req.raw_query()));
    });

    // 绝对 URL 重定向，**带 query**
    srv.get("/abs-with-query", [](const Req&, Res& res) {
        res.status(302);
        res.header("location", "http://127.0.0.1:" + std::to_string(g_port) +
                               "/echo-path?a=1&b=2");
        res.text("redirecting");
    });

    // 绝对 URL 重定向，query + fragment（fragment 不该发出去）
    srv.get("/abs-with-frag", [](const Req&, Res& res) {
        res.status(302);
        res.header("location", "http://127.0.0.1:" + std::to_string(g_port) +
                               "/echo-path?x=9#frag");
        res.text("redirecting");
    });

    // 绝对 URL 重定向，无 path 只有 query
    srv.get("/abs-query-only", [](const Req&, Res& res) {
        res.status(302);
        res.header("location", "http://127.0.0.1:" + std::to_string(g_port) +
                               "?only=1");
        res.text("redirecting");
    });

    // 相对路径重定向，带 query
    srv.get("/rel-with-query", [](const Req&, Res& res) {
        res.status(302);
        res.header("location", "/echo-path?r=1");
        res.text("redirecting");
    });

    // 相对路径重定向（无 query）
    srv.get("/rel-plain", [](const Req&, Res& res) {
        res.status(302);
        res.header("location", "/echo-path");
        res.text("redirecting");
    });

    // 相对路径重定向（不带前导斜杠）
    srv.get("/rel-bare", [](const Req&, Res& res) {
        res.status(302);
        res.header("location", "echo-path?b=2");
        res.text("redirecting");
    });
}

int main(int argc, char** argv) {
    // 端口用 uint16_t 表示（0..65535）——
    // argv 给的是字符串，越界值要夹住，不能直接转。
    if (argc > 1) {
        const int p = atoi(argv[1]);
        if (p > 0 && p <= 65535) g_port = static_cast<uint16_t>(p);
    }

    Server srv;
    setup_routes(srv);

    std::thread server([&] { srv.run("127.0.0.1", g_port); });

    std::string base = "http://127.0.0.1:" + std::to_string(g_port);
    Client cli(base);
    for (int i = 0; i < 200; ++i) {
        auto r = cli.get("/echo-path");
        if (r) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // =====================================================================
    SECTION("1. 直接请求（基线）");
    {
        auto r = cli.get("/echo-path?a=1&b=2");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECKS(r->body.find("path=/echo-path") != std::string::npos,
                   "路径正确", r->body);
            CHECKS(r->body.find("query=a=1&b=2") != std::string::npos,
                   "query 正确", r->body);
        }
    }

    // =====================================================================
    SECTION("2. 绝对 URL 重定向（保留 query）");
    {
        auto r = cli.get("/abs-with-query");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECKS(r->body.find("path=/echo-path") != std::string::npos,
                   "重定向后路径正确", r->body);
            CHECKS(r->body.find("query=a=1&b=2") != std::string::npos,
                   "绝对重定向**保留 query**", r->body);
        }
    }

    // =====================================================================
    SECTION("3. 绝对 URL 重定向（query + fragment）");
    {
        auto r = cli.get("/abs-with-frag");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECKS(r->body.find("path=/echo-path") != std::string::npos,
                   "重定向后路径正确", r->body);
            CHECKS(r->body.find("query=x=9") != std::string::npos,
                   "保留 query", r->body);
            CHECKS(r->body.find("frag") == std::string::npos,
                   "fragment 不发给服务器", r->body);
        }
    }

    // =====================================================================
    SECTION("4. 绝对 URL 重定向（只有 query 没 path）");
    {
        auto r = cli.get("/abs-query-only");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECKS(r->body.find("path=/") != std::string::npos,
                   "空 path 等价于根路径 /", r->body);
            CHECKS(r->body.find("query=only=1") != std::string::npos,
                   "只有 query 时也保留", r->body);
        }
    }

    // =====================================================================
    SECTION("5. 相对路径重定向（保留 query）");
    {
        auto r = cli.get("/rel-with-query");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECKS(r->body.find("path=/echo-path") != std::string::npos,
                   "重定向后路径正确", r->body);
            CHECKS(r->body.find("query=r=1") != std::string::npos,
                   "相对重定向**保留 query**", r->body);
        }
    }

    // =====================================================================
    SECTION("6. 相对路径重定向（无 query）");
    {
        auto r = cli.get("/rel-plain");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECKS(r->body.find("path=/echo-path") != std::string::npos,
                   "重定向后路径正确", r->body);
        }
    }

    // =====================================================================
    SECTION("7. 相对路径重定向（无前导斜杠）");
    {
        auto r = cli.get("/rel-bare");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECKS(r->body.find("path=/echo-path") != std::string::npos,
                   "相对路径解析正确", r->body);
            CHECKS(r->body.find("query=b=2") != std::string::npos,
                   "相对路径**保留 query**", r->body);
        }
    }

    std::printf("\n==================================\n");
    std::printf("通过 %d, 失败 %d\n", g_pass, g_fail);
    std::printf("==================================\n");

    srv.stop();
    server.join();
    return g_fail == 0 ? 0 : 1;
}
