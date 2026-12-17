// ===========================================================================
// tests/release/smoke_test.cpp —— 发布产物冒烟测试
//
// 这个测试**不链接**源码树里的 mws 库，而是只对着
// build/release/ 里的产物编译：
//
//   include/mws.hpp    服务端 + 客户端（合并成一个的单头文件）
//   lib/libmws.a       单静态库
//
// 目的：保证「单头文件 + 单静态库」这个发布形态**真的能用**，
//       而不是只是「能生成」。
//
// 由 tools/release.cmake 在生成产物之后自动跑一遍。
// ===========================================================================

#include "mws.hpp"

#include <chrono>
#include <cstdio>
#include <map>
#include <string>
#include <thread>

static int g_fail = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::printf("FAIL: %s  (%s:%d)\n", (msg), __FILE__, __LINE__);     \
            ++g_fail;                                                         \
            return;                                                           \
        }                                                                     \
    } while (0)

namespace {

// ---------------------------------------------------------------------------
// 1. 纯逻辑功能（不联网）
// ---------------------------------------------------------------------------
void test_logic() {
    // ---- JSON 往返 ----
    {
        std::string s = mws::detail::to_json(std::map<std::string, int>{{"n", 42}});
        CHECK(s.find("42") != std::string::npos, "to_json");

        auto m = mws::detail::from_json<std::map<std::string, int>>(R"({"n":42})");
        CHECK(m.at("n") == 42, "from_json");
    }

    // ---- 严格 JSON：畸形输入必须被拒 ----
    {
        bool threw = false;
        try {
            mws::detail::from_json<int>("1.2.3");
        } catch (...) {
            threw = true;
        }
        CHECK(threw, "strict json should reject 1.2.3");
    }

    // ---- URL 编解码 ----
    CHECK(mws::url::decode("a%20b") == "a b", "url decode");
    CHECK(mws::url::encode("a b") == "a%20b", "url encode");

    // ---- 客户端类型确实在同一个头文件里 ----
    // （服务端 + 客户端合并的核心验收点）
    {
        mws::Client c("http://127.0.0.1:1");   // 只构造，不发请求
        (void)c;
    }

    std::puts("PASS: 单头文件逻辑功能");
}

// ---------------------------------------------------------------------------
// 2. 服务端 + 客户端端到端
// ---------------------------------------------------------------------------
void test_end_to_end() {
    constexpr uint16_t kPort = 18099;

    mws::Server srv;
    srv.get("/ping", [](const mws::Req&, mws::Res& res) {
        res.header("X-Test", "1");
        res.json_raw(R"({"pong":1})");
    });

    // 带约束的路由：整数类型 + 长度 1..3
    srv.get("/u/:id<int,min=1,max=3>", [](const mws::Req& req, mws::Res& res) {
        res.text(std::string("u:") + std::string(req.param("id")));
    });

    // ---- 统一响应格式：Result<T> handler ----
    //
    // 成功 -> {"ok":true,"data":{...}}
    // 失败 -> {"ok":false,"error":{"code":...,"message":...,"status":...}}
    srv.get("/r/ok", [](const mws::Req&) -> mws::Result<int> {
        return 42;
    });
    srv.get("/r/err", [](const mws::Req&) -> mws::Result<int> {
        return mws::Err::not_found("THING_NOT_FOUND", "找不到");
    });

    // ---- 统一响应格式：res.success() ----
    srv.get("/r/success", [](const mws::Req&, mws::Res& res) {
        res.success(7);
    });

    std::thread t([&] { srv.run("127.0.0.1", kPort); });
    std::this_thread::sleep_for(std::chrono::milliseconds(700));

    auto bail = [&](const char* msg) {
        std::printf("FAIL: %s\n", msg);
        ++g_fail;
        srv.stop();
        t.join();
    };

    {
        mws::Client c("http://127.0.0.1:18099");

        // ---- 基本 GET ----
        auto resp = c.get("/ping");
        if (!resp) { bail("client GET (no response)"); return; }
        CHECK(resp->status == 200, "status should be 200");
        CHECK(resp->body.find("pong") != std::string::npos, "body should contain pong");
        CHECK(resp->header("x-test") == "1", "response header x-test");
        std::printf("status=%d body=%s\n", resp->status, resp->body.c_str());

        // ---- 路由约束 ----
        //   /u/2    -> 整数，长度 1，在 [1,3] 内 -> 命中
        //   /u/9999 -> 长度 4 > max=3         -> 不命中
        //   /u/abc  -> 不是整数               -> 不命中
        auto ok = c.get("/u/2");
        if (!ok || ok->status != 200) { bail("route /u/2 should match"); return; }

        auto toolong = c.get("/u/9999");
        if (toolong && toolong->status == 200) {
            bail("route /u/9999 should NOT match (len > max)");
            return;
        }

        auto notint = c.get("/u/abc");
        if (notint && notint->status == 200) {
            bail("route /u/abc should NOT match (not int)");
            return;
        }
        std::puts("PASS: 路由约束");

        // ---- 统一响应格式 ----
        auto rok = c.get("/r/ok");
        if (!rok) { bail("GET /r/ok (no response)"); return; }
        CHECK(rok->status == 200, "Result ok -> 200");
        CHECK(rok->body.find("\"ok\":true") != std::string::npos ||
                  rok->body.find("\"ok\": true") != std::string::npos,
              "Result ok -> ok:true");
        CHECK(rok->body.find("42") != std::string::npos, "Result ok -> data");

        auto rerr = c.get("/r/err");
        if (!rerr) { bail("GET /r/err (no response)"); return; }
        CHECK(rerr->status == 404, "Result err -> 404");
        CHECK(rerr->body.find("THING_NOT_FOUND") != std::string::npos,
              "Result err -> error code");
        CHECK(rerr->envelope_code() == "THING_NOT_FOUND",
              "envelope_code() 客户端辅助方法");
        CHECK(rerr->envelope_message() == "找不到",
              "envelope_message() 客户端辅助方法");
        CHECK(rerr->failed(), "failed() 客户端辅助方法");

        auto rsucc = c.get("/r/success");
        if (!rsucc) { bail("GET /r/success (no response)"); return; }
        CHECK(rsucc->status == 200, "res.success -> 200");
        CHECK(rsucc->body.find("\"ok\":true") != std::string::npos ||
                  rsucc->body.find("\"ok\": true") != std::string::npos,
              "res.success -> ok:true");
        std::puts("PASS: 统一响应格式");
    }

    srv.stop();
    t.join();
    std::puts("PASS: 端到端");
}

}  // namespace

int main() {
    test_logic();
    test_end_to_end();

    if (g_fail) {
        std::printf("\n发布产物冒烟测试失败（%d 项）\n", g_fail);
        return 1;
    }
    std::puts("\n发布产物冒烟测试全部通过");
    return 0;
}
