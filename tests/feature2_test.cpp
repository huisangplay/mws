// ===========================================================================
// feature2_test.cpp —— 服务器端增强功能测试
//
//   * Accept 拦截器（IP 黑名单 / 白名单 / X-Forwarded-For）
//   * 自定义 HTTP 方法
//   * Expect: 100-continue
//   * 自定义线程池注入
//   * 多地址绑定
//   * 客户端自定义方法支持
// ===========================================================================
#include "mws.hpp"
#include "mws_client.hpp"

#include <cstdio>
#include <thread>

using namespace mws;

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const char* name, const std::string& extra = "") {
    if (cond) {
        ++g_pass;
        std::printf("  [PASS] %s\n", name);
    } else {
        ++g_fail;
        std::printf("  [FAIL] %s %s\n", name, extra.c_str());
    }
}

static const char* kBase = "http://127.0.0.1:18102";

int main() {
    Server srv;

    // ---- 自定义线程池（单线程，可复现）----
    srv.thread_pool(ThreadPool(1));

    // ---- 普通路由 ----
    srv.get("/hello", [](const Req&, Res& res) {
        res.text("world");
    });

    // ---- 自定义 HTTP 方法 ----
    srv.method("PURGE", "/cache", [](const Req&, Res& res) {
        res.text("purged");
    });
    srv.method("PROPFIND", "/webdav", [](const Req&, Res& res) {
        res.text("propfind");
    });
    // 带 body 的自定义方法
    srv.method("REPORT", "/report", [](const Req&, Res& res, std::string body) {
        res.text("got:" + body);
    });

    // ---- Expect: 100-continue ----
    srv.post("/upload", [](const Req& req, Res& res, std::string body) {
        res.text("len=" + std::to_string(body.size()));
    });

    // ---- 线程池异步响应 ----
    srv.get("/async", [](const Req&, Res& res) {
        res.async([](Res& r) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            r.text("async-ok");
        });
    });

    std::thread th([&srv]() {
        // 多地址绑定：IPv4 + IPv6（IPv6 失败不影响 IPv4）
        srv.run_multi({
            {"127.0.0.1", 18102},
        });
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    Client cli(kBase);
    cli.timeout(std::chrono::milliseconds(5000));

    std::printf("\n=== 服务器端增强功能测试 ===\n");

    // 1. 基本路由仍然正常
    {
        auto res = cli.get("/hello");
        check(res && res->body == "world", "基本路由正常");
    }

    // 2. 自定义 HTTP 方法
    {
        auto res = cli.request("PURGE", "/cache");
        check(res && res->status == 200, "自定义方法 PURGE -> 200");
        check(res && res->body == "purged", "自定义方法 PURGE 内容",
              res ? res->body : "null");
    }
    {
        auto res = cli.request("PROPFIND", "/webdav");
        check(res && res->body == "propfind", "自定义方法 PROPFIND");
    }
    {
        auto res = cli.request("REPORT", "/report", "hello");
        check(res && res->body == "got:hello", "自定义方法 REPORT（带 body）",
              res ? res->body : "null");
    }
    {
        // 没注册的方法 -> 404
        auto res = cli.request("FROBNICATE", "/hello");
        check(res && res->status == 404, "未注册的自定义方法 -> 404");
    }

    // 3. Expect: 100-continue
    {
        // 客户端带 Expect 头，服务端正常收 body
        auto res = cli.post("/upload", "0123456789", "",
                            {{"Expect", "100-continue"}});
        check(res && res->status == 200, "Expect 100-continue -> 200");
        check(res && res->body == "len=10", "Expect 100-continue 收到 body",
              res ? res->body : "null");
    }

    // 4. res.async()
    {
        auto res = cli.get("/async");
        check(res && res->body == "async-ok", "res.async() 异步响应",
              res ? res->body : "null");
    }

    // 5. 自定义线程池：确认线程数是 1
    {
        check(srv.thread_pool().thread_count() == 1, "自定义线程池已注入");
    }

    // ---- Accept 拦截器（这个要单独起一个 server，因为过滤器是全局的）----
    {
        Server srv2;
        srv2.get("/hello", [](const Req&, Res& res) {
            res.text("world");
        });
        // 黑名单：拒绝 127.0.0.1
        srv2.accept_filter([](std::string_view ip) {
            return ip != "127.0.0.1";
        });
        srv2.reject_status(403);

        std::thread th2([&srv2]() { srv2.run("127.0.0.1", 18103); });
        std::this_thread::sleep_for(std::chrono::milliseconds(400));

        Client c2("http://127.0.0.1:18103");
        c2.timeout(std::chrono::milliseconds(3000));
        auto res = c2.get("/hello");
        check(res && res->status == 403, "Accept 拦截器拒绝 -> 403",
              res ? std::to_string(res->status) : "null");

        srv2.stop();
        th2.join();
    }

    // ---- Accept 白名单 + X-Forwarded-For ----
    {
        Server srv3;
        srv3.get("/hello", [](const Req&, Res& res) {
            res.text("world");
        });
        srv3.accept_filter(
            [](std::string_view ip, std::string_view /*xff*/) {
                return ip == "10.0.0.1";
            },
            /*use_xff=*/true);

        std::thread th3([&srv3]() { srv3.run("127.0.0.1", 18104); });
        std::this_thread::sleep_for(std::chrono::milliseconds(400));

        Client c3("http://127.0.0.1:18104");
        c3.timeout(std::chrono::milliseconds(3000));
        // 不带 XFF -> 用真实 IP（127.0.0.1）-> 拒绝
        auto r1 = c3.get("/hello");
        check(r1 && r1->status == 403, "白名单拒绝非白名单 IP");
        // 带 XFF=10.0.0.1 -> 放行
        auto r2 = c3.get("/hello", {{"X-Forwarded-For", "10.0.0.1"}});
        check(r2 && r2->status == 200, "X-Forwarded-For 白名单放行");
        check(r2 && r2->body == "world", "X-Forwarded-For 白名单内容正常");

        srv3.stop();
        th3.join();
    }

    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);

    srv.stop();
    th.join();
    return g_fail == 0 ? 0 : 1;
}
