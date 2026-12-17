// ===========================================================================
// optimization_features_test.cpp —— #1/#2/#4/#5/#6 回归测试
// ===========================================================================
#include "mws.hpp"
#include "mws_client.hpp"
#include "mws_config.hpp"
#include "mws_middleware.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

using namespace mws;

static int g_pass = 0, g_fail = 0;
static void check(bool cond, const char* name) {
    if (cond) { ++g_pass; std::printf("  [PASS] %s\n", name); }
    else { ++g_fail; std::printf("  [FAIL] %s\n", name); }
}

static const char* kBase = "http://127.0.0.1:18194";

int main() {
    const std::string secret = "unit-test-secret-at-least-32-chars";
    // ---- 认证工具：签名 Cookie / JWT ----
    auto signed_cookie = mw::auth::sign_cookie("user:42", secret);
    auto cookie_value = mw::auth::verify_cookie(signed_cookie, secret);
    check(cookie_value && *cookie_value == "user:42", "signed cookie roundtrip");
    check(!mw::auth::verify_cookie(signed_cookie + "x", secret), "signed cookie tamper rejected");

    mws::json::JsonValue claims = mws::json::JsonValue::make_object();
    claims["sub"] = std::string_view("alice");
    claims["role"] = std::string_view("admin");
    auto token = mw::auth::jwt_sign(claims, secret, std::chrono::hours{1});
    auto verified = mw::auth::jwt_verify(token, secret);
    check(verified && (*verified)["sub"].as_string("") == "alice", "JWT HS256 verify");
    check(!mw::auth::jwt_verify(token + "x", secret), "JWT tamper rejected");

    // ---- 服务端：指标 + Request ID + JWT 角色校验 ----
    Server srv;
    auto registry = mw::prometheus(srv);
    srv.use(mw::request_id());
    srv.use("/api", mw::auth::require_roles({"admin"}, secret));
    srv.get("/api/hello", [](const Req& req, Res& res) {
        res.text(std::string("id=") + mw::request_id_of(req));
    });

    std::thread th([&] { srv.run("127.0.0.1", 18194); });
    std::this_thread::sleep_for(std::chrono::milliseconds{300});

    // ---- Client 拦截器 ----
    Client cli(kBase);
    std::atomic<int> req_hits{0}, res_hits{0};
    cli.use([&](ClientRequest& r) {
        req_hits.fetch_add(1);
        r.headers["x-interceptor"] = "yes";
        return true;
    });
    cli.use([&](const ClientRequest&, ClientResponse& res) {
        if (res.status == 200) res_hits.fetch_add(1);
    });
    auto r = cli.get("/api/hello", {{"authorization", "Bearer " + token},
                                    {"x-request-id", "trace-42"}});
    check(r && r->status == 200, "JWT role middleware + client request");
    check(req_hits.load() >= 1 && res_hits.load() >= 1, "client interceptors invoked");
    check(r && r->header("x-request-id") == "trace-42", "request ID echoed");
    check(r && r->body.find("id=trace-42") != std::string::npos, "request ID in handler");

    auto forbidden = cli.get("/api/hello", {{"authorization", "Bearer invalid"}});
    check(forbidden && forbidden->status == 401, "invalid JWT rejected");

    // ---- Prometheus 指标 ----
    auto exposition = registry->exposition();
    check(exposition.find("mws_http_requests_total") != std::string::npos,
          "prometheus request counter");
    check(exposition.find("mws_http_request_duration_seconds_bucket") != std::string::npos,
          "prometheus latency histogram");
    check(exposition.find("mws_http_requests_in_flight") != std::string::npos,
          "prometheus in-flight gauge");
    check(registry->quantile("/api/hello", "GET", 0.5) >= 0, "latency quantile available");

    auto blocked = cli.get("/metrics");
    check(blocked && blocked->status == 200 &&
          blocked->body.find("mws_http_requests_total") != std::string::npos,
          "metrics endpoint exposed");

    // ---- 显式 no_timeout ----
    Client nt(kBase);
    nt.no_timeout();
    check(!nt.has_timeout(), "no_timeout disables timeout");

    srv.stop();
    th.join();

    // ---- 配置热更新 ----
    const std::string path = "mws_optimization_watch_test.toml";
    std::error_code file_ec;
    std::filesystem::remove(path, file_ec);
    {
        std::ofstream f(path);
        f << "port = 9001\n";
    }
    std::atomic<int> reloads{0};
    auto watcher = config::watch_file(path, [&](const config::Config&) {
        reloads.fetch_add(1);
    }, std::chrono::milliseconds{50}, std::chrono::milliseconds{20});
    check(watcher->current().get_int("port", 0) == 9001, "config initial load");
    std::this_thread::sleep_for(std::chrono::milliseconds{700});
    {
        std::ofstream f(path);
        f << "port = 9002\n";
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{700});
    check(watcher->poll(), "config watch detects change");
    check(watcher->current().get_int("port", 0) == 9002, "config reloaded value");
    check(reloads.load() == 1 && watcher->generation() == 1, "config reload callback + generation");
    std::filesystem::remove(path);

    // ---- P0: 拦截器改写 body 后，Content-Length 与实际发送一致 ----
    {
        Server body_srv;
        std::atomic<bool> body_ok{false};
        body_srv.post("/echo", [&](const Req& req, Res& res) {
            body_ok = (req.body() == "rewritten");
            res.text(req.body()).end_stream();
        });
        std::thread body_th([&] { body_srv.run("127.0.0.1", 18195); });
        std::this_thread::sleep_for(std::chrono::milliseconds{300});
        {
        Client body_cli("http://127.0.0.1:18195");
        body_cli.use([](ClientRequest& req) -> bool {
            req.body = "rewritten";
            req.headers["content-type"] = "text/plain";
            return true;
        });
        auto rewritten = body_cli.post("/echo", "original", "text/plain");
        check(rewritten && rewritten->body == "rewritten", "interceptor body rewrite is sent");
        }
        body_srv.stop();
        if (body_th.joinable()) body_th.join();
        check(body_ok.load(), "server received rewritten body");
    }

    // ---- P1: SHA256 分块 update 与一次性结果一致 ----
    {
        std::string data(100000, 'x');
        auto one = crypto::sha256(mw::auth::detail::bytes(data));
        crypto::detail::Sha256 h;
        for (size_t i = 0; i < data.size(); i += 137) {
            size_t n = std::min<size_t>(137, data.size() - i);
            h.update(mw::auth::detail::bytes(std::string_view(data.data() + i, n)));
        }
        check(one && *one == h.finish(), "chunked SHA256 matches one-shot");
    }

    // ---- P1: JWT typ 校验 / exp 保留 ----
    {
        auto jwt_claims = json::JsonValue::make_object();
        jwt_claims["exp"] = 4102444800.0;  // 2100-01-01
        auto jwt_token = mw::auth::jwt_sign(jwt_claims, "secret", std::chrono::hours{1});
        auto decoded = mw::auth::jwt_verify(jwt_token, "secret");
        check(decoded && (*decoded)["exp"].as_number() == 4102444800.0,
              "jwt_sign preserves caller exp");
    }

    std::printf("\n通过 %d，失败 %d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
