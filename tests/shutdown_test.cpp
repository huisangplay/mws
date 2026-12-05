// ===========================================================================
// shutdown_test —— 优雅停机回归测试
//
// 覆盖的问题（Windows / libuv 后端）：
//   Server::stop() 之前只调 app_->close()，
//   而 app_->run() -> us_loop_run() -> uv_run(UV_RUN_DEFAULT) **永不返回** ——
//   uv_run 只在收到 uv_stop() 或所有被引用的 handle 关闭时才退出。
//
//   后果：
//     * srv.stop(); th.join();   永久挂死
//     * Ctrl+C 走 mws_signal.hpp 的 on_shutdown -> srv.stop() 也退不出进程
//
// 修复：Server::run() 改成自己 pump 事件循环（us_loop_pump），
//       每轮检查原子停止标志。
//
// 本测试验证：
//   1. stop() 之后 run() 能返回（线程能 join）
//   2. stop() 可以从**另一个线程**调用
//   3. 停机后不再接受新连接
//   4. 反复 stop() 是安全的（幂等）
// ===========================================================================
#include "mws.hpp"
#include "mws_client.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const char* name) {
    if (cond) {
        g_pass++;
        std::printf("  [PASS] %s\n", name);
    } else {
        g_fail++;
        std::printf("  [FAIL] %s\n", name);
    }
    std::fflush(stdout);
}

static constexpr uint16_t kPort = 39517;

int main() {
    // ---------------------------------------------------------------------
    // 1. stop() 之后 run() 必须返回
    // ---------------------------------------------------------------------
    {
        std::atomic<bool> server_done{false};

        mws::Server srv;
        srv.get("/", [](const mws::Req&, mws::Res& res) { res.text("hi"); });

        std::thread th([&] {
            srv.run("127.0.0.1", kPort);
            server_done.store(true, std::memory_order_release);
        });

        // 等服务器起来
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        check(!server_done.load(std::memory_order_acquire),
              "run() 仍然阻塞（服务器在跑）");

        srv.stop();

        // 等 run() 返回（最多 3 秒）
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline &&
               !server_done.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        check(server_done.load(std::memory_order_acquire),
              "stop() 之后 run() 返回了");

        // 如果还没返回，join() 会永久挂死 —— 这里直接判定失败并强杀
        if (!server_done.load(std::memory_order_acquire)) {
            std::printf("  [FATAL] run() 没有返回，join() 会挂死\n");
            std::fflush(stdout);
            TerminateProcess(GetCurrentProcess(), 2);
        }

        th.join();
        check(true, "join() 成功返回（没有挂死）");
    }

    // ---------------------------------------------------------------------
    // 2. stop() 从另一个线程调用
    // ---------------------------------------------------------------------
    {
        std::atomic<bool> server_done{false};

        mws::Server srv;
        srv.get("/", [](const mws::Req&, mws::Res& res) { res.text("hi"); });

        std::thread th([&] {
            srv.run("127.0.0.1", kPort + 1);
            server_done.store(true, std::memory_order_release);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(400));

        // 另一个线程调 stop()
        std::thread stopper([&] { srv.stop(); });
        stopper.join();

        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline &&
               !server_done.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(server_done.load(std::memory_order_acquire),
              "跨线程 stop() 也能让 run() 返回");

        if (server_done.load(std::memory_order_acquire)) {
            th.join();
        } else {
            TerminateProcess(GetCurrentProcess(), 2);
        }
    }

    // ---------------------------------------------------------------------
    // 3. 反复 stop() 是幂等的（不能崩、不能挂）
    // ---------------------------------------------------------------------
    {
        std::atomic<bool> server_done{false};

        mws::Server srv;
        srv.get("/", [](const mws::Req&, mws::Res& res) { res.text("hi"); });

        std::thread th([&] {
            srv.run("127.0.0.1", kPort + 2);
            server_done.store(true, std::memory_order_release);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(400));

        srv.stop();
        srv.stop();
        srv.stop();

        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline &&
               !server_done.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(server_done.load(std::memory_order_acquire),
              "多次 stop() 后 run() 仍然返回（幂等）");

        if (server_done.load(std::memory_order_acquire)) {
            th.join();
        } else {
            TerminateProcess(GetCurrentProcess(), 2);
        }
    }

    // ---------------------------------------------------------------------
    // 4. stop() 之后端口应该被释放（能重新绑定同一个端口）
    // ---------------------------------------------------------------------
    {
        std::atomic<bool> server_done{false};

        mws::Server srv;
        srv.get("/", [](const mws::Req&, mws::Res& res) { res.text("hi"); });

        std::thread th([&] {
            srv.run("127.0.0.1", kPort + 3);
            server_done.store(true, std::memory_order_release);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        srv.stop();

        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline &&
               !server_done.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (server_done.load(std::memory_order_acquire)) {
            th.join();
        }

        // 立刻在同一个端口再起一个 —— 如果旧 socket 没释放，bind 会失败
        std::atomic<bool> server2_done{false};
        std::atomic<bool> got_listen{false};
        mws::Server srv2;
        srv2.get("/", [](const mws::Req&, mws::Res& res) { res.text("hi2"); });

        std::thread th2([&] {
            srv2.run("127.0.0.1", kPort + 3);
            server2_done.store(true, std::memory_order_release);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(500));

        // 客户端能连上就说明端口绑定成功
        {
            mws::Client cli("http://127.0.0.1:" + std::to_string(kPort + 3));
            auto r = cli.get("/");
            got_listen.store(r.has_value() && r->status == 200,
                             std::memory_order_release);
        }

        check(got_listen.load(std::memory_order_acquire),
              "stop() 后端口被释放（可以重新绑定）");

        srv2.stop();
        auto d2 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < d2 &&
               !server2_done.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (server2_done.load(std::memory_order_acquire)) {
            th2.join();
        }
    }

    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
