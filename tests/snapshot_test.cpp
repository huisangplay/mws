// ===========================================================================
// 请求元数据快照回归测试
//
// 背景（真实 bug）：
//   带 body 的请求（POST/PUT/PATCH）是「延迟响应」——
//   uWS 解析完请求头后，我们挂 onData 回调收 body，
//   body 收齐后才跑中间件链和 handler。
//
//   问题：那时 uWS 已经把请求头缓冲区回收/复用了，
//         req->getMethod() / req->getUrl() 拿到的是**空字符串**。
//         （表现出来：访问日志里 method/path 都是空的，
//           handler 里 req.path() 也拿不到东西。）
//
// 修复：在 dispatch 阶段（收 body 之前）把 method/path/query 拷进快照，
//       之后 Req 一律从快照读。
//
// 这个测试专门盯住这个行为，防止回归。
// ===========================================================================
#include "mws.hpp"
#include "mws_client.hpp"

#include <cstdio>
#include <string>
#include <thread>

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

static const uint16_t PORT = 18107;

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    Server srv;

    // 记录中间件看到的 method / path
    srv.use([](const Req& req, Res& res, const Next& next) {
        res.header("x-mw-method", std::string(req.method()));
        res.header("x-mw-path", std::string(req.path()));
        res.header("x-mw-query", std::string(req.raw_query()));
        next();
    }, order::HIGHEST);

    // GET：方法/路径
    srv.get("/hello", [](const Req& req, Res& res) {
        res.json(std::map<std::string, std::string>{
            {"method", std::string(req.method())},
            {"path", std::string(req.path())},
            {"query", std::string(req.raw_query())},
            {"q_name", std::string(req.query("name"))},
        });
    });

    // POST：带 body —— 这是关键场景（延迟响应）
    srv.post("/submit", [](const Req& req, Res& res, std::string body) {
        res.json(std::map<std::string, std::string>{
            {"method", std::string(req.method())},
            {"path", std::string(req.path())},
            {"query", std::string(req.raw_query())},
            {"body_len", std::to_string(body.size())},
            {"body", body},
        });
    });

    // PUT：另一个带 body 的方法
    srv.put("/replace", [](const Req& req, Res& res, std::string body) {
        res.json(std::map<std::string, std::string>{
            {"method", std::string(req.method())},
            {"path", std::string(req.path())},
            {"body", body},
        });
    });

    // PATCH
    srv.patch("/partial", [](const Req& req, Res& res, std::string body) {
        res.json(std::map<std::string, std::string>{
            {"method", std::string(req.method())},
            {"path", std::string(req.path())},
            {"body", body},
        });
    });

    // DELETE（无 body，但也是自定义动词路径）
    srv.del("/remove", [](const Req& req, Res& res) {
        res.json(std::map<std::string, std::string>{
            {"method", std::string(req.method())},
            {"path", std::string(req.path())},
        });
    });

    // 自定义方法 + body
    srv.method("REPORT", "/report", [](const Req& req, Res& res, std::string body) {
        res.json(std::map<std::string, std::string>{
            {"method", std::string(req.method())},
            {"path", std::string(req.path())},
            {"body", body},
        });
    });

    // 路由参数（延迟响应下也要有效）
    srv.get("/user/:id", [](const Req& req, Res& res) {
        res.text(std::string(req.param("id")));
    });

    std::thread th([&] { srv.run("127.0.0.1", PORT); });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    Client cli("http://127.0.0.1:" + std::to_string(PORT));

    std::printf("== GET ==\n");
    {
        auto r = cli.get("/hello?name=bob&x=1");
        check(r && r->status == 200, "GET status 200");
        if (r) {
            check(r->header("x-mw-method") == "GET", "mw sees GET",
                  r->header("x-mw-method"));
            check(r->header("x-mw-path") == "/hello", "mw sees path",
                  r->header("x-mw-path"));
            check(r->header("x-mw-query") == "name=bob&x=1", "mw sees query",
                  r->header("x-mw-query"));
            check(r->body.find("\"method\":\"GET\"") != std::string::npos,
                  "handler sees GET", r->body);
            check(r->body.find("\"path\":\"/hello\"") != std::string::npos,
                  "handler sees path", r->body);
            check(r->body.find("\"q_name\":\"bob\"") != std::string::npos,
                  "handler sees decoded query value", r->body);
        }
    }

    std::printf("== POST (带 body —— 关键场景) ==\n");
    {
        auto r = cli.post("/submit?tag=x", "hello body", "text/plain");
        check(r && r->status == 200, "POST status 200");
        if (r) {
            check(r->header("x-mw-method") == "POST",
                  "mw sees POST (不是空)", r->header("x-mw-method"));
            check(r->header("x-mw-path") == "/submit",
                  "mw sees path (不是空)", r->header("x-mw-path"));
            check(r->header("x-mw-query") == "tag=x",
                  "mw sees query (不是空)", r->header("x-mw-query"));
            check(r->body.find("\"method\":\"POST\"") != std::string::npos,
                  "handler sees POST", r->body);
            check(r->body.find("\"path\":\"/submit\"") != std::string::npos,
                  "handler sees path", r->body);
            check(r->body.find("\"body\":\"hello body\"") != std::string::npos,
                  "handler sees body", r->body);
        }
    }

    std::printf("== PUT ==\n");
    {
        auto r = cli.request("PUT", "/replace", "put body", {{"Content-Type", "text/plain"}});
        check(r && r->status == 200, "PUT status 200");
        if (r) {
            check(r->header("x-mw-method") == "PUT", "mw sees PUT",
                  r->header("x-mw-method"));
            check(r->header("x-mw-path") == "/replace", "mw sees path",
                  r->header("x-mw-path"));
            check(r->body.find("\"method\":\"PUT\"") != std::string::npos,
                  "handler sees PUT", r->body);
            check(r->body.find("\"body\":\"put body\"") != std::string::npos,
                  "handler sees body", r->body);
        }
    }

    std::printf("== PATCH ==\n");
    {
        auto r = cli.request("PATCH", "/partial", "patch body", {{"Content-Type", "text/plain"}});
        check(r && r->status == 200, "PATCH status 200");
        if (r) {
            check(r->header("x-mw-method") == "PATCH", "mw sees PATCH",
                  r->header("x-mw-method"));
            check(r->body.find("\"method\":\"PATCH\"") != std::string::npos,
                  "handler sees PATCH", r->body);
        }
    }

    std::printf("== DELETE ==\n");
    {
        auto r = cli.request("DELETE", "/remove", "", {});
        check(r && r->status == 200, "DELETE status 200");
        if (r) {
            check(r->header("x-mw-method") == "DELETE", "mw sees DELETE",
                  r->header("x-mw-method"));
            check(r->body.find("\"method\":\"DELETE\"") != std::string::npos,
                  "handler sees DELETE", r->body);
        }
    }

    std::printf("== 自定义方法 + body ==\n");
    {
        auto r = cli.request("REPORT", "/report", "report body", {{"Content-Type", "text/plain"}});
        check(r && r->status == 200, "REPORT status 200");
        if (r) {
            check(r->header("x-mw-method") == "REPORT", "mw sees REPORT",
                  r->header("x-mw-method"));
            check(r->header("x-mw-path") == "/report", "mw sees path",
                  r->header("x-mw-path"));
            check(r->body.find("\"method\":\"REPORT\"") != std::string::npos,
                  "handler sees REPORT", r->body);
            check(r->body.find("\"body\":\"report body\"") != std::string::npos,
                  "handler sees body", r->body);
        }
    }

    std::printf("== 路由参数（延迟响应下也要有效）==\n");
    {
        auto r = cli.get("/user/42");
        check(r && r->status == 200, "param route status 200");
        if (r) {
            check(r->body == "42", "param route value", r->body);
        }
    }

    srv.stop();
    th.join();

    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
