// ===========================================================================
// middleware_features.cpp —— #1/#2/#4/#5 功能演示
//
//   cmake --build build --target middleware_features
//   ./build/middleware_features.exe
//
// 演示内容：
//   * Prometheus / OpenMetrics /metrics + P50/P90/P99 分位读取
//   * X-Request-ID 透传 / 自动生成
//   * JWT HS256 签发/校验 + Bearer 角色中间件 + 签名 Cookie
//   * Client 拦截器（注入头 / 记录响应）+ 显式 no_timeout()
// ===========================================================================
#include "mws.hpp"
#include "mws_client.hpp"
#include "mws_config.hpp"
#include "mws_middleware.hpp"

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

using namespace mws;

int main() {
    const std::string secret = "demo-secret-at-least-32-chars-long";

    // ---- #1 Prometheus 指标 ----
    Server srv;
    auto metrics = mw::prometheus(srv);
    srv.use(mw::request_id());                       // ---- #2 Request ID ----
    srv.use("/api", mw::auth::basic_auth(
        mws::mw::auth::BasicAuthOptions{{{"admin", "pass"}}}));

    srv.get("/hello", [](const Req& req, Res& res) {
        mws::json::JsonValue body = mws::json::JsonValue::make_object();
        body["message"] = std::string("hello ") + mw::request_id_of(req);
        res.json(body);
    });

    mws::json::JsonValue claims = mws::json::JsonValue::make_object();
    claims["sub"] = std::string_view("demo-user");
    claims["role"] = std::string_view("admin");
    const std::string token = mw::auth::jwt_sign(claims, secret, std::chrono::hours{1});
    std::printf("[auth] token=%s\n", token.c_str());
    if (auto verified = mw::auth::jwt_verify(token, secret)) {
        std::printf("[auth] verified sub=%s\n",
                    std::string((*verified)["sub"].as_string("")).c_str());
    }

    std::thread th([&] { srv.run("127.0.0.1", 18180); });
    std::this_thread::sleep_for(std::chrono::milliseconds{250});

    // ---- #5 Client 拦截器 ----
    Client cli("http://127.0.0.1:18180");
    cli.use([](ClientRequest& req) {
        req.headers["x-client-tag"] = "demo";
        return true;
    });
    cli.use([](const ClientRequest& req, ClientResponse& res) {
        std::printf("[client] %s -> %d\n", req.url.c_str(), res.status);
    });
    if (auto r = cli.get("/hello", {{"x-request-id", "client-trace-001"}},
                         Client::basic("admin", "pass"))) {
        std::printf("[client] request-id=%s body=%s\n",
                    std::string(r->header("x-request-id")).c_str(), r->body.c_str());
    }

    if (auto r = cli.get("/metrics")) {
        std::printf("[metrics] P50=%.3f P90=%.3f P99=%.3f\n",
                    metrics->quantile("/hello", "GET", 0.50),
                    metrics->quantile("/hello", "GET", 0.90),
                    metrics->quantile("/hello", "GET", 0.99));
    }

    srv.stop();
    th.join();
    return 0;
}
