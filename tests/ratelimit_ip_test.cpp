// ===========================================================================
// 按 IP 限流中间件的回归测试
//
// 覆盖 mw::rate_limit_by_ip() 的行为：
//   1. 超过额度 -> 返回 429（而不是正常 200）
//   2. 429 的响应里带 Retry-After（且 >= 1）
//   3. X-Forwarded-For 优先于 socket IP
//   4. 拿到 IP 之前**不会**先执行业务逻辑
//
// 背景（曾经的 bug）：
//
//   rate_limit_by_ip() 原来的实现是：
//
//       if (key.empty()) {
//           next();                       // <-- 先跑完整个业务逻辑
//           auto r = limiter->acquire(ip);
//           if (!r.allowed) {
//               ratelimit_reject(res, r);  // <-- 响应早就发出去了，写不进去
//               return;
//           }
//           ...
//       }
//
//   也就是说：**限流判定发生在响应已经发出之后**。
//   ratelimit_reject() 写进了一个已经 end() 的响应 —— 什么都不会发生，
//   客户端拿到的还是正常的 200。
//
//   结果就是：走 socket IP 的那条分支，**限流完全没生效**。
//
//   现在改成「先判后放」：remote_ip() 在 next() 之前就能拿到
//   （uWS 的 getRemoteAddressAsText() 直接读 socket），
//   所以先判额度，超了就直接 429，根本不进业务逻辑。
//
// ===========================================================================
#include <cstdio>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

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

// 业务 handler 被调用的次数
static int g_handler_hits = 0;

int main(int argc, char** argv) {
    int port = 18291;
    if (argc > 1) port = atoi(argv[1]);

    std::printf("========== 按 IP 限流测试 ==========\n");

    Server srv;

    // 每秒只放 2 个请求，突发 2
    auto limiter = std::make_shared<mw::ratelimit::TokenBucket>(2, 2);
    mw::rate_limit_by_ip(srv, limiter);

    srv.get("/limited", [](const Req&, Res& res) {
        ++g_handler_hits;
        res.text("ok");
    });

    std::thread server([&] { srv.run("127.0.0.1", static_cast<uint16_t>(port)); });

    std::string base = "http://127.0.0.1:" + std::to_string(port);
    Client cli(base);
    for (int i = 0; i < 200; ++i) {
        auto r = cli.get("/limited");
        if (r) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // =====================================================================
    SECTION("1. 超过额度返回 429（核心回归）");
    {
        g_handler_hits = 0;

        // 连续打 6 个请求（额度只有 2 个）
        int ok_count = 0, limited_count = 0;
        std::vector<ClientResponse> responses;
        for (int i = 0; i < 6; ++i) {
            auto r = cli.get("/limited");
            if (!r) continue;
            responses.push_back(*r);
            if (r->status == 429) limited_count++;
            else if (r->status == 200) ok_count++;
        }

        CHECK(ok_count >= 1, "至少有请求被放行");
        CHECK(limited_count >= 1,
              "超出额度的请求返回 429（限流真的生效了）");

        // 关键断言：被拒的请求**不能**同时是 200
        // （旧实现里 429 写不进去，客户端拿到的全是 200）
        bool any_429_with_ok_body = false;
        for (auto& r : responses) {
            if (r.status == 429 && r.body.find("too many requests") ==
                                       std::string::npos) {
                any_429_with_ok_body = true;
            }
        }
        CHECK(!any_429_with_ok_body, "429 响应带的是限流错误体，不是业务响应");

        // 被拒时业务逻辑不应该被执行
        CHECK(g_handler_hits == ok_count,
              "被限流的请求没有进入业务逻辑");
    }

    // =====================================================================
    SECTION("2. 429 的响应头");
    {
        // 先把额度用光
        // 响应本身不是断言目标（断言的是后续那个请求拿到 429），显式丢弃。
        for (int i = 0; i < 8; ++i) (void)cli.get("/limited");

        auto r = cli.get("/limited");
        CHECK(r.has_value(), "请求成功");
        if (r && r->status == 429) {
            CHECK(r->header("retry-after").size() > 0, "带 Retry-After 头");
            CHECK(r->header("x-ratelimit-remaining") == "0",
                  "带 X-Ratelimit-Remaining: 0");
            // Retry-After 至少是 1（不能是 0，否则客户端会紧循环重试）
            std::string ra_s(r->header("retry-after"));
            long long ra = atoll(ra_s.c_str());
            CHECK(ra >= 1, "Retry-After 至少 1 秒");
        }
    }

    // =====================================================================
    SECTION("3. X-Forwarded-For 优先于 socket IP");
    {
        // 换一个「身份」——不同的 XFF 就是不同的限流桶
        auto r1 = cli.get("/limited",
                          Client::H("x-forwarded-for", "1.2.3.4"));
        CHECK(r1.has_value(), "带 XFF 的请求成功");

        // 同一个 XFF 连续请求 —— 第二个应该被限流
        auto r2 = cli.get("/limited",
                          Client::H("x-forwarded-for", "1.2.3.4"));
        auto r3 = cli.get("/limited",
                          Client::H("x-forwarded-for", "1.2.3.4"));
        CHECK(r2.has_value() && r3.has_value(), "重复 XFF 的请求成功");

        // 不同的 XFF 是独立的桶
        auto r4 = cli.get("/limited",
                          Client::H("x-forwarded-for", "5.6.7.8"));
        CHECK(r4.has_value(), "不同 XFF 的请求成功");
        if (r2 && r3 && r4) {
            CHECK(r4->status != 429,
                  "不同的 XFF 不会被之前那个桶限流");
        }
    }

    // =====================================================================
    SECTION("4. 没有 XFF 时用 socket IP");
    {
        // socket IP 全程一样 -> 额度很快用完
        auto r1 = cli.get("/limited");
        auto r2 = cli.get("/limited");
        auto r3 = cli.get("/limited");
        CHECK(r1.has_value() && r2.has_value() && r3.has_value(),
              "无 XFF 的请求都成功");
        if (r1 && r2 && r3) {
            // 至少有一个被限流（说明 socket IP 也被当成限流维度）
            CHECK(r3->status == 429 || r2->status == 429 || r1->status == 429,
                  "socket IP 也参与限流");
        }
    }

    std::printf("\n==================================\n");
    std::printf("通过 %d, 失败 %d\n", g_pass, g_fail);
    std::printf("==================================\n");

    srv.stop();
    server.join();
    return g_fail == 0 ? 0 : 1;
}
