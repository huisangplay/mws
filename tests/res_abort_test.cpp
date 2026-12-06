// ===========================================================================
// Res 断开回调（on_abort）回归测试
//
// 覆盖一个曾经存在、后果严重的 bug：
//
//   **uWS 的 onAborted 是单槽（赋值语义），后注册的会覆盖先注册的。**
//
//   uWS 的实现（vendor/include/uWebSockets/HttpResponse.h）：
//       HttpResponse *onAborted(MoveOnlyFunction<void()> &&handler) {
//           httpResponseData->onAborted = std::move(handler);   // <- 赋值！
//           return this;
//       }
//
//   而 mws 的 Res 构造函数**已经**注册了一个 onAborted，
//   它负责：
//       1. 置 aborted 标志（Res::aborted()）
//       2. 跑所有用户通过 res.on_abort(...) 注册的回调
//
//   如果框架内部其它地方又调了一次 res->onAborted(...)，
//   前面那个就被**覆盖**了 —— 后果：
//       * Res::aborted() 永远返回 false
//         -> 异步 handler 以为客户端还连着 -> 往死 socket 写
//       * 所有 res.on_abort(...) 回调**永远不会被触发**
//         -> SSE 订阅者永远留在 topic 里（内存泄漏）
//         -> 清理 / 限流逻辑不执行
//
//   曾经的触发点：
//       * Server::collect_body()   —— 收 body 时挂「客户端断了就别收了」
//       * Server::dispatch_streaming() —— 同样挂了一个
//
//   修复：全部改用 Res::on_abort()（追加语义），
//         由 Res 构造函数注册的那个 onAborted 统一分发。
//
// ===========================================================================
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <winsock2.h>
#include <ws2tcpip.h>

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
            std::printf("  [FAIL] %s  (%s:%d)\n", std::string(msg).c_str(), __FILE__, __LINE__); \
            std::fflush(stdout);                                            \
        }                                                                   \
    } while (0)

#define SECTION(name)                    \
    do {                                  \
        std::printf("== %s ==\n", name); \
        std::fflush(stdout);              \
    } while (0)

// 全局状态：用来观察 on_abort 回调有没有被触发
static std::atomic<int> g_abort_fired{0};

int main(int argc, char** argv) {
    int port = 18461;
    if (argc > 1) port = atoi(argv[1]);

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    Server srv;

    // ---- 普通 POST（走 collect_body 路径）----
    srv.post("/echo", [](const Req& req, Res& res) {
        res.on_abort([]() { g_abort_fired.fetch_add(1); });
        res.text("got:" + req.body()).end_stream();
    });

    // ---- 普通 POST + 响应保持打开（用于测试断开）----
    srv.post("/echo_hold", [](const Req& req, Res& res) {
        res.on_abort([]() { g_abort_fired.fetch_add(1); });
        res.write("got:" + req.body());
        // 不 end_stream() —— 故意让响应悬着
    });

    // ---- 流式 POST（走 dispatch_streaming 路径）----
    srv.post("/stream", [](const Req& req, Res& res) {
        res.on_abort([]() { g_abort_fired.fetch_add(1); });
        req.body_stream([](std::string_view chunk, bool) { return true; });
        req.on_stream_end([](const Req&, Res& res) {
            res.text("streamed").end_stream();
        });
    });

    // ---- 流式 POST + 响应保持打开（用于测试断开）----
    //
    // 注意：body_stream 的回调返回 true 表示「继续接收」。
    // 客户端 RST 后 uWS 触发 onAborted -> aborted 标志置位。
    srv.post("/stream_hold", [](const Req& req, Res& res) {
        res.on_abort([]() { g_abort_fired.fetch_add(1); });
        res.write("streaming");
        req.body_stream([](std::string_view chunk, bool) { return true; });
        // 不 end_stream() —— 故意让响应悬着
    });

    // ---- 保持连接打开的端点 ----
    //
    // ⚠️ 关键：uWS 在**响应完成**（markDone）时会清掉 onAborted。
    // 所以如果 handler 立刻 end_stream()，客户端后来的 RST
    // 根本不会触发 abort 回调 —— 测试就会误报失败。
    //
    // 正确做法：用 res.write() 开一个 chunked 响应但**不 end()**，
    // 让响应一直处于「未完成」状态。这样客户端断开时，
    // uWS 一定会触发 onAborted。
    srv.get("/hold", [](const Req&, Res& res) {
        res.on_abort([]() { g_abort_fired.fetch_add(1); });
        res.write("holding");
        // 注意：不调 end_stream() —— 故意让响应悬着。
    });

    // ---- 延迟注册 on_abort 的端点 ----
    //
    // 用来覆盖「回调注册**晚于**断开」这条路径：
    // on_abort() 必须检查 aborted 标志，当场执行。
    //
    // 用法要点：
    //   1. detach() 把 Res 的所有权交出来 —— 否则 handler 返回后
    //      Res 就析构了，跨线程访问它就是 use-after-free。
    //   2. Res::on_abort() 本身是线程安全的（abort_state_ 是 shared_ptr，
    //      aborted 是 atomic），可以在别的线程上调用。
    srv.get("/late", [](const Req&, Res& res) {
        auto a = res.detach();
        // ⚠️ 注意：detach() 之后 res.r_ 已被移走（成了 nullptr）。
        //    再对 res 调 write() 是安全的 —— Res::write() 有 !r_ 守卫。
        res.write("late");
        // 不 end_stream() —— 保持响应打开
        std::thread([a = std::move(a)]() mutable {
            // 睡够时间，确保客户端的 RST 已经到达服务端
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            a->on_abort([]() { g_abort_fired.fetch_add(1); });
        }).detach();
    });

    // ---- GET 端点（走普通路径）----
    srv.get("/probe", [](const Req&, Res& res) {
        res.on_abort([]() { g_abort_fired.fetch_add(1); });
        res.text("probe").end_stream();
    });

    std::thread server([&] { srv.run("127.0.0.1", port); });

    std::string base = "http://127.0.0.1:" + std::to_string(port);
    Client probe(base);
    bool up = false;
    for (int i = 0; i < 200; ++i) {
        auto r = probe.get("/probe");
        if (r) { up = true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!up) {
        std::printf("  [FAIL] 服务器未启动\n");
        WSACleanup();
        return 1;
    }

    // ---- 工具：发一个请求然后**立刻断开**（不读响应）----
    //
    // 这是模拟「客户端中途断开」的唯一可靠方式 ——
    // mws::Client 的 get/post 会等完整响应，
    // 那样连接是正常关闭的（服务端不会触发 onAborted）。
    //
    // ⚠️ 关键细节（诊断出来的）：
    //   如果「发完请求立刻 RST」，服务端可能在**还没派发 handler**
    //   之前就收到了断开事件 —— uWS 直接关闭 socket，handler 根本不会跑。
    //   （诊断计数 handler_ran=0 就是这么来的。）
    //
    //   所以正确顺序是：
    //       1. 发请求
    //       2. **等一小会儿**，让服务端把 handler 跑起来、
    //          并把响应头写出去（响应保持打开）
    //       3. 再 RST 断开
    auto abort_mid_request = [port](const char* raw_request) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<unsigned short>(port));
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            closesocket(s);
            return;
        }
        send(s, raw_request, static_cast<int>(strlen(raw_request)), 0);
        // 等服务端把 handler 跑起来（诊断证明：不等的话 handler 不会执行）
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        // 不读响应，直接断开（带 RST，确保服务端立刻收到断开事件）
        linger lg{1, 0};
        setsockopt(s, SOL_SOCKET, SO_LINGER, reinterpret_cast<char*>(&lg),
                   sizeof(lg));
        closesocket(s);
    };

    // =====================================================================
    SECTION("1. 正常请求不触发 on_abort");
    {
        g_abort_fired.store(0);
        Client c(base);
        auto r = c.post("/echo", "hello", "text/plain");
        CHECK(r.has_value(), "POST /echo 成功");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(g_abort_fired.load() == 0, "正常完成的请求不触发 on_abort");
    }

    // =====================================================================
    SECTION("2. 流式 POST 正常路径");
    {
        g_abort_fired.store(0);
        Client c(base);
        auto r = c.post("/stream", "some body data", "text/plain");
        CHECK(r.has_value(), "POST /stream 成功");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(g_abort_fired.load() == 0, "正常完成的请求不触发 on_abort");
    }

    // =====================================================================
    SECTION("3. POST 中途断开：on_abort 必须被触发");
    //
    // 核心检查：如果 collect_body 覆盖了 onAborted，
    // 服务端的 on_abort 回调就**永远不会**被触发。
    //
    // 两个要点：
    //   1. 用 /echo_hold（响应保持打开），否则响应已完成，
    //      uWS 清掉 onAborted，回调不会触发。
    //   2. Content-Length 必须和**实际发送的字节数**一致 ——
    //      否则 collect_body() 会一直等 body，
    //      handler 根本不会被派发（和诊断里 handler_ran=0 一个原因）。
    {
        static const char* kPost =
            "POST /echo_hold HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Content-Type: text/plain\r\n"
            "Content-Length: 7\r\n"
            "\r\n"
            "partial";
        for (int i = 0; i < 3; ++i) {
            g_abort_fired.store(0);
            abort_mid_request(kPost);
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            CHECK(g_abort_fired.load() >= 1,
                  "POST 客户端断开后 on_abort 被触发");
        }
    }

    // =====================================================================
    SECTION("4. 流式 POST 中途断开：on_abort 必须被触发");
    {
        static const char* kStream =
            "POST /stream_hold HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Content-Type: text/plain\r\n"
            "Content-Length: 7\r\n"
            "\r\n"
            "partial";
        for (int i = 0; i < 3; ++i) {
            g_abort_fired.store(0);
            abort_mid_request(kStream);
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            CHECK(g_abort_fired.load() >= 1,
                  "流式 POST 客户端断开后 on_abort 被触发");
        }
    }

    // =====================================================================
    SECTION("5. GET 中途断开：on_abort 必须被触发");
    //
    // 用 /hold（响应保持打开）而不是 /probe，
    // 否则响应已完成 -> uWS 清掉 onAborted -> 回调永远不触发。
    {
        for (int i = 0; i < 3; ++i) {
            g_abort_fired.store(0);
            abort_mid_request(
                "GET /hold HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                "\r\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            CHECK(g_abort_fired.load() >= 1,
                  "GET 客户端断开后 on_abort 被触发");
        }
    }

    // =====================================================================
    SECTION("6. 断开后注册 on_abort：必须**立即**执行");
    //
    // 这是 on_abort() 的关键保证：
    // 如果断开**已经**发生，再注册回调就必须当场执行，
    // 否则清理逻辑永远不跑（订阅者泄漏）。
    //
    // /late 端点会 sleep 200ms 才注册回调，
    // 而客户端的 RST 几乎立刻就到 —— 所以注册时断开已经发生。
    {
        for (int i = 0; i < 3; ++i) {
            g_abort_fired.store(0);
            abort_mid_request(
                "GET /late HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                "\r\n");
            // 等够 200ms（延迟注册）+ 一点余量
            std::this_thread::sleep_for(std::chrono::milliseconds(600));
            CHECK(g_abort_fired.load() >= 1,
                  "断开后注册的 on_abort 被立即执行");
        }
    }

    std::printf("\n===== Res 断开回调回归测试: %d 通过, %d 失败 =====\n",
                g_pass, g_fail);
    std::fflush(stdout);

    srv.stop();
    server.join();
    WSACleanup();
    return g_fail == 0 ? 0 : 1;
}
