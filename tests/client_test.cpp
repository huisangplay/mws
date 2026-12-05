// ===========================================================================
// client_test.cpp —— HTTP 客户端测试
// ===========================================================================
#include "mws.hpp"
#include "mws_client.hpp"
#include "mws_compress.hpp"
#include "mws_middleware.hpp"

#include <cstdio>
#include <thread>
#include <vector>
#include <algorithm>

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

struct User {
    std::string name;
    int age = 0;
};

int main() {
    Server srv;

    srv.get("/hello", [](const Req&, Res& res) {
        res.text("world");
    });

    srv.get("/echo_hdr", [](const Req& req, Res& res) {
        res.text(req.header("x-test"));
    });

    srv.get("/query", [](const Req& req, Res& res) {
        res.text(req.query("k"));
    });

    srv.post("/echo", [](const Req&, Res& res, std::string body) {
        res.text(body);
    });

    srv.get("/status404", [](const Req&, Res& res) {
        res.status(404);
        res.text("nope");
    });

    srv.get("/redirect", [](const Req&, Res& res) {
        res.redirect("/hello");
    });

    srv.get("/redirect_abs", [](const Req&, Res& res) {
        res.header("Location", "http://127.0.0.1:18099/hello");
        res.status(302);
    });

    srv.get("/chunked", [](const Req&, Res& res) {
        res.write("part1-");
        res.write("part2-");
        res.end_stream();
    });

    srv.get("/big", [](const Req&, Res& res) {
        std::string big(500000, 'x');
        res.text(big);
    });

    srv.get("/gzip", [](const Req&, Res& res) {
        std::string big(10000, 'y');
        auto gz = mws::compress::gzip_compress(big);
        res.header("Content-Encoding", "gzip");
        res.type("application/octet-stream");
        res.write(gz);
        res.end_stream();
    });

    srv.get("/json", [](const Req&, Res& res) {
        res.json(User{"bob", 42});
    });

    srv.get("/auth_hdr", [](const Req& req, Res& res) {
        res.text(req.header("authorization"));
    });

    srv.get("/cookie", [](const Req& req, Res& res) {
        res.text(req.header("cookie"));
    });

    srv.get("/form", [](const Req& req, Res& res) {
        res.text(std::string(req.query("u")) + "|" + std::string(req.query("p")));
    });

    srv.post("/form", [](const Req&, Res& res, std::string body) {
        auto fields = mw::FormParser::parse_urlencoded(body);
        // unordered_map 遍历顺序不确定，这里按 key 排序输出
        std::vector<std::string> parts;
        for (auto& f : fields) {
            parts.push_back(f.first + "=" + f.second);
        }
        std::sort(parts.begin(), parts.end());
        std::string out;
        for (auto& p : parts) {
            if (!out.empty()) out += "|";
            out += p;
        }
        res.text(out);
    });

    srv.get("/slow", [](const Req&, Res& res) {
        // 注意：不要在 handler 里 sleep —— 那会阻塞整个事件循环。
        // 正确做法是 res.async()：把响应交给线程池，不占用事件循环。
        res.async([](Res& r) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            r.text("late");
        });
    });

    std::thread th([&] { srv.run("127.0.0.1", 18099); });
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    Client cli("http://127.0.0.1:18099");
    cli.timeout(std::chrono::milliseconds(5000));

    std::printf("\n=== HTTP Client 测试 ===\n");

    std::printf("[T1] before first get\n"); fflush(stdout);
    // 1. 基础 GET
    {
        auto res = cli.get("/hello");
        check(res.has_value(), "GET /hello 有响应");
        if (res) {
            check(res->status == 200, "GET /hello 状态码 200");
            check(res->body == "world", "GET /hello 响应体正确");
        }
    }

    // 2. 自定义 Header
    {
        std::printf("[T2] before\n"); fflush(stdout);
        auto res = cli.get("/echo_hdr", {{"X-Test", "abc123"}});
        std::printf("[T2] after\n"); fflush(stdout);
        check(res && res->body == "abc123", "GET 带自定义 Header");
    }

    // 3. Query 参数
    {
        auto res = cli.get("/query?k=v1");
        check(res && res->body == "v1", "GET 带 query 参数");
    }

    // 4. POST
    {
        auto res = cli.post("/echo", "hello-body", "text/plain");
        check(res && res->body == "hello-body", "POST 请求体回显");
    }

    // 5. 404
    {
        auto res = cli.get("/status404");
        check(res && res->status == 404, "404 状态码");
        check(res && !res->ok(), "404 非 ok()");
    }

    // 6. 重定向（相对）
    {
        auto res = cli.get("/redirect");
        check(res && res->status == 200, "跟随相对重定向");
        check(res && res->body == "world", "重定向后拿到正确 body");
    }

    // 7. 重定向（绝对 URL）
    {
        auto res = cli.get("/redirect_abs");
        if (!res || res->body != "world") {
            std::printf("   [diag] status=%d body=[%s]\n",
                        res ? res->status : -1,
                        res ? res->body.c_str() : "(null)");
            if (res) for (auto& [k, v] : res->headers)
                std::printf("   [diag] hdr %s = %s\n", k.c_str(), v.c_str());
        }
        check(res && res->body == "world", "跟随绝对 URL 重定向");
    }

    // 8. 不跟随重定向
    {
        Client c2("http://127.0.0.1:18099");
        c2.follow_redirects(0);
        auto res = c2.get("/redirect");
        check(res && res->status == 302, "禁用重定向跟随时返回 302");
    }

    // 9. chunked
    {
        auto res = cli.get("/chunked");
        check(res && res->body == "part1-part2-", "chunked 响应解码");
    }

    // 10. 大响应
    {
        auto res = cli.get("/big");
        if (!res || res->body.size() != 500000) {
            std::printf("   [diag] status=%d bodylen=%zu\n",
                        res ? res->status : -1, res ? res->body.size() : 0);
            if (res) for (auto& [k, v] : res->headers)
                std::printf("   [diag] hdr %s = %s\n", k.c_str(), v.c_str());
        }
        check(res && res->body.size() == 500000, "大响应体 (500KB)");
    }

    // 11. gzip 自动解压
    {
        auto res = cli.get("/gzip");
        check(res && res->body.size() == 10000, "gzip 自动解压");
        check(res && !res->body.empty() && res->body[0] == 'y', "gzip 解压内容正确");
    }

    // 12. JSON 反序列化
    {
        auto res = cli.get("/json");
        check(res.has_value(), "GET /json 有响应");
        if (res) {
            try {
                User u = res->parse_json<User>();
                check(u.name == "bob" && u.age == 42, "JSON 反射反序列化");
            } catch (const std::exception& e) {
                check(false, "JSON 反射反序列化", e.what());
            }
        }
    }

    // 13. get_json 便捷方法
    {
        auto u = cli.get_json<User>("/json");
        check(u.has_value(), "get_json 便捷方法");
        if (u) check(u->name == "bob", "get_json 内容正确");
    }

    // 14. Basic 认证
    {
        auto res = cli.get("/auth_hdr", {}, Client::basic("user", "pass"));
        check(res && res->body.starts_with("Basic "), "Basic 认证头");
    }

    // 15. Bearer 认证
    {
        auto res = cli.get("/auth_hdr", {}, Client::bearer("mytoken"));
        check(res && res->body == "Bearer mytoken", "Bearer 认证头");
    }

    // 16. default_header
    {
        Client c3("http://127.0.0.1:18099");
        c3.default_header("X-Test", "defhdr");
        auto res = c3.get("/echo_hdr");
        check(res && res->body == "defhdr", "default_header 生效");
    }

    // 17. POST form
    {
        auto res = cli.post_form("/form", {{"u", "bob"}, {"p", "pw"}});
        check(res && res->body == "p=pw|u=bob", "POST form urlencoded");
    }

    // 18. 多次请求
    {
        bool all_ok = true;
        for (int i = 0; i < 50; ++i) {
            auto res = cli.get("/hello");
            if (!res || res->body != "world") { all_ok = false; break; }
        }
        check(all_ok, "连续 50 次请求全部成功");
    }

    // 19. 连接失败
    {
        Client bad("http://127.0.0.1:1");
        bad.timeout(std::chrono::milliseconds(2000));
        auto res = bad.get("/x");
        check(!res.has_value(), "连接失败返回 nullopt");
    }

    // 20. 响应头访问
    {
        auto res = cli.get("/hello");
        check(res && res->has_header("content-type"), "响应头存在 content-type");
    }

    // 21. 超时
    {
        Client c4("http://127.0.0.1:18099");
        c4.timeout(std::chrono::milliseconds(400));
        auto res = c4.get("/slow");
        check(!res.has_value(), "超时返回 nullopt");
    }

    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);

    srv.stop();
    th.join();
    return g_fail == 0 ? 0 : 1;
}
