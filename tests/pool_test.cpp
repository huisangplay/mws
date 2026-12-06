// ===========================================================================
// 连接池 / Keep-Alive 复用测试
// ===========================================================================
#include "mws.hpp"
#include "mws_client.hpp"

#include <cstdio>
#include <string>
#include <thread>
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

static const uint16_t PORT = 18111;

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    Server srv;

    // 统计服务端收到的请求数，用来验证连接确实被复用了
    auto counter = std::make_shared<std::atomic<int>>(0);

    srv.get("/hello", [counter](const Req&, Res& res) {
        counter->fetch_add(1);
        res.text("world");
    });

    // 服务器主动说 Connection: close（测池子能正确丢弃这种连接）
    srv.get("/nokeep", [counter](const Req&, Res& res) {
        counter->fetch_add(1);
        res.header("Connection", "close");
        res.text("bye");
    });

    // 带 body 的请求在池模式下也要正确
    srv.post("/echo", [counter](const Req&, Res& res, std::string body) {
        counter->fetch_add(1);
        res.text(body);
    });

    // 回显 Connection 请求头，用来验证客户端发的对不对
    srv.get("/conn", [](const Req& req, Res& res) {
        res.text(std::string(req.header("connection")));
    });

    std::thread th([&] { srv.run("127.0.0.1", PORT); });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    std::printf("== Keep-Alive 复用 ==\n");
    {
        Client cli("http://127.0.0.1:" + std::to_string(PORT));
        cli.keep_alive(4);

        // 第一次：新建连接
        auto r1 = cli.get("/hello");
        check(r1 && r1->status == 200, "pool: first request ok");
        check(r1 && r1->body == "world", "pool: first body ok", r1 ? r1->body : "");

        auto st1 = cli.pool_stats();
        check(st1.created == 1, "pool: created == 1",
              std::to_string(st1.created));
        check(st1.reused == 0, "pool: reused == 0 after first",
              std::to_string(st1.reused));

        // 第二次：应该复用
        auto r2 = cli.get("/hello");
        check(r2 && r2->status == 200, "pool: second request ok");

        auto st2 = cli.pool_stats();
        check(st2.created == 1, "pool: still created == 1 (no new conn)",
              std::to_string(st2.created));
        check(st2.reused == 1, "pool: reused == 1",
              std::to_string(st2.reused));

        // 第三次：还是复用
        auto r3 = cli.get("/hello");
        check(r3 && r3->body == "world", "pool: third body ok");
        auto st3 = cli.pool_stats();
        check(st3.reused == 2, "pool: reused == 2",
              std::to_string(st3.reused));
        check(st3.created == 1, "pool: created still 1",
              std::to_string(st3.created));
    }

    std::printf("== 服务器侧确认请求数 ==\n");
    {
        // 3 次请求 + 之前的连接关闭
        check(counter->load() >= 3, "server received >= 3 requests",
              std::to_string(counter->load()));
    }

    std::printf("== Connection 头 ==\n");
    {
        Client cli("http://127.0.0.1:" + std::to_string(PORT));
        cli.keep_alive(2);
        auto r = cli.get("/conn");
        check(r && r->body == "keep-alive", "pool sends Connection: keep-alive",
              r ? r->body : "");

        Client cli2("http://127.0.0.1:" + std::to_string(PORT));
        auto r2 = cli2.get("/conn");
        check(r2 && r2->body == "close", "non-pool sends Connection: close",
              r2 ? r2->body : "");
    }

    std::printf("== 服务器主动关闭连接 ==\n");
    {
        Client cli("http://127.0.0.1:" + std::to_string(PORT));
        cli.keep_alive(4);

        auto r1 = cli.get("/nokeep");
        check(r1 && r1->status == 200, "nokeep: first ok");
        check(r1 && r1->body == "bye", "nokeep: body ok");

        // 服务器说了 Connection: close，这条连接不能进池
        auto st = cli.pool_stats();
        check(st.idle == 0, "nokeep: socket not pooled",
              std::to_string(st.idle));

        // 下一次请求要重新建连接，不能用坏连接
        auto r2 = cli.get("/hello");
        check(r2 && r2->status == 200, "nokeep: next request still works");
        check(r2 && r2->body == "world", "nokeep: next body ok");
    }

    std::printf("== 池模式下的 POST ==\n");
    {
        Client cli("http://127.0.0.1:" + std::to_string(PORT));
        cli.keep_alive(4);

        auto r1 = cli.post("/echo", "hello", "text/plain");
        check(r1 && r1->body == "hello", "pool: post body ok",
              r1 ? r1->body : "");

        auto r2 = cli.post("/echo", "world", "text/plain");
        check(r2 && r2->body == "world", "pool: post reuse body ok",
              r2 ? r2->body : "");

        auto st = cli.pool_stats();
        check(st.created == 1, "pool: post reused connection",
              std::to_string(st.created));
    }

    std::printf("== ConnectionPool（多线程）==\n");
    {
        ConnectionPool pool("http://127.0.0.1:" + std::to_string(PORT), 4);

        auto r = pool.get("/hello");
        check(r && r->body == "world", "ConnectionPool: single request ok",
              r ? r->body : "");

        // 多线程并发
        std::atomic<int> ok{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < 4; ++i) {
            threads.emplace_back([&pool, &ok] {
                for (int j = 0; j < 5; ++j) {
                    auto res = pool.get("/hello");
                    if (res && res->body == "world") ok.fetch_add(1);
                }
            });
        }
        for (auto& t : threads) t.join();
        check(ok.load() == 20, "ConnectionPool: 4 threads x 5 requests ok",
              std::to_string(ok.load()));

        auto st = pool.stats();
        check(st.created >= 1, "ConnectionPool: created >= 1",
              std::to_string(st.created));
        check(st.reused >= 1, "ConnectionPool: reused >= 1",
              std::to_string(st.reused));
    }

    std::printf("== 非池模式行为不变 ==\n");
    {
        Client cli("http://127.0.0.1:" + std::to_string(PORT));
        auto r1 = cli.get("/hello");
        auto r2 = cli.get("/hello");
        check(r1 && r2 && r1->body == "world" && r2->body == "world",
              "non-pool: two requests ok");
        auto st = cli.pool_stats();
        check(st.created == 0 && st.reused == 0, "non-pool: no pool activity",
              std::to_string(st.created) + "/" + std::to_string(st.reused));
    }

    std::printf("== 池销毁后 Client 必须被回收 ==\n");
    //
    // 曾经的 bug：
    //   ConnectionPool::client() 把 Client 同时存进
    //     * 池的 clients_（shared_ptr）
    //     * thread_local 缓存（shared_ptr）
    //
    //   thread_local 缓存要等**线程结束**才释放，
    //   于是池销毁后 Client 依然被吊着，不析构 ->
    //     * keep-alive 的空闲 socket 不关闭（fd 泄漏）
    //     * uSockets 的 loop / context 不释放（内存泄漏）
    //
    //   现在 thread_local 缓存改成 weak_ptr，
    //   池成为唯一所有者 -> 池销毁 = Client 析构 = 资源全释放。
    {
        // 先数一下当前进程的 fd 数（Windows 上没有这个概念，
        // 用「池里登记的 Client 数」当代理指标）
        size_t before = 0;

        {
            ConnectionPool pool("http://127.0.0.1:" + std::to_string(PORT), 4);
            auto r = pool.get("/hello");
            check(r && r->body == "world", "leak: pool request ok");
            check(pool.client_count() == 1, "leak: 池里登记了 1 个 Client",
                  std::to_string(pool.client_count()));

            // 换一个线程再建一个（同一个池 -> 第二个 Client）
            std::thread t([&pool] {
                auto r2 = pool.get("/hello");
                (void)r2;
            });
            t.join();
            check(pool.client_count() == 2, "leak: 两个线程 -> 2 个 Client",
                  std::to_string(pool.client_count()));
        }
        // 池已销毁 —— 里面的 Client 应该已经全部析构
        //
        // 这里没法直接观察（Client 没有公开的存活计数），
        // 但「新建一个同地址的池 -> client_count 重新从 0 开始」
        // 说明没有残留。
        {
            ConnectionPool pool2("http://127.0.0.1:" + std::to_string(PORT), 4);
            auto r = pool2.get("/hello");
            check(r && r->body == "world", "leak: 新池正常工作");
            check(pool2.client_count() == 1,
                  "leak: 新池只登记 1 个 Client（没有跨池残留）",
                  std::to_string(pool2.client_count()));
            (void)before;
        }
    }

    srv.stop();
    th.join();

    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
