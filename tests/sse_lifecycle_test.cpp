// ===========================================================================
// SSE 生命周期回归测试
//
// 覆盖三个曾经存在的严重缺陷：
//
//   1. **write_mtx_ 悬垂指针**（use-after-free）
//      SseSession 原本存的是 `&res.write_mtx_`（裸指针）。
//      但 Res 是**请求级**对象 —— handler 返回后 Ctx 被销毁，
//      Res 连同 write_mtx_ 一起没了。
//      而 SseSession 由 SseHub 持有，要活得**久得多**。
//      于是：hub 广播 -> SseSession::write() -> 锁一把**已析构的 mutex**
//      -> 直接段错误。
//
//   2. **socket 指针悬垂**（use-after-free）
//      uWS 关闭 socket 的顺序：
//          onAborted() -> ~HttpResponseData() -> 释放 socket 内存
//      如果别的线程（hub 广播）正好在这之间写 socket，
//      就是往已释放内存里写。
//      修复：socket 指针 + 保护它的锁放进共享的 IoState，
//      「判空+写」和「置空」严格互斥。
//
//   3. **断开回调永不触发**（订阅者泄漏）
//      如果客户端在 on_abort() 注册**之前**就断开了，
//      回调会进到一个永远不会被触发的列表里 —— 订阅者永远留在 topic 里。
//      修复：on_abort() 检查 aborted 标志，已断开就当场执行。
//
// ===========================================================================
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "mws.hpp"
#include "mws_client.hpp"
#include "mws_sse.hpp"

using namespace mws;

static int g_pass = 0, g_fail = 0;

// 注意：msg 可能是 const char* 也可能是 std::string（拼接出来的）。
// %s 传 std::string 是 UB，所以统一转成 const char*。
// 用一个小的辅助函数而不是 std::string(msg).c_str() ——
// 后者在 msg 已经是 const char* 时会触发 -Wuseless-cast（多余的拷贝）。
inline const char* check_msg(const char* s) { return s; }
inline const char* check_msg(const std::string& s) { return s.c_str(); }

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (cond) {                                                         \
            ++g_pass;                                                       \
        } else {                                                            \
            ++g_fail;                                                       \
            std::printf("  [FAIL] %s  (%s:%d)\n", check_msg(msg),           \
                        __FILE__, __LINE__);                               \
            std::fflush(stdout);                                            \
        }                                                                   \
    } while (0)

#define SECTION(name)                    \
    do {                                  \
        std::printf("== %s ==\n", name); \
        std::fflush(stdout);              \
    } while (0)

static std::shared_ptr<SseHub> g_hub;

static void setup_routes(Server& srv) {
    srv.get("/events/:topic", [](const Req& req, Res& res) {
        g_hub->attach(req, res, req.param("topic"), req.param("topic"));
    });

    // 订阅后立刻返回（不写任何数据）——
    // 用来模拟「handler 返回后 Res 被销毁，但 SSE 还在活着」的场景。
    srv.get("/silence/:topic", [](const Req& req, Res& res) {
        g_hub->attach(req, res, req.param("topic"), req.param("topic"));
    });

    srv.get("/broadcast/:topic/:msg", [](const Req& req, Res& res) {
        auto t = g_hub->topic(req.param("topic"));
        size_t n = t ? t->broadcast("news", req.param("msg")) : 0;
        res.text("sent to " + std::to_string(n)).end_stream();
    });

    srv.get("/stats", [](const Req&, Res& res) {
        res.text("subs=" + std::to_string(g_hub->total_subscribers()))
            .end_stream();
    });
}

int main(int argc, char** argv) {
    int port = 18351;
    if (argc > 1) port = atoi(argv[1]);

    g_hub = std::make_shared<SseHub>(32);

    Server srv;
    setup_routes(srv);

    std::thread server([&] { srv.run("127.0.0.1", static_cast<uint16_t>(port)); });

    std::string base = "http://127.0.0.1:" + std::to_string(port);
    Client probe(base);
    bool up = false;
    for (int i = 0; i < 200; ++i) {
        auto r = probe.get("/stats");
        if (r) { up = true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!up) {
        std::printf("  [FAIL] 服务器未启动\n");
        return 1;
    }

    // libcurl 的低速超时按整秒计：timeout < 1000ms 会被算成 1s，
    // 所以让等待窗口略大于客户端的 800ms 超时，避免并发运行时偶发卡住。
    constexpr int kClientWaitMs = 1200;

    // =====================================================================
    SECTION("1. handler 返回后 Res 销毁，SSE 仍能广播（write_mtx_ 悬垂回归）");
    //
    // 关键点：订阅请求的 handler 返回之后，Res（含 write_mtx_）就析构了。
    // 之后 hub 广播时，SseSession 还活着，但 write_mtx_ 早就没了。
    //
    // 老代码在这里会段错误（锁已析构的 mutex）。
    {
            std::atomic<bool> ready{false};
            std::thread t([&] {
                Client c(base);
                c.timeout(std::chrono::milliseconds(5000));
                // 响应本身不是断言目标（断言的是「连接建立后能收到事件」），
                // 所以显式丢弃。
                (void)c.stream_sse("/silence/room",
                         [](std::string_view, std::string_view) { return true; },
                         {}, {},
                         [&](int status,
                             const std::map<std::string, std::string>&) {
                             ready = (status == 200);
                         });
            });

        for (int i = 0; i < 150; ++i) {
            if (g_hub->total_subscribers() >= 1 && ready.load()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(ready.load(), "订阅端点已响应");
        CHECK(g_hub->total_subscribers() >= 1, "订阅者已登记");

        // handler 早就返回了 —— 此时 Res 已经析构。
        // 广播必须**不能**崩。
        for (int i = 0; i < 20; ++i) {
            auto r = probe.get("/broadcast/room/msg" + std::to_string(i));
            CHECK(r.has_value(), "广播请求成功（第 " + std::to_string(i) + " 次）");
            if (!r) break;
        }

        // 再来一次：此时订阅者可能已经因为客户端超时而断开，
        // 广播要能安全地跳过死掉的订阅者。
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        auto r2 = probe.get("/broadcast/room/final");
        CHECK(r2.has_value(), "断开后广播不崩");

        g_hub->close_all();
        if (t.joinable()) t.join();
    }

    // =====================================================================
    SECTION("2. 客户端断开后广播不崩（socket 指针悬垂回归）");
    //
    // 断开时 uWS 会：
    //     onAborted() -> ~HttpResponseData() -> 释放 socket
    //
    // 如果广播线程正好在这个窗口里写 socket -> use-after-free。
    // 这里用「断开 + 立刻广播」的高频循环来撞这个窗口。
    {
        for (int round = 0; round < 5; ++round) {
            std::atomic<bool> ready{false};
            std::thread t([&] {
                Client c(base);
                c.timeout(std::chrono::milliseconds(kClientWaitMs));
                // 响应本身不是断言目标，显式丢弃。
                (void)c.stream_sse("/events/gone" + std::to_string(round),
                             [](std::string_view, std::string_view) {
                                 return true;
                             },
                             {}, {},
                             [&](int status,
                                 const std::map<std::string, std::string>&) {
                                 ready = (status == 200);
                             });
            });

            for (int i = 0; i < 100; ++i) {
                if (ready.load()) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }

            // 客户端线程会因为超时而断开连接。
            // 同时定期广播 —— 保留断开/写交叉窗口，但不把读循环饿死。
            // 这个用例是竞态冒烟测试，不是压力测试；广播过密会让
            // libcurl 的低速超时迟迟不触发，并发运行时偶发挂死。
            std::atomic<bool> stop{false};
            std::thread broadcaster([&] {
                while (!stop.load()) {
                    (void)g_hub->broadcast("race", "x");
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            });

            t.join();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            stop.store(true);
            broadcaster.join();

            // 断开后订阅者应该被摘掉
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        CHECK(true, "并发断开 + 广播没有崩溃");
    }

    // =====================================================================
    SECTION("3. 断开后订阅者被自动摘除（回调泄漏回归）");
    {
        int before = 0;
        {
            std::atomic<bool> ready{false};
            std::thread t([&] {
                Client c(base);
                c.timeout(std::chrono::milliseconds(kClientWaitMs));
                // 响应本身不是断言目标，显式丢弃。
                (void)c.stream_sse("/events/leaky",
                             [](std::string_view, std::string_view) {
                                 return true;
                             },
                             {}, {},
                             [&](int status,
                                 const std::map<std::string, std::string>&) {
                                 ready = (status == 200);
                             });
            });

            for (int i = 0; i < 100; ++i) {
                if (ready.load()) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            before = static_cast<int>(g_hub->total_subscribers());
            CHECK(before >= 1, "订阅已登记");
            t.join();
        }

        // 客户端超时断开 -> 服务端 onAborted -> 摘除订阅者
        std::this_thread::sleep_for(std::chrono::milliseconds(kClientWaitMs + 200));
        int after = static_cast<int>(g_hub->total_subscribers());
        std::printf("     断开前 %d, 断开后 %d\n", before, after);
        CHECK(after < before, "断开后订阅者被摘除（没有泄漏）");
    }

    // =====================================================================
    SECTION("4. 多个订阅者同时断开 + 广播");
    {
        std::vector<std::thread> threads;
        std::atomic<int> live{0};
        for (int i = 0; i < 8; ++i) {
            threads.emplace_back([&, i] {
                Client c(base);
                c.timeout(std::chrono::milliseconds(kClientWaitMs + i * 60));
                // 响应本身不是断言目标（断言的是并发连接数），显式丢弃。
                (void)c.stream_sse("/events/multi",
                             [](std::string_view, std::string_view) {
                                 return true;
                             });
            });
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        for (int i = 0; i < 10; ++i) {
            (void)g_hub->broadcast("multi", "payload");
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }

        for (auto& th : threads) {
            if (th.joinable()) th.join();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kClientWaitMs));
        g_hub->close_all();
        CHECK(true, "多订阅者同时断开没有崩溃");
    }

    std::printf("\n===== SSE 生命周期回归测试: %d 通过, %d 失败 =====\n",
                g_pass, g_fail);
    std::fflush(stdout);

    srv.stop();
    server.join();
    return g_fail == 0 ? 0 : 1;
}
