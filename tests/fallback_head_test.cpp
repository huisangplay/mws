// ===========================================================================
// 兜底路由（fallback）与 HEAD 路由的冲突 —— 回归测试
//
// ⚠️ 曾经的 bug：
//    setup_app() 里，兜底路由会注册 `app_->head("/*", catch_all)`，
//    让 HEAD 请求也能走到兜底。
//
//    但 uWS 的 HttpRouter::add() 开头是：
//        remove(methods[0], pattern, priority);
//    —— 先删掉同 pattern 的旧 handler。
//
//    所以用户注册过 `srv.head("/*", handler)` 时，
//    兜底路由的 head("/*") 会把用户的**覆盖掉**：
//    HEAD 请求全跑到兜底 -> 404。
//
//    典型受害者：静态文件服务
//        srv.get("/*", handler);
//        srv.head("/*", handler);   // 静态文件的 HEAD
//        srv.fallback(...);          // 兜底 404
//    -> HEAD /index.html 返回 404（GET 正常）
//
// 现在：用户注册过 HEAD 路由时，不再装兜底的 head("/*")。
// ===========================================================================
#include "mws.hpp"
#include "mws_client.hpp"

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

using namespace mws;

static int g_pass = 0, g_fail = 0;

static void check(bool cond, const char* name, std::string_view extra = "") {
    if (cond) {
        ++g_pass;
        std::printf("  [PASS] %s\n", name);
    } else {
        ++g_fail;
        std::printf("  [FAIL] %s  %.*s\n", name, static_cast<int>(extra.size()), extra.data());
    }
    std::fflush(stdout);
}

// ===========================================================================
// 用例 1：用户注册了 head("/*") -> 用户的 HEAD 路由必须生效
// ===========================================================================
static void test_user_head_route_wins() {
    std::printf("== 用户注册的 head(\"/*\") 不被兜底覆盖 ==\n");

    const uint16_t PORT = 18521;
    Server srv;

    srv.get("/*", [](const Req&, Res& res) {
        res.text("get-body");
    });
    srv.head("/*", [](const Req&, Res& res) {
        res.text("head-body");
    });

    // 兜底路由（关键：它会注册 head("/*")）
    srv.fallback([](const Req&, Res& res) {
        res.status(status::NOT_FOUND).text("fallback");
    });

    std::thread th([&] { srv.run("127.0.0.1", PORT); });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    Client cli("http://127.0.0.1:" + std::to_string(PORT));

    // GET 正常
    {
        auto r = cli.get("/anything");
        check(r && r->status == 200, "GET /* -> 200");
        check(r && r->body == "get-body", "GET /* -> get-body",
              r ? r->body : "");
    }

    // ⚠️ 核心断言：HEAD 走用户的路由，不是兜底
    {
        auto r = cli.request("HEAD", "/anything");
        check(r && r->status == 200, "HEAD /* -> 200 (不是兜底的 404)",
              r ? std::to_string(r->status) : "null");
    }

    srv.stop();
    th.join();
}

// ===========================================================================
// 用例 2：用户**没有**注册 HEAD 路由 -> 兜底的 HEAD 仍然生效
// ===========================================================================
static void test_fallback_head_still_works() {
    std::printf("== 用户没注册 HEAD 路由时，兜底的 HEAD 仍然生效 ==\n");

    const uint16_t PORT = 18522;
    Server srv;

    srv.get("/*", [](const Req&, Res& res) {
        res.text("get-body");
    });
    // 注意：这里**故意不注册** head("/*")

    srv.fallback([](const Req&, Res& res) {
        res.status(status::NOT_FOUND).text("fallback");
    });

    std::thread th([&] { srv.run("127.0.0.1", PORT); });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    Client cli("http://127.0.0.1:" + std::to_string(PORT));

    {
        auto r = cli.get("/anything");
        check(r && r->status == 200, "GET /* -> 200");
    }
    {
        // 没有用户 HEAD 路由 -> HEAD 应该走兜底（404）
        auto r = cli.request("HEAD", "/anything");
        check(r && r->status == 404, "HEAD /* -> 404 (走兜底)",
              r ? std::to_string(r->status) : "null");
    }

    srv.stop();
    th.join();
}

// ===========================================================================
// 用例 3：用户注册了 head("/exact") -> 只影响 exact，不影响兜底
// ===========================================================================
static void test_exact_head_route() {
    std::printf("== 精确 HEAD 路由与兜底共存 ==\n");

    const uint16_t PORT = 18523;
    Server srv;

    srv.get("/exact", [](const Req&, Res& res) {
        res.text("exact-get");
    });
    srv.head("/exact", [](const Req&, Res& res) {
        res.text("exact-head");
    });

    srv.fallback([](const Req&, Res& res) {
        res.status(status::NOT_FOUND).text("fallback");
    });

    std::thread th([&] { srv.run("127.0.0.1", PORT); });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    Client cli("http://127.0.0.1:" + std::to_string(PORT));

    {
        auto r = cli.request("HEAD", "/exact");
        check(r && r->status == 200, "HEAD /exact -> 200");
    }
    {
        auto r = cli.request("HEAD", "/other");
        check(r && r->status == 404, "HEAD /other -> 404 (走兜底)",
              r ? std::to_string(r->status) : "null");
    }

    srv.stop();
    th.join();
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    test_user_head_route_wins();
    test_fallback_head_still_works();
    test_exact_head_route();

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
