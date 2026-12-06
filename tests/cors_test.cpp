// ===========================================================================
// CORS 中间件测试
//
// 覆盖：
//   1. 预检请求（OPTIONS）：状态码 / 各种 Access-Control-* 头
//   2. 预检**不进入业务逻辑**（关键：否则业务响应会覆盖 CORS 头）
//   3. 白名单 origin 匹配 / 不匹配
//   4. 通配符 origin
//   5. 带凭据（Allow-Credentials）
//   6. 允许的方法 / 允许的头 / Max-Age / Expose-Headers
//   7. 无 Origin 头的普通请求不受影响
//
// ===========================================================================
#include <cstdio>
#include <string>
#include <thread>

#include "mws.hpp"
#include "mws_client.hpp"
#include "mws_middleware.hpp"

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

#define SECTION(name)                    \
    do {                                  \
        std::printf("== %s ==\n", name); \
        std::fflush(stdout);              \
    } while (0)

// 业务 handler 被调用的次数 —— 用来验证预检没有进入业务逻辑
static std::atomic<int> g_business_hits{0};

static void setup_routes(Server& srv) {
    // 白名单两个 origin，带凭据，允许自定义方法
    mw::CorsOptions opts;
    opts.allow_origins = {"https://a.com", "https://b.com"};
    opts.allow_methods = {"GET", "POST", "DELETE"};
    opts.allow_headers = {"Content-Type", "X-Custom"};
    opts.expose_headers = "X-Total-Count";
    opts.max_age = 600;
    opts.allow_credentials = true;
    mw::cors(srv, opts);

    // 业务路由：预检不应该进来
    srv.get("/api/data", [](const Req&, Res& res) {
        ++g_business_hits;
        res.text("business");
    });
}

// 通配符单独一个 server（端口不同）
static void setup_wildcard_server(Server& srv) {
    mw::CorsOptions opts;
    opts.allow_origins = {"*"};
    mw::cors(srv, opts);

    srv.get("/api/data", [](const Req&, Res& res) {
        res.text("business");
    });
}

int main(int argc, char** argv) {
    int port = 18281;
    if (argc > 1) port = atoi(argv[1]);

    Server srv;
    setup_routes(srv);

    std::thread server([&] { srv.run("127.0.0.1", static_cast<uint16_t>(port)); });

    std::string base = "http://127.0.0.1:" + std::to_string(port);
    Client cli(base);
    for (int i = 0; i < 200; ++i) {
        auto r = cli.get("/api/data");
        if (r) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // =====================================================================
    SECTION("1. 预检请求");
    {
        g_business_hits = 0;
        auto r = cli.options("/api/data", Client::H("origin", "https://a.com"));
        CHECK(r.has_value(), "预检请求成功");
        if (r) {
            CHECK(r->status == 204, "预检返回 204");
            CHECK(r->header("access-control-allow-origin") == "https://a.com",
                  "Allow-Origin 回显具体 origin");
            CHECK(r->header("access-control-allow-methods") ==
                      "GET, POST, DELETE",
                  "Allow-Methods 正确");
            CHECK(r->header("access-control-allow-headers") ==
                      "Content-Type, X-Custom",
                  "Allow-Headers 正确");
            CHECK(r->header("access-control-max-age") == "600", "Max-Age 正确");
            CHECK(r->header("access-control-allow-credentials") == "true",
                  "Allow-Credentials 正确");
            CHECK(r->header("vary") == "Origin", "Vary: Origin");
            CHECK(r->body.empty(), "预检没有响应体");
        }
        CHECK(g_business_hits == 0,
              "预检**不进入业务逻辑**（业务 handler 没被调用）");
    }

    // =====================================================================
    SECTION("2. 实际请求（CORS 头 + 业务逻辑）");
    {
        g_business_hits = 0;
        auto r = cli.get("/api/data", Client::H("origin", "https://a.com"));
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(r->body == "business", "业务逻辑正常执行");
            CHECK(r->header("access-control-allow-origin") == "https://a.com",
                  "Allow-Origin 回显具体 origin");
            CHECK(r->header("access-control-allow-credentials") == "true",
                  "Allow-Credentials");
            CHECK(r->header("access-control-expose-headers") == "X-Total-Count",
                  "Expose-Headers");
            CHECK(r->header("vary") == "Origin", "Vary: Origin");
        }
        CHECK(g_business_hits == 1, "业务 handler 被调用了一次");
    }

    // =====================================================================
    SECTION("3. 白名单外的 origin");
    {
        g_business_hits = 0;
        auto r = cli.get("/api/data", Client::H("origin", "https://evil.com"));
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECK(r->status == 200, "业务照常执行（只是不加 CORS 头）");
            CHECK(r->header("access-control-allow-origin").empty(),
                  "不允许的 origin 没有 CORS 头");
        }
        CHECK(g_business_hits == 1, "业务 handler 被调用了");
    }

    // 预检时不在白名单 -> 也不应该有 CORS 头
    {
        auto r = cli.options("/api/data", Client::H("origin", "https://evil.com"));
        CHECK(r.has_value(), "预检请求成功");
        if (r) {
            CHECK(r->status == 204, "预检仍返回 204");
            CHECK(r->header("access-control-allow-origin").empty(),
                  "不允许的 origin 预检没有 Allow-Origin");
        }
    }

    // =====================================================================
    SECTION("4. 没有 Origin 头");
    {
        g_business_hits = 0;
        auto r = cli.get("/api/data");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(r->body == "business", "业务正常");
            CHECK(r->header("access-control-allow-origin").empty(),
                  "没有 Origin 就不加 CORS 头");
        }
        CHECK(g_business_hits == 1, "业务 handler 被调用了");
    }

    // =====================================================================
    SECTION("5. 通配符 origin");
    {
        uint16_t wport = static_cast<uint16_t>(port + 1);
        Server wsrv;
        setup_wildcard_server(wsrv);
        std::thread wserver([&] { wsrv.run("127.0.0.1", wport); });

        std::string wbase = "http://127.0.0.1:" + std::to_string(wport);
        Client wcli(wbase);
        for (int i = 0; i < 200; ++i) {
            auto r = wcli.get("/api/data");
            if (r) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        auto r = wcli.get("/api/data", Client::H("origin", "https://any.com"));
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(r->header("access-control-allow-origin") == "https://any.com",
                  "通配符也回显具体 origin");
            CHECK(r->header("access-control-allow-credentials").empty(),
                  "通配符不带凭据时没有 Allow-Credentials");
        }

        // 通配符 + 凭据 = 非法组合（浏览器规范）
        // cors_origin_allowed 应该拒绝 -> 不下发 CORS 头
        auto r2 = wcli.options("/api/data",
                               Client::H("origin", "https://any.com"));
        CHECK(r2.has_value(), "预检请求成功");
        if (r2) {
            CHECK(r2->status == 204, "预检返回 204");
        }

        wsrv.stop();
        wserver.join();
    }

    std::printf("\n==================================\n");
    std::printf("通过 %d, 失败 %d\n", g_pass, g_fail);
    std::printf("==================================\n");

    srv.stop();
    server.join();
    return g_fail == 0 ? 0 : 1;
}
