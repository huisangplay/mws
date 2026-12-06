// ===========================================================================
// 统一响应格式 + Result<T> 测试
//
// 覆盖：
//   1. Envelope 格式
//        成功: {"ok":true,"data":<业务数据>}
//        失败: {"ok":false,"error":{"code":...,"message":...,"status":...}}
//
//   2. Result<T> handler
//        成功 -> 成功 envelope
//        失败 -> 错误 envelope（状态码来自 ApiError）
//
//   3. Result<void> 中间件
//        返回 Err -> 框架统一写错误响应，且不执行后续 handler
//
//   4. 校验错误（details 数组，不再双重编码）
//
//   5. 框架级错误路径（404 / 400 约束失败）也是统一格式
// ===========================================================================
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "mws.hpp"
#include "mws_client.hpp"
#include "mws_validate.hpp"

using namespace mws;

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (cond) {                                                         \
            ++g_pass;                                                       \
        } else {                                                            \
            ++g_fail;                                                       \
            std::printf("  [FAIL] %s  (%s:%d)\n", std::string(msg).c_str(), __FILE__, __LINE__); \
            std::fflush(stdout);                                            \
        }                                                                   \
    } while (0)

#define SECTION(name)                    \
    do {                                  \
        std::printf("== %s ==\n", name); \
        std::fflush(stdout);              \
    } while (0)

// ===========================================================================
// 测试用的数据结构（能被反射序列化）
// ===========================================================================
struct User {
    int id = 0;
    std::string name;
    std::string email;
};

// ===========================================================================
// 路由注册
// ===========================================================================
static std::atomic<int> g_mw_called{0};
static std::atomic<int> g_handler_called{0};

static void setup_routes(Server& srv) {
    // ---- 传统模式（void 返回）----
    srv.get("/legacy", [](const Req&, Res& res) {
        res.json(User{1, "alice", "a@example.com"});
    });

    // ---- Result<User>：成功 ----
    srv.get("/ok", [](const Req&) -> Result<User> {
        return User{42, "bob", "bob@example.com"};
    });

    // ---- Result<User>：失败 ----
    srv.get("/notfound", [](const Req&) -> Result<User> {
        return Err::not_found("USER_NOT_FOUND", "用户不存在");
    });

    // ---- Result<User>：失败（自定义状态码 + 错误码）----
    srv.get("/conflict", [](const Req&) -> Result<User> {
        return Err::conflict("EMAIL_TAKEN", "邮箱已被占用");
    });

    // ---- Result<void>：自己写响应 ----
    srv.get("/void_ok", [](const Req&, Res& res) -> Result<void> {
        res.text("done");
        return {};
    });

    // ---- Result<void>：失败 ----
    srv.get("/void_err", [](const Req&) -> Result<void> {
        return Err::forbidden("NO_PERM", "没有权限");
    });

    // ---- 回归：handler 自己写了响应 + 返回 Result ----
    //
    // ⚠️ 这是**双写**场景：
    //    handler 签名带 Res，说明它可能自己写响应。
    //    如果它写了，框架就不能再写一次 ——
    //    否则 uWS 会在「已发出的响应上再 end()」，直接崩。
    //
    //    框架必须先检查 res.responded()。
    srv.get("/double_write", [](const Req&, Res& res) -> Result<int> {
        res.text("handler-wrote-this");
        return 42;   // <- 框架不能把这个 42 再写出去
    });

    // ---- 回归：handler 自己写了响应 + 返回失败的 Result ----
    //
    //    同样不能写错误响应（响应已经发出去了）。
    srv.get("/double_write_err", [](const Req&, Res& res) -> Result<int> {
        res.text("handler-wrote-this");
        return Err::not_found("X", "不该被写到响应里");
    });

    // ---- 回归：handler 写了响应之后又抛异常 ----
    //
    //    框架默认会写 500 错误响应 ——
    //    但响应已经发出去了，再写就是 double end（uWS 会崩）。
    //
    //    注意：这里**不注册** on_error，因为 on_error 是用户的责任，
    //    用户自己写的错误处理也要自己判断「响应是否已发」。
    srv.get("/throw_after_write", [](const Req&, Res& res) {
        res.text("partial");
        throw std::runtime_error("boom after write");
    });

    // ---- 带 body 的 Result handler ----
    srv.post("/echo", [](const Req&, Res&, std::string body) -> Result<User> {
        if (body.empty()) {
            return Err::bad_request("EMPTY_BODY", "请求体不能为空");
        }
        return User{static_cast<int>(body.size()), body, "x@example.com"};
    });

    // ---- 校验失败（details 数组）----
    srv.get("/validated", [](const Req& req, Res& res) {
        auto v = validate(req)
                     .query("page", req_i().min(1))
                     .query("size", req_i().min(1).max(100));
        if (!v.ok()) {
            res.fail(v.to_api_error());
            return;
        }
        res.text("valid");
    });

    // ---- Result 中间件：拦截（只对 /protected 生效）----
    //
    // ⚠️ 用前缀限定，不然会拦掉所有路由。
    srv.use("/protected", [](const Req& req, Res& res, const Next& next) -> Result<void> {
        ++g_mw_called;
        if (req.query("token") != "secret") {
            return Err::unauthorized("AUTH_REQUIRED", "需要 token");
        }
        next();
        return {};
    });

    // ---- 被中间件拦截的路由 ----
    srv.get("/protected", [](const Req&) -> Result<User> {
        ++g_handler_called;
        return User{7, "carol", "c@example.com"};
    });

    // ---- 自定义方法 + Result ----
    srv.method("PURGE", "/cache", [](const Req&) -> Result<User> {
        return Err::not_found("CACHE_MISS", "缓存不存在");
    });
}

// ===========================================================================
// 主测试
// ===========================================================================
static void run_tests(Client& cli) {
    SECTION("传统模式（void 返回）");
    {
        auto r = cli.get("/legacy");
        CHECK(r.has_value(), "legacy 请求成功");
        if (r) {
            CHECK(r->status == 200, "legacy 状态码 200");
            // res.json(User{...}) 不走 envelope（用户显式调 res.json）
            CHECK(r->body.find("\"id\":1") != std::string::npos ||
                      r->body.find("\"id\": 1") != std::string::npos,
                  "legacy body 含 id");
            CHECK(r->body.find("alice") != std::string::npos, "legacy body 含 name");
        }
    }

    SECTION("Result<User> 成功");
    {
        auto r = cli.get("/ok");
        CHECK(r.has_value(), "ok 请求成功");
        if (r) {
            const std::string& b = r->body;
            CHECK(r->status == 200, "ok 状态码 200");
            CHECK(b.find("\"ok\":true") != std::string::npos ||
                      b.find("\"ok\": true") != std::string::npos,
                  "ok 含 ok:true");
            CHECK(b.find("\"data\"") != std::string::npos, "ok 含 data 字段");
            CHECK(b.find("42") != std::string::npos, "ok data 里含 id");
            CHECK(b.find("bob") != std::string::npos, "ok data 里含 name");
        }
    }

    SECTION("Result<User> 失败（404）");
    {
        auto r = cli.get("/notfound");
        CHECK(r.has_value(), "notfound 请求成功");
        if (r) {
            const std::string& b = r->body;
            CHECK(r->status == 404, "notfound 状态码 404");
            CHECK(b.find("\"ok\":false") != std::string::npos ||
                      b.find("\"ok\": false") != std::string::npos,
                  "notfound 含 ok:false");
            CHECK(b.find("\"error\"") != std::string::npos, "notfound 含 error");
            CHECK(b.find("USER_NOT_FOUND") != std::string::npos, "notfound 含错误码");
            CHECK(b.find("用户不存在") != std::string::npos, "notfound 含消息");
            CHECK(b.find("404") != std::string::npos, "notfound 含 status");
        }
    }

    SECTION("Result<User> 失败（409）");
    {
        auto r = cli.get("/conflict");
        CHECK(r.has_value(), "conflict 请求成功");
        if (r) {
            const std::string& b = r->body;
            CHECK(r->status == 409, "conflict 状态码 409");
            CHECK(b.find("EMAIL_TAKEN") != std::string::npos, "conflict 含错误码");
            CHECK(b.find("409") != std::string::npos, "conflict 含 status");
        }
    }

    SECTION("Result<void> 成功");
    {
        auto r = cli.get("/void_ok");
        CHECK(r.has_value(), "void_ok 请求成功");
        if (r) {
            CHECK(r->status == 200, "void_ok 状态码 200");
            CHECK(r->body.find("done") != std::string::npos, "void_ok body");
        }
    }

    SECTION("Result<void> 失败（403）");
    {
        auto r = cli.get("/void_err");
        CHECK(r.has_value(), "void_err 请求成功");
        if (r) {
            const std::string& b = r->body;
            CHECK(r->status == 403, "void_err 状态码 403");
            CHECK(b.find("\"ok\":false") != std::string::npos ||
                      b.find("\"ok\": false") != std::string::npos,
                  "void_err ok:false");
            CHECK(b.find("NO_PERM") != std::string::npos, "void_err 含错误码");
        }
    }

    SECTION("回归：handler 自己写了响应，框架不能再写");
    {
        // 成功返回 —— 框架不能把 42 写出去（会覆盖 handler 的 body）
        auto r = cli.get("/double_write");
        CHECK(r.has_value(), "double_write 请求成功");
        if (r) {
            CHECK(r->status == 200, "double_write 状态码 200");
            CHECK(r->body.find("handler-wrote-this") != std::string::npos,
                  "double_write body 是 handler 写的");
            CHECK(r->body.find("42") == std::string::npos,
                  "double_write body 不含 Result 的值（没被覆盖）");
        }

        // 失败返回 —— 框架不能写错误响应（响应已经发出去了）
        auto r2 = cli.get("/double_write_err");
        CHECK(r2.has_value(), "double_write_err 请求成功");
        if (r2) {
            CHECK(r2->status == 200, "double_write_err 状态码 200（不是 404）");
            CHECK(r2->body.find("handler-wrote-this") != std::string::npos,
                  "double_write_err body 是 handler 写的");
            CHECK(r2->body.find("\"ok\":false") == std::string::npos &&
                      r2->body.find("\"ok\": false") == std::string::npos,
                  "double_write_err 没有被写上错误 envelope");
        }
    }

    SECTION("回归：写了响应之后抛异常，不能再写 500");
    {
        // handler 写了 "partial" 之后抛异常。
        // 框架默认会写 500 —— 但响应已经发出去了，
        // 再写就是 double end（uWS 会崩，连接直接断）。
        //
        // 期望：客户端能拿到完整的 "partial" 响应，连接不崩。
        auto r = cli.get("/throw_after_write");
        CHECK(r.has_value(), "throw_after_write 请求成功（没崩）");
        if (r) {
            CHECK(r->status == 200, "throw_after_write 状态码 200（不是 500）");
            CHECK(r->body.find("partial") != std::string::npos,
                  "throw_after_write body 是 handler 写的内容");
            CHECK(r->body.find("boom after write") == std::string::npos,
                  "throw_after_write 没有被写上 500 错误");
        }
    }

    SECTION("Result 中间件拦截");
    {
        g_mw_called = 0;
        g_handler_called = 0;

        auto r = cli.get("/protected");
        CHECK(r.has_value(), "拦截请求成功");
        if (r) {
            const std::string& b = r->body;
            CHECK(r->status == 401, "拦截时状态码 401");
            CHECK(b.find("AUTH_REQUIRED") != std::string::npos, "拦截含错误码");
            CHECK(g_mw_called.load() == 1, "中间件执行了");
            CHECK(g_handler_called.load() == 0, "handler **没有**执行（被拦截）");
        }

        // 带正确 token -> 应该放行
        auto r2 = cli.get("/protected?token=secret");
        CHECK(r2.has_value(), "放行请求成功");
        if (r2) {
            const std::string& b = r2->body;
            CHECK(r2->status == 200, "放行时状态码 200");
            CHECK(b.find("carol") != std::string::npos, "放行时返回了数据");
            CHECK(g_handler_called.load() == 1, "handler 执行了");
        }
    }

    SECTION("校验错误（details 数组，无双重编码）");
    {
        auto r = cli.get("/validated?page=0&size=999");
        CHECK(r.has_value(), "校验请求成功");
        if (r) {
            const std::string& b = r->body;
            CHECK(r->status == 422, "校验失败状态码 422");
            CHECK(b.find("VALIDATION_FAILED") != std::string::npos, "校验含错误码");
            CHECK(b.find("\"details\"") != std::string::npos, "校验含 details");
            CHECK(b.find("query.page") != std::string::npos, "details 含字段名");
            // ⚠️ 关键：details 必须是**真的数组**（"[{" 开头），
            //    而不是被转义成字符串（"\"details\":\"[{"）。
            size_t p = b.find("\"details\"");
            CHECK(p != std::string::npos, "details 字段存在");
            if (p != std::string::npos) {
                size_t colon = b.find(':', p);
                CHECK(colon != std::string::npos && colon + 1 < b.size() &&
                          b[colon + 1] == '[',
                      "details 是数组不是被转义的字符串（无双重编码）");
            }
        }
    }

    SECTION("框架级 404 也是统一格式");
    {
        auto r = cli.get("/no_such_route_at_all");
        CHECK(r.has_value(), "未知路由请求成功");
        if (r) {
            const std::string& b = r->body;
            CHECK(r->status == 404, "未知路由 404");
            CHECK(b.find("\"ok\":false") != std::string::npos ||
                      b.find("\"ok\": false") != std::string::npos,
                  "404 含 ok:false");
            CHECK(b.find("ROUTE_NOT_FOUND") != std::string::npos, "404 含错误码");
        }
    }

    SECTION("带 body 的 Result handler");
    {
        auto r = cli.post("/echo", "hello");
        CHECK(r.has_value(), "echo 请求成功");
        if (r) {
            const std::string& b = r->body;
            CHECK(r->status == 200, "echo 状态码 200");
            CHECK(b.find("\"ok\":true") != std::string::npos ||
                      b.find("\"ok\": true") != std::string::npos,
                  "echo 含 ok:true");
            CHECK(b.find("hello") != std::string::npos, "echo 回显了 body");
        }
    }

    // -----------------------------------------------------------------------
    // 客户端 envelope 辅助方法
    // -----------------------------------------------------------------------
    SECTION("客户端 envelope_data<T>()");
    {
        auto r = cli.get("/ok");
        CHECK(r.has_value(), "ok 请求成功");
        if (r) {
            auto u = r->envelope_data<User>();
            CHECK(u.has_value(), "envelope_data 解析成功");
            if (u) {
                CHECK(u->id == 42, "envelope_data id 正确");
                CHECK(u->name == "bob", "envelope_data name 正确");
            }
            CHECK(!r->failed(), "成功响应 failed() == false");
            CHECK(r->envelope_message().empty(), "成功响应 message 为空");
            CHECK(r->envelope_code().empty(), "成功响应 code 为空");
        }
    }

    SECTION("客户端 envelope_message() / envelope_code()");
    {
        auto r = cli.get("/notfound");
        CHECK(r.has_value(), "notfound 请求成功");
        if (r) {
            CHECK(r->failed(), "失败响应 failed() == true");
            CHECK(r->envelope_code() == "USER_NOT_FOUND",
                  "envelope_code 正确");
            CHECK(r->envelope_message() == "用户不存在",
                  "envelope_message 正确");
            // 失败时 envelope_data 必须返回 nullopt
            CHECK(!r->envelope_data<User>().has_value(),
                  "失败时 envelope_data 为空");
        }
    }

    SECTION("客户端 envelope 对非 envelope 响应是安全的");
    {
        // 纯文本响应 -> 不该崩，全部返回空/false
        ClientResponse plain;
        plain.status = 200;
        plain.body = "hello";
        CHECK(!plain.failed(), "纯文本 failed() == false");
        CHECK(plain.envelope_message().empty(), "纯文本 message 为空");
        CHECK(plain.envelope_code().empty(), "纯文本 code 为空");
        CHECK(!plain.envelope_data<User>().has_value(), "纯文本 data 为空");

        // 空 body
        ClientResponse empty;
        empty.status = 204;
        CHECK(!empty.failed(), "空 body failed() == false");
        CHECK(empty.envelope_message().empty(), "空 body message 为空");

        // 非法 JSON
        ClientResponse broken;
        broken.status = 500;
        broken.body = "{not json";
        CHECK(!broken.failed(), "非法 JSON failed() == false");
        CHECK(broken.envelope_message().empty(), "非法 JSON message 为空");
    }
}

// ===========================================================================
// main
// ===========================================================================
int main(int argc, char** argv) {
    int port = 18399;
    if (argc > 1) port = std::atoi(argv[1]);

    Server srv;
    setup_routes(srv);

    std::thread th([&] { srv.run("127.0.0.1", static_cast<uint16_t>(port)); });

    std::string base = "http://127.0.0.1:" + std::to_string(port);
    Client cli(base);
    for (int i = 0; i < 200; ++i) {
        auto r = cli.get("/legacy");
        if (r) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    run_tests(cli);

    srv.stop();
    if (th.joinable()) th.join();

    std::printf("\n通过 %d，失败 %d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
