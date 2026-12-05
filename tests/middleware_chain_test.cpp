// ===========================================================================
// middleware_chain_test.cpp —— 中间件链回归测试
//
// 覆盖的 bug：
//
//   1) **全局中间件在慢路径下被静默跳过**
//      setup_app() 里把全局中间件（prefix 为空）move 进了 global_chain，
//      导致 mws_ 里那份 Middleware 变成空的（MoveOnlyFn 被 move 走）。
//      而慢路径（has_prefix_mw_ == true，即存在前缀中间件时）
//      是通过 `sorted_mws_[i]->fn` 取中间件的 ——
//      于是全局中间件既不报错也不执行。
//
//      现在 global_chain 存的是**指针**，中间件本体一直活在 mws_ 里，
//      两条路径引用的是同一份。
//
//   2) **中间件执行顺序**：global -> prefix -> route aspects -> handler
//
//   3) **路由专属切面（aspects）与全局中间件的相对顺序**
// ===========================================================================
#include "mws.hpp"
#include "mws_client.hpp"

#include <atomic>
#include <cstdio>
#include <string>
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

static const char* kBase = "http://127.0.0.1:18191";

int main() {
    std::atomic<int> global_hits{0};
    std::atomic<int> prefix_hits{0};
    std::atomic<int> aspect_hits{0};
    // 执行顺序日志：global=1, prefix=10, aspect=100
    std::atomic<int> order_log{0};

    Server srv;

    // ---- 全局中间件（无前缀）—— 对所有路径生效 ----
    srv.use([&](const Req&, Res& res, const Next& next) {
        global_hits.fetch_add(1, std::memory_order_relaxed);
        order_log.fetch_add(1, std::memory_order_relaxed);
        next();
    });

    // ---- 前缀中间件 —— 只对 /api 生效 ----
    // 这会让 has_prefix_mw_ == true -> 走慢路径
    srv.use("/api", [&](const Req&, Res& res, const Next& next) {
        prefix_hits.fetch_add(1, std::memory_order_relaxed);
        order_log.fetch_add(10, std::memory_order_relaxed);
        next();
    });

    // ---- 路由专属切面 ----
    struct LoggingAspect {
        std::atomic<int>* counter;
        std::atomic<int>* order;
        void operator()(const Req& req, Res& res, const Next& next) const {
            counter->fetch_add(1, std::memory_order_relaxed);
            order->fetch_add(100, std::memory_order_relaxed);
            next();
        }
    };

    srv.get("/api/hello", [](const Req&, Res& res) { res.text("hi"); },
            LoggingAspect{&aspect_hits, &order_log});
    srv.get("/other", [](const Req&, Res& res) { res.text("other"); });

    std::thread th([&srv]() { srv.run("127.0.0.1", 18191); });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    {
        Client cli(kBase);
        cli.timeout(std::chrono::seconds(5));

        // ---- 1. 走前缀的路径：全局 + 前缀 + 切面都应该执行 ----
        auto r1 = cli.get("/api/hello");
        check(r1 && r1->status == 200, "/api/hello -> 200");
        check(r1 && r1->body == "hi", "/api/hello body 正确");

        check(global_hits.load() == 1,
              "全局中间件在慢路径下执行了（核心回归点）",
              "global_hits=" + std::to_string(global_hits.load()));
        check(prefix_hits.load() == 1, "前缀中间件执行了",
              "prefix_hits=" + std::to_string(prefix_hits.load()));
        check(aspect_hits.load() == 1, "路由切面执行了",
              "aspect_hits=" + std::to_string(aspect_hits.load()));

        // 顺序：global(1) -> prefix(10) -> aspect(100) = 111
        check(order_log.load() == 111, "中间件顺序：global -> prefix -> aspect",
              "order_log=" + std::to_string(order_log.load()));

        // ---- 2. 不走前缀的路径：只有全局中间件 ----
        auto r2 = cli.get("/other");
        check(r2 && r2->status == 200, "/other -> 200");
        check(global_hits.load() == 2, "全局中间件对非前缀路径也执行",
              "global_hits=" + std::to_string(global_hits.load()));
        check(prefix_hits.load() == 1, "前缀中间件对非前缀路径不执行",
              "prefix_hits=" + std::to_string(prefix_hits.load()));
        check(aspect_hits.load() == 1, "非前缀路由没有切面（切面是路由专属的）",
              "aspect_hits=" + std::to_string(aspect_hits.load()));
    }

    srv.stop();
    th.join();

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
