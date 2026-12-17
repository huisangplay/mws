// ===========================================================================
// 客户端增强功能测试
//
// 覆盖：
//   1. 重试：503 重试后成功
//   2. 重试：连接失败重试（全部失败）
//   3. 重试：不可重试的状态码（404 不重试）
//   4. 重试：非幂等方法不重试（POST）
//   5. 重试：自定义策略
//   6. Retry-After 解析
//   7. 代理：HTTP CONNECT 隧道
//   8. Cookie jar：自动存取
//   9. Unix domain socket
// ===========================================================================
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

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
            std::printf("  [FAIL] %s  (%s:%d)\n", msg, __FILE__, __LINE__); \
            std::fflush(stdout);                                            \
        }                                                                   \
    } while (0)

#define SECTION(name)                       \
    do {                                     \
        std::printf("== %s ==\n", name);    \
        std::fflush(stdout);                 \
    } while (0)

// ---- 观测状态 ----
static std::atomic<int> g_hits{0};        // /flaky 被打了多少次
static std::atomic<int> g_proxy_hits{0};  // 代理服务器被打了几次
static std::atomic<int> g_post_hits{0};   // /post 被打了多少次

// ---------------------------------------------------------------------------
// 测试服务器
// ---------------------------------------------------------------------------
static void setup_routes(Server& srv) {
    // 前 N 次返回 503，之后成功
    srv.get("/flaky", [](const Req&, Res& res) {
        int n = ++g_hits;
        if (n <= 2) {
            res.status(503);
            res.text("unavailable");
        } else {
            res.text("ok-after-" + std::to_string(n));
        }
    });

    // 404 —— 不该被重试
    srv.get("/missing", [](const Req&, Res& res) {
        res.status(404);
        res.text("not found");
    });

    // POST —— 非幂等，不该被自动重试
    srv.post("/post", [](const Req&, Res& res) {
        ++g_post_hits;
        res.status(503);
        res.text("unavailable");
    });

    // 带 Retry-After 的 429
    srv.get("/throttled", [](const Req&, Res& res) {
        res.header("retry-after", "1");
        res.status(429);
        res.text("slow down");
    });

    // 设置 cookie
    srv.get("/login", [](const Req&, Res& res) {
        res.cookie("sid", "abc123", {{"Path", "/"}});
        res.text("logged in");
    });

    // 需要 cookie 的接口
    srv.get("/me", [](const Req& req, Res& res) {
        auto c = req.cookie("sid");
        if (c.empty()) {
            res.status(401);
            res.text("no cookie");
        } else {
            res.text("hello " + std::string(c));
        }
    });

    // 普通接口
    srv.get("/ping", [](const Req&, Res& res) { res.text("pong"); });

    srv.post("/json-echo", [](const Req& req, Res& res) {
        auto dom = req.json_value();
        std::string text = dom ? dom->dump(-1) : "{}";
        bool is_json = req.header("content-type").find("application/json") != std::string_view::npos;
        mws::json::JsonValue out = mws::json::JsonValue::make_object();
        out.set("ok", is_json);
        out.set("body", text);
        res.json<mws::json::JsonValue>(out);
    });
    srv.get("/download-bin", [](const Req&, Res& res) {
        res.header("Content-Disposition", "attachment; filename=\"sample.txt\"");
        res.text("download-content");
    });
}

struct EchoRequest { std::string message; };
struct EchoResponse { bool ok; std::string body; };

// ---------------------------------------------------------------------------
// 注意：代理测试需要一个真正的 CONNECT 代理服务器，
//       uWS::App 没有暴露 connect()，所以放在单独的文件里（proxy_test）。
// ---------------------------------------------------------------------------

int main() {
    const int port = 18781;

    Server srv;
    setup_routes(srv);
    std::thread server([&] { srv.run("127.0.0.1", static_cast<uint16_t>(port)); });

    Client probe("http://127.0.0.1:" + std::to_string(port));
    for (int i = 0; i < 200; ++i) {
        auto r = probe.get("/ping");
        if (r) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // =====================================================================
    SECTION("1. 重试：503 重试后成功");
    {
        g_hits = 0;
        Client cli("http://127.0.0.1:" + std::to_string(port));
        cli.retry(3, std::chrono::milliseconds(10));
        auto r = cli.get("/flaky");
        CHECK(r.has_value(), "请求返回结果");
        if (r) {
            CHECK(r->status == 200, "最终状态码 200");
            CHECK(r->body == "ok-after-3", "重试后拿到成功响应");
        }
        CHECK(g_hits == 3, "一共请求了 3 次");
    }

    // =====================================================================
    SECTION("2. 重试：404 不重试");
    {
        Client cli("http://127.0.0.1:" + std::to_string(port));
        cli.retry(3, std::chrono::milliseconds(10));
        auto r = cli.get("/missing");
        CHECK(r.has_value(), "请求返回结果");
        if (r) {
            CHECK(r->status == 404, "状态码保持 404");
        }
    }

    // =====================================================================
    SECTION("3. 重试：POST（非幂等）不重试");
    {
        g_post_hits = 0;
        Client cli("http://127.0.0.1:" + std::to_string(port));
        cli.retry(3, std::chrono::milliseconds(10));
        auto r = cli.post("/post", "x", "text/plain");
        CHECK(r.has_value(), "请求返回结果");
        if (r) {
            CHECK(r->status == 503, "状态码 503");
        }
        CHECK(g_post_hits == 1, "只请求了 1 次（非幂等不重试）");
    }

    // =====================================================================
    SECTION("4. 重试：自定义策略");
    {
        g_post_hits = 0;
        Client cli("http://127.0.0.1:" + std::to_string(port));
        cli.retry_policy([](const std::string& method, int status, bool transport_error) {
            (void)transport_error;
            // 只在 POST + 503 时重试
            return (method == "POST" && status == 503) ? 2 : 0;
        });
        auto r = cli.post("/post", "x", "text/plain");
        CHECK(r.has_value(), "请求返回结果");
        if (r) {
            CHECK(r->status == 503, "状态码 503");
        }
        CHECK(g_post_hits == 3, "自定义策略下重试了 2 次（共 3 次请求）");
    }

    // =====================================================================
    SECTION("5. 重试：Retry-After");
    {
        Client cli("http://127.0.0.1:" + std::to_string(port));
        cli.retry(2, std::chrono::milliseconds(10));
        auto start = std::chrono::steady_clock::now();
        auto r = cli.get("/throttled");
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - start)
                           .count();
        CHECK(r.has_value(), "请求返回结果");
        if (r) {
            CHECK(r->status == 429, "状态码 429");
        }
        // Retry-After: 1 -> 至少等 1 秒
        CHECK(elapsed >= 1000, "遵守了 Retry-After（等待 >= 1s）");
        std::printf("     耗时 = %lldms\n", static_cast<long long>(elapsed));
    }

    // =====================================================================
    SECTION("6. 重试：连接失败");
    {
        // 连一个不存在的端口
        Client cli("http://127.0.0.1:1");
        cli.retry(2, std::chrono::milliseconds(10));
        auto r = cli.get("/ping");
        CHECK(!r.has_value(), "连接失败返回 nullopt");
    }

    // =====================================================================
    SECTION("7. Cookie jar：自动存取");
    {
        Client cli("http://127.0.0.1:" + std::to_string(port));
        cli.cookie_jar(true);

        auto r1 = cli.get("/login");
        CHECK(r1.has_value(), "登录请求成功");
        CHECK(cli.jar_cookie("sid") == "abc123", "cookie 已存进 jar");

        auto r2 = cli.get("/me");
        CHECK(r2.has_value(), "带 cookie 的请求成功");
        if (r2) {
            CHECK(r2->status == 200, "状态码 200（cookie 自动带上了）");
            CHECK(r2->body == "hello abc123", "服务端收到了 cookie");
        }
    }

    // =====================================================================
    SECTION("8. Cookie jar：关闭时不自动带");
    {
        Client cli("http://127.0.0.1:" + std::to_string(port));
        // 默认关闭
        auto r = cli.get("/me");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECK(r->status == 401, "没有 cookie -> 401");
        }
    }

    // =====================================================================
    SECTION("9. Retry-After 解析");
    {
        Client cli("http://127.0.0.1:" + std::to_string(port));
        // 通过响应头间接验证：/throttled 的响应带 retry-after: 1
        auto r = cli.get("/throttled");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            auto it = r->headers.find("retry-after");
            CHECK(it != r->headers.end(), "响应里有 retry-after 头");
            if (it != r->headers.end()) {
                CHECK(it->second == "1", "retry-after 值正确");
            }
        }
    }

    // =====================================================================
    SECTION("10. JSON 客户端/服务端便捷 API");
    {
        Client cli("http://127.0.0.1:" + std::to_string(port));
        auto res = cli.post_json_as<EchoRequest, EchoResponse>(
            "/json-echo", EchoRequest{"hello"});
        CHECK(res.has_value(), "post_json_as 返回响应");
        if (res) {
            CHECK(res->ok, "post_json 自动设置 JSON Content-Type");
            CHECK(res->body.find("hello") != std::string::npos,
                  "post_json_as 正确反序列化响应");
        }
    }

    // =====================================================================
    SECTION("11. 文件上传与下载便捷 API");
    {
        namespace fs = std::filesystem;
        fs::path dir = fs::temp_directory_path() / "mws_client_file_test";
        fs::create_directories(dir);
        fs::path upload = dir / "upload.txt";
        fs::path download = dir / "download.txt";
        { std::ofstream f(upload); f << "upload-content"; }

        Client cli("http://127.0.0.1:" + std::to_string(port));
        auto up = cli.post_file("/json-echo", upload.string(), "text/plain");
        CHECK(up.has_value(), "post_file 上传成功");

        std::string error;
        CHECK(cli.download("/download-bin", download.string(), &error), "download 成功");
        std::ifstream f(download, std::ios::binary);
        std::string text = mws::detail::read_file_text(f);
        f.close();
        CHECK(text == "download-content", "download 内容正确");
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    srv.stop();
    server.join();

    std::printf("\n通过 %d, 失败 %d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
