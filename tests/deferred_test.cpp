// ===========================================================================
// deferred_test.cpp —— 延迟响应模式回归测试
//
// 覆盖：Around 切面在 next() **之后**设置的响应头必须生效。
//
// 机制：Server 在「链上有切面 / 全局中间件 / after」时开启**延迟模式**
//       —— 响应先缓存在内存里，等整条链退栈后才写到 socket。
//       否则 Around 切面在 next() 返回后想改 header（比如 x-elapsed-us）
//       就来不及了（响应已经出去了）。
//
// ⚠️ 关键点：这个路由**故意不注册**任何全局中间件，也不注册 after ——
//    所以延迟模式**只能**靠 per-route 切面来开。
//    如果 need_deferred 的判断写错了，这个路由就会走「即时写出」路径，
//    下面那个 x-aspect-after 断言就会失败。
// ===========================================================================
#include "mws.hpp"
#include "mws_client.hpp"

#include <atomic>
#include <chrono>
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
    std::fflush(stdout);
}

static const char* kBase = "http://127.0.0.1:18193";

int main() {
    std::atomic<int> aspect_hits{0};

    Server srv;

    // ⚠️ 故意**不**注册任何全局中间件，也不注册 after ——
    //    这样 need_deferred 只能靠 per-route 切面来开。
    //
    // Around 切面：next() 之后设置一个响应头。
    // 如果延迟模式没开，响应已经写出去了，这个头就**不会**出现在响应里。
    auto around = [&aspect_hits](const Req&, Res& res, const Next& next) {
        next();
        aspect_hits.fetch_add(1, std::memory_order_relaxed);
        res.header("x-aspect-after", "yes");
    };

    srv.get("/aspect-only", [](const Req&, Res& res) { res.text("ok"); }, around);

    // res.async() + 延迟模式（切面开启）：后台任务写的内容必须在任务完成后
    // 被排回事件循环冲刷。回归点：此前只有“跳过提前冲刷”而无补冲刷，
    // 响应永远发不出去，客户端只能等到超时。
    srv.get("/async-aspect", [](const Req&, Res& res) {
        res.async([](Res& r) {
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            r.text("async-ok");
        });
    }, around);

    // 普通路由（无切面）—— 不应该被延迟模式影响
    srv.get("/plain", [](const Req&, Res& res) { res.text("plain"); });

    // 头部超时只量“建连 → 首个请求头”。下面用 keep-alive 连接验证：
    // 复用连接空闲超过该时限后再发请求，不应误判为慢速头部攻击（408）。
    srv.header_timeout(std::chrono::milliseconds(300));

    std::thread th([&srv]() { srv.run("127.0.0.1", 18193); });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    {
        Client cli(kBase);
        cli.timeout(std::chrono::seconds(5));

        // ---- 核心回归点 ----
        auto r = cli.get("/aspect-only");
        check(r && r->status == 200, "/aspect-only -> 200");
        check(r && r->body == "ok", "/aspect-only body 正确",
              r ? ("body=" + r->body) : "no response");

        // Around 切面在 next() 之后设置的响应头必须出现在响应里。
        // （延迟模式没开的话，这里会是空的 —— 核心回归断言）
        check(r && r->header("x-aspect-after") == "yes",
              "Around 切面在 next() 之后设置的响应头生效（延迟模式已开）",
              r ? ("x-aspect-after=" + std::string(r->header("x-aspect-after")))
                : "no response");

        check(aspect_hits.load() == 1, "Around 切面执行了",
              "aspect_hits=" + std::to_string(aspect_hits.load()));

        // ---- 普通路由不受影响 ----
        auto r2 = cli.get("/plain");
        check(r2 && r2->status == 200, "/plain -> 200");
        check(r2 && r2->body == "plain", "/plain body 正确");

        // ---- res.async() + 延迟模式 ----
        auto ra = cli.get("/async-aspect");
        check(ra && ra->status == 200, "/async-aspect -> 200（任务完成后已冲刷）",
              ra ? ("status=" + std::to_string(ra->status)) : "no response");
        check(ra && ra->body == "async-ok", "/async-aspect body 正确",
              ra ? ("body=" + ra->body) : "no response");

        // ---- keep-alive 后续请求不被误判为慢速头部 ----
        Client ka(kBase);
        ka.timeout(std::chrono::seconds(5)).keep_alive(2);
        auto k1 = ka.get("/plain");
        check(k1 && k1->status == 200, "keep-alive 首请求 200",
              k1 ? ("status=" + std::to_string(k1->status)) : "no response");
        std::this_thread::sleep_for(std::chrono::milliseconds(450));  // > header_timeout(300ms)
        auto k2 = ka.get("/plain");
        check(k2 && k2->status == 200, "keep-alive 空闲后复用不误报 408",
              k2 ? ("status=" + std::to_string(k2->status)) : "no response");
    }

    srv.stop();
    th.join();

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
