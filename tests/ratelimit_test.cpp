// ===========================================================================
// M5 专项测试：限流器（三种算法）+ 健康检查下线
// ===========================================================================
#include "mws.hpp"
#include "mws_middleware.hpp"

#include <cstdio>
#include <memory>

int main() {
    mws::Server srv;

    // 令牌桶：2 个/秒，突发 3
    auto bucket = std::make_shared<mws::mw::ratelimit::TokenBucket>(2, 3);
    // 固定窗口：5 次/10 秒
    auto fixed = std::make_shared<mws::mw::ratelimit::FixedWindow>(
        5, std::chrono::seconds(10));
    // 滑动窗口：5 次/10 秒
    auto sliding = std::make_shared<mws::mw::ratelimit::SlidingWindow>(
        5, std::chrono::seconds(10));

    auto health = std::make_shared<mws::mw::HealthState>();

    // 限流只对 /limited/* 生效（用前缀中间件）
    srv.use("/limited/bucket",
            mws::as_middleware(
                [bucket](const mws::Req& req, mws::Res& res, const mws::Next& next) {
                    auto r = bucket->acquire("ip");
                    if (!r.allowed) {
                        res.status(429);
                        res.header("retry-after", std::to_string(r.retry_after));
                        res.json(std::map<std::string, long long>{
                            {"allowed", 0}, {"remaining", r.remaining},
                            {"retry_after", r.retry_after}});
                        return;
                    }
                    res.header("x-ratelimit-remaining", std::to_string(r.remaining));
                    next();
                },
                mws::order::HIGH));

    srv.use("/limited/fixed",
            mws::as_middleware(
                [fixed](const mws::Req&, mws::Res& res, const mws::Next& next) {
                    auto r = fixed->acquire("ip");
                    if (!r.allowed) {
                        res.status(429);
                        res.header("retry-after", std::to_string(r.retry_after));
                        res.json(std::map<std::string, long long>{
                            {"allowed", 0}, {"remaining", r.remaining},
                            {"retry_after", r.retry_after}});
                        return;
                    }
                    res.header("x-ratelimit-remaining", std::to_string(r.remaining));
                    next();
                },
                mws::order::HIGH));

    srv.use("/limited/sliding",
            mws::as_middleware(
                [sliding](const mws::Req&, mws::Res& res, const mws::Next& next) {
                    auto r = sliding->acquire("ip");
                    if (!r.allowed) {
                        res.status(429);
                        res.header("retry-after", std::to_string(r.retry_after));
                        res.json(std::map<std::string, long long>{
                            {"allowed", 0}, {"remaining", r.remaining},
                            {"retry_after", r.retry_after}});
                        return;
                    }
                    res.header("x-ratelimit-remaining", std::to_string(r.remaining));
                    next();
                },
                mws::order::HIGH));

    mws::mw::health_check(srv, health);

    srv.get("/limited/bucket", [](const mws::Req&, mws::Res& res) {
        res.text("ok");
    });
    srv.get("/limited/fixed", [](const mws::Req&, mws::Res& res) {
        res.text("ok");
    });
    srv.get("/limited/sliding", [](const mws::Req&, mws::Res& res) {
        res.text("ok");
    });

    // 下线开关：访问 /drain 切换就绪状态
    srv.get("/drain", [health](const mws::Req&, mws::Res& res) {
        health->set_draining();
        res.text("draining");
    });
    srv.get("/undrain", [health](const mws::Req&, mws::Res& res) {
        health->set_ready(true);
        res.text("ready");
    });

    srv.run("127.0.0.1", 38090);
    return 0;
}
