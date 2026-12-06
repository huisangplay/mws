// ===========================================================================
// 后置切面（After）+ Res 链式/快捷方式 测试
// ===========================================================================
#include "mws.hpp"
#include "mws_client.hpp"

#include <cstdio>
#include <string>
#include <vector>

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

static const uint16_t PORT = 18311;

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    Server srv;

    // ---- 记录 after 切面的执行情况 ----
    std::vector<std::string> after_log;
    std::vector<int> after_status;
    std::mutex log_mtx;

    srv.get("/hello", [](const Req&, Res& res) {
        res.text("world");
    });

    srv.get("/api/data", [](const Req&, Res& res) {
        res.json(std::map<std::string, int>{{"n", 42}});
    });

    srv.get("/api/other", [](const Req&, Res& res) {
        res.text("other");
    });

    srv.get("/notfound-path", [](const Req&, Res& res) {
        res.not_found("nope");
    });

    // ---- 全局后置切面 ----
    srv.after([&](const Req& req, Res& res) {
        {
            std::lock_guard<std::mutex> lk(log_mtx);
            after_log.push_back(std::string(req.path()));
            after_status.push_back(res.status_code());
        }
        // 后置切面可以改响应头
        res.header("X-After", "global");
    });

    // ---- 带前缀的后置切面 ----
    srv.after("/api", [&](const Req& req, Res& res) {
        {
            std::lock_guard<std::mutex> lk(log_mtx);
            after_log.push_back("prefix:" + std::string(req.path()));
        }
        res.header("X-Prefix-After", "api");
    });

    // ---- 切面对象形式 ----
    struct Timing {
        void operator()(const Req&, Res& res) const {
            res.header("X-Timing", "1");
        }
    };
    srv.after(Timing{});

    // ---- 只读请求的签名 ----
    std::atomic<int> read_only_count{0};
    srv.after([&](const Req&) { read_only_count.fetch_add(1); });

    std::thread th([&] { srv.run("127.0.0.1", PORT); });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    Client cli("http://127.0.0.1:" + std::to_string(PORT));

    std::printf("== After 切面执行 ==\n");
    {
        auto r = cli.get("/hello");
        check(r.has_value(), "after: request ok");
        check(r && r->header("x-after") == "global",
              "after: global aspect added header");
        check(r && r->header("x-timing") == "1",
              "after: aspect-object form added header");
        check(r && r->header("x-prefix-after").empty(),
              "after: prefix aspect did NOT run on /hello",
              std::string(r ? r->header("x-prefix-after") : ""));
    }

    std::printf("== After 前缀匹配 ==\n");
    {
        auto r = cli.get("/api/data");
        check(r.has_value(), "prefix: request ok");
        check(r && r->header("x-after") == "global",
              "prefix: global aspect ran");
        check(r && r->header("x-prefix-after") == "api",
              "prefix: prefix aspect ran");
    }

    std::printf("== After 能读到状态码 ==\n");
    {
        auto r = cli.get("/notfound-path");
        check(r.has_value(), "status: request ok");
        check(r && r->status == 404, "status: 404 returned", 
              std::to_string(r ? r->status : -1));

        bool found = false;
        {
            std::lock_guard<std::mutex> lk(log_mtx);
            for (int s : after_status) {
                if (s == 404) { found = true; break; }
            }
        }
        check(found, "status: after aspect saw status_code 404");
    }

    std::printf("== After 只读签名 ==\n");
    {
        int before = read_only_count.load();
        // 响应本身不是断言目标（断言的是「切面跑了没有」），所以显式丢弃。
        (void)cli.get("/hello");
        check(read_only_count.load() == before + 1,
              "readonly: after aspect with (const Req&) ran",
              std::to_string(read_only_count.load()));
    }

    std::printf("== After 执行次数 ==\n");
    {
        // /hello 触发：global + Timing + readonly = 3 个
        std::lock_guard<std::mutex> lk(log_mtx);
        check(after_log.size() >= 3, "count: at least 3 after aspects ran",
              std::to_string(after_log.size()));
    }

    std::printf("== After 优先级 ==\n");
    {
        // 优先级小的先执行
        Server srv2;
        std::vector<int> order_log;
        std::mutex m;

        srv2.get("/x", [](const Req&, Res& res) { res.text("x"); });

        srv2.after(order::HIGH, [&](const Req&, Res& res) {
            std::lock_guard<std::mutex> lk(m);
            order_log.push_back(1);
            res.header("X-Order", "1");
        });
        srv2.after(order::LOWEST, [&](const Req&, Res&) {
            std::lock_guard<std::mutex> lk(m);
            order_log.push_back(2);
        });

        std::thread t2([&] { srv2.run("127.0.0.1", PORT + 1); });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));

        Client c2("http://127.0.0.1:" + std::to_string(PORT + 1));
        // 响应本身不是断言目标（断言的是切面执行顺序），显式丢弃。
        (void)c2.get("/x");

        std::lock_guard<std::mutex> lk(m);
        check(order_log.size() == 2, "priority: both ran");
        check(order_log.size() == 2 && order_log[0] == 1 && order_log[1] == 2,
              "priority: HIGH ran before LOWEST");

        srv2.stop();
        t2.join();
    }

    srv.stop();
    th.join();

    // =======================================================================
    // Res 链式 / 快捷方式
    // =======================================================================
    std::printf("== Res 链式写法 ==\n");
    {
        Server srv3;
        srv3.get("/chain", [](const Req&, Res& res) {
            res.status(201)
               .header("X-A", "1")
               .header("X-B", "2")
               .text("chained");
        });

        srv3.get("/chain-json", [](const Req&, Res& res) {
            res.header("X-A", "1")
               .json(std::map<std::string, int>{{"x", 1}});
        });

        std::thread t3([&] { srv3.run("127.0.0.1", PORT + 2); });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));

        Client c3("http://127.0.0.1:" + std::to_string(PORT + 2));

        auto r = c3.get("/chain");
        check(r && r->status == 201, "chain: status 201",
              std::to_string(r ? r->status : -1));
        check(r && r->header("x-a") == "1", "chain: header X-A");
        check(r && r->header("x-b") == "2", "chain: header X-B");
        check(r && r->body == "chained", "chain: body",
              r ? r->body : "");

        auto r2 = c3.get("/chain-json");
        check(r2 && r2->header("content-type").find("application/json") == 0,
              "chain: json content-type",
              r2 ? std::string(r2->header("content-type")) : "");
        check(r2 && r2->body == "{\"x\":1}", "chain: json body",
              r2 ? r2->body : "");

        srv3.stop();
        t3.join();
    }

    std::printf("== Res 状态快捷方式 ==\n");
    {
        Server srv4;
        srv4.get("/ok", [](const Req&, Res& res) { res.text("fine"); });
        srv4.get("/created", [](const Req&, Res& res) { res.created(); });
        srv4.get("/nc", [](const Req&, Res& res) { res.no_content(); });
        srv4.get("/bad", [](const Req&, Res& res) { res.bad_request("bad"); });
        srv4.get("/nf", [](const Req&, Res& res) { res.not_found(); });
        srv4.get("/unauth", [](const Req&, Res& res) { res.unauthorized(); });
        srv4.get("/ie", [](const Req&, Res& res) { res.internal_error(); });

        std::thread t4([&] { srv4.run("127.0.0.1", PORT + 3); });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));

        Client c4("http://127.0.0.1:" + std::to_string(PORT + 3));

        auto r = c4.get("/ok");
        check(r && r->status == 200, "helper: text -> 200");
        check(r && r->body == "fine", "helper: text body");

        auto r2 = c4.get("/created");
        check(r2 && r2->status == 201, "helper: created -> 201",
              std::to_string(r2 ? r2->status : -1));

        auto r3 = c4.get("/nc");
        check(r3 && r3->status == 204, "helper: no_content -> 204",
              std::to_string(r3 ? r3->status : -1));

        auto r4 = c4.get("/bad");
        check(r4 && r4->status == 400, "helper: bad_request -> 400");
        check(r4 && r4->body.find("bad") != std::string::npos,
              "helper: bad_request body", r4 ? r4->body : "");

        auto r5 = c4.get("/nf");
        check(r5 && r5->status == 404, "helper: not_found -> 404");

        auto r6 = c4.get("/unauth");
        check(r6 && r6->status == 401, "helper: unauthorized -> 401");

        auto r7 = c4.get("/ie");
        check(r7 && r7->status == 500, "helper: internal_error -> 500");

        srv4.stop();
        t4.join();
    }

    std::printf("== 兜底路由（404 handler）==\n");
    {
        Server srv5;
        std::atomic<int> fb_hit{0};
        std::atomic<int> after_hit{0};

        srv5.get("/known", [](const Req&, Res& res) { res.text("known"); });

        srv5.after([&](const Req&, Res& res) {
            after_hit.fetch_add(1);
            res.header("X-Fallback-After", "yes");
        });

        srv5.fallback([&](const Req& req, Res& res) {
            fb_hit.fetch_add(1);
            res.status(404)
               .header("X-Custom-404", "1")
               .text("custom 404: " + std::string(req.path()));
        });

        std::thread t5([&] { srv5.run("127.0.0.1", PORT + 4); });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));

        Client c5("http://127.0.0.1:" + std::to_string(PORT + 4));

        // 已注册的路由正常
        auto r = c5.get("/known");
        check(r && r->status == 200, "fallback: known route ok");
        check(r && r->body == "known", "fallback: known route body");
        check(fb_hit.load() == 0, "fallback: not hit for known route",
              std::to_string(fb_hit.load()));

        // 未注册的路由 -> 走兜底
        auto r2 = c5.get("/nope");
        check(r2 && r2->status == 404, "fallback: 404 status",
              std::to_string(r2 ? r2->status : -1));
        check(r2 && r2->body == "custom 404: /nope", "fallback: custom body",
              r2 ? r2->body : "");
        check(r2 && r2->header("x-custom-404") == "1",
              "fallback: custom header set");
        check(fb_hit.load() == 1, "fallback: handler ran once",
              std::to_string(fb_hit.load()));

        // 404 也要走后置切面
        check(r2 && r2->header("x-fallback-after") == "yes",
              "fallback: after aspect ran on 404");
        check(after_hit.load() >= 2, "fallback: after aspect count",
              std::to_string(after_hit.load()));

        srv5.stop();
        t5.join();
    }

    std::printf("== 回归：Before 切面终结请求后不能再 next() ==\n");
    {
        Server srv6;
        std::atomic<int> handler_hit{0};

        // 前置切面自己终结了请求（模拟「缓存命中直接返回」）
        srv6.use("/cached", [](const Req&, Res& res) {
            res.text("from-cache");
        });

        srv6.get("/cached", [&handler_hit](const Req&, Res& res) {
            handler_hit.fetch_add(1);
            res.text("from-handler");
        });

        std::thread t6([&] { srv6.run("127.0.0.1", PORT + 5); });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));

        Client c6("http://127.0.0.1:" + std::to_string(PORT + 5));

        auto r = c6.get("/cached");
        // ⚠️ 如果切面之后还调 next()，handler 会再写一次响应 ——
        //    uWS 在「已发出的响应上再 end()」会直接崩（连接断）。
        check(r.has_value(), "before-terminate: request ok");
        check(r && r->status == 200, "before-terminate: status 200",
              std::to_string(r ? r->status : -1));
        check(r && r->body == "from-cache", "before-terminate: body from aspect",
              r ? r->body : "");
        check(handler_hit.load() == 0, "before-terminate: handler NOT called",
              std::to_string(handler_hit.load()));

        srv6.stop();
        t6.join();
    }

    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
