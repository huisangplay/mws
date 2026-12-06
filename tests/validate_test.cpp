// ===========================================================================
// 请求校验 DSL 测试
//
// 覆盖：
//   1. query 参数校验（必填 / 范围 / 类型）
//   2. param 校验
//   3. header 校验
//   4. body JSON 字段校验
//   5. 可选字段 + 默认值
//   6. 多错误一次性收集
//   7. 正则 / 邮箱 / UUID / 枚举
//   8. trim
//   9. 取值 API（get_int / get_bool / get_double）
// ===========================================================================
#include <cstdio>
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
            std::printf("  [FAIL] %s  (%s:%d)\n", msg, __FILE__, __LINE__); \
            std::fflush(stdout);                                            \
        }                                                                   \
    } while (0)

#define SECTION(name)                    \
    do {                                  \
        std::printf("== %s ==\n", name); \
        std::fflush(stdout);              \
    } while (0)

static void setup_routes(Server& srv) {
    // ---- query 校验 ----
    srv.get("/q", [](const Req& req, Res& res) {
        auto v = validate(req)
                     .query("page", req_i().min(1).max(100))
                     .query("keyword", req_s().required().len(1, 64))
                     .run();
        if (!v.ok()) {
            res.status(400).json_raw(v.error_json()).end_stream();
            return;
        }
        auto page = v.get_int("query.page");
        res.text("page=" + std::to_string(page.value_or(-1)) +
                  " kw=" + v.get("query.keyword"))
            .end_stream();
    });

    // ---- 可选 + 默认值 ----
    srv.get("/opt", [](const Req& req, Res& res) {
        auto v = validate(req)
                     .query("size", req_i().optional().default_value("20").min(1).max(100))
                     .query("flag", req_b().optional())
                     .run();
        if (!v.ok()) {
            res.status(400).json_raw(v.error_json()).end_stream();
            return;
        }
        res.text("size=" + v.get("query.size") + " flag=" +
                  (v.has("query.flag") ? v.get("query.flag") : "none"))
            .end_stream();
    });

    // ---- 多错误收集 ----
    srv.get("/multi", [](const Req& req, Res& res) {
        auto v = validate(req)
                     .query("a", req_i().min(10))
                     .query("b", req_s().len(5, 10))
                     .query("c", req_i().required())
                     .run();
        res.status(400).json_raw(v.error_json()).end_stream();
    });

    // ---- param 校验 ----
    srv.get("/p/:id", [](const Req& req, Res& res) {
        auto v = validate(req).param("id", req_i().min(1).max(1000)).run();
        if (!v.ok()) {
            res.status(400).json_raw(v.error_json()).end_stream();
            return;
        }
        res.text("id=" + std::to_string(v.get_int("param.id").value_or(-1)))
            .end_stream();
    });

    // ---- header 校验 ----
    srv.get("/h", [](const Req& req, Res& res) {
        auto v = validate(req)
                     .header("x-api-key", req_s().required().len(8, 64))
                     .run();
        if (!v.ok()) {
            res.status(400).json_raw(v.error_json()).end_stream();
            return;
        }
        res.text("key=" + v.get("header.x-api-key")).end_stream();
    });

    // ---- body 校验 ----
    srv.post("/b", [](const Req& req, Res& res, std::string body) {
        auto v = validate(req, body)
                     .body("name", req_s().required().len(1, 32))
                     .body("age", req_i().min(0).max(150))
                     .body("email", req_s().required().email())
                     .body("active", req_b().optional())
                     .run();
        if (!v.ok()) {
            res.status(400).json_raw(v.error_json()).end_stream();
            return;
        }
        res.text("name=" + v.get("body.name") + " age=" +
                  std::to_string(v.get_int("body.age").value_or(-1)))
            .end_stream();
    });

    // ---- 正则 / UUID / 枚举 ----
    srv.get("/fmt", [](const Req& req, Res& res) {
        auto v = validate(req)
                     .query("code", req_s().regex("^[A-Z]{3}-[0-9]{4}$"))
                     .query("uid", req_s().uuid())
                     .query("mode", req_s().one_of("fast", "slow", "auto"))
                     .run();
        if (!v.ok()) {
            res.status(400).json_raw(v.error_json()).end_stream();
            return;
        }
        res.text("ok").end_stream();
    });

    // ---- trim ----
    srv.get("/trim", [](const Req& req, Res& res) {
        auto v = validate(req).query("name", req_s().trim().len(3, 10)).run();
        if (!v.ok()) {
            res.status(400).json_raw(v.error_json()).end_stream();
            return;
        }
        res.text("[" + v.get("query.name") + "]").end_stream();
    });

    // ---- 自定义错误信息 ----
    srv.get("/msg", [](const Req& req, Res& res) {
        auto v = validate(req)
                     .query("code", req_s().required().message("验证码不能为空"))
                     .run();
        res.status(400).json_raw(v.error_json()).end_stream();
    });

    // ---- 浮点 ----
    srv.get("/f", [](const Req& req, Res& res) {
        auto v = validate(req).query("ratio", req_d().min(0.0).max(1.0)).run();
        if (!v.ok()) {
            res.status(400).json_raw(v.error_json()).end_stream();
            return;
        }
        res.text("ratio=" + v.get("query.ratio")).end_stream();
    });
}

int main(int argc, char** argv) {
    int port = 18261;
    if (argc > 1) port = atoi(argv[1]);

    Server srv;
    setup_routes(srv);

    std::thread server([&] { srv.run("127.0.0.1", static_cast<uint16_t>(port)); });

    std::string base = "http://127.0.0.1:" + std::to_string(port);
    Client cli(base);
    for (int i = 0; i < 200; ++i) {
        auto r = cli.get("/opt");
        if (r) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // =====================================================================
    SECTION("1. query 校验");
    {
        auto r = cli.get("/q?page=2&keyword=hello");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(r->body == "page=2 kw=hello", "取值正确");
        }

        // page 缺失
        auto r2 = cli.get("/q?keyword=hello");
        CHECK(r2.has_value() && r2->status == 400, "缺少 page -> 400");
        if (r2) {
            CHECK(r2->body.find("query.page") != std::string::npos,
                  "错误里提到 query.page");
            std::printf("     %s\n", r2->body.c_str());
        }

        // page 超范围
        auto r3 = cli.get("/q?page=999&keyword=hi");
        CHECK(r3.has_value() && r3->status == 400, "page 超范围 -> 400");

        // page 不是整数
        auto r4 = cli.get("/q?page=abc&keyword=hi");
        CHECK(r4.has_value() && r4->status == 400, "page 非整数 -> 400");
        if (r4) {
            CHECK(r4->body.find("整数") != std::string::npos, "提示是整数");
        }
    }

    // =====================================================================
    SECTION("2. 可选 + 默认值");
    {
        auto r = cli.get("/opt");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECK(r->body == "size=20 flag=none", "默认值生效");
        }
        auto r2 = cli.get("/opt?size=50&flag=true");
        CHECK(r2.has_value() && r2->body == "size=50 flag=true", "显式值生效");
    }

    // =====================================================================
    SECTION("3. 多错误一次性收集");
    {
        auto r = cli.get("/multi?a=1&b=xx");
        CHECK(r.has_value() && r->status == 400, "返回 400");
        if (r) {
            std::printf("     %s\n", r->body.c_str());
            // 应该有 3 个错误（a 范围、b 长度、c 缺失）
            size_t cnt = 0;
            for (char c : r->body) if (c == '{') ++cnt;
            CHECK(cnt == 3, "收集了 3 个错误");
            CHECK(r->body.find("query.a") != std::string::npos, "含 query.a");
            CHECK(r->body.find("query.b") != std::string::npos, "含 query.b");
            CHECK(r->body.find("query.c") != std::string::npos, "含 query.c");
        }
    }

    // =====================================================================
    SECTION("4. param 校验");
    {
        auto r = cli.get("/p/42");
        CHECK(r.has_value() && r->status == 200, "合法 param 通过");
        if (r) CHECK(r->body == "id=42", "param 取值正确");

        auto r2 = cli.get("/p/9999");
        CHECK(r2.has_value() && r2->status == 400, "超范围 param -> 400");

        auto r3 = cli.get("/p/abc");
        CHECK(r3.has_value() && r3->status == 400, "非整数 param -> 400");
    }

    // =====================================================================
    SECTION("5. header 校验");
    {
        auto r = cli.get("/h");
        CHECK(r.has_value() && r->status == 400, "缺少 header -> 400");

        auto r2 = cli.get("/h", {{"x-api-key", "abcdefgh"}});
        CHECK(r2.has_value() && r2->status == 200, "有 header -> 200");
        if (r2) CHECK(r2->body == "key=abcdefgh", "header 取值正确");

        auto r3 = cli.get("/h", {{"x-api-key", "short"}});
        CHECK(r3.has_value() && r3->status == 400, "header 太短 -> 400");
    }

    // =====================================================================
    SECTION("6. body 校验");
    {
        auto r = cli.post("/b",
                          R"({"name":"alice","age":30,"email":"a@b.com"})",
                          "application/json");
        CHECK(r.has_value() && r->status == 200, "合法 body 通过");
        if (r) {
            std::printf("     %s\n", r->body.c_str());
            CHECK(r->body.find("name=alice") != std::string::npos, "name 正确");
            CHECK(r->body.find("age=30") != std::string::npos, "age 正确");
        }

        // 缺 email
        auto r2 = cli.post("/b", R"({"name":"bob","age":20})",
                           "application/json");
        CHECK(r2.has_value() && r2->status == 400, "缺 email -> 400");
        if (r2) {
            CHECK(r2->body.find("body.email") != std::string::npos,
                  "错误提到 body.email");
            std::printf("     %s\n", r2->body.c_str());
        }

        // age 超范围
        auto r3 = cli.post("/b",
                           R"({"name":"bob","age":999,"email":"a@b.com"})",
                           "application/json");
        CHECK(r3.has_value() && r3->status == 400, "age 超范围 -> 400");

        // email 格式错
        auto r4 = cli.post("/b",
                           R"({"name":"bob","age":20,"email":"not-an-email"})",
                           "application/json");
        CHECK(r4.has_value() && r4->status == 400, "email 格式错 -> 400");
        if (r4) {
            CHECK(r4->body.find("邮箱") != std::string::npos, "提示邮箱格式");
        }

        // bool 字段
        auto r5 = cli.post("/b",
                           R"({"name":"bob","age":20,"email":"a@b.com","active":true})",
                           "application/json");
        CHECK(r5.has_value() && r5->status == 200, "带 bool 通过");
    }

    // =====================================================================
    SECTION("7. 正则 / UUID / 枚举");
    {
        auto r = cli.get("/fmt?code=ABC-1234&uid=550e8400-e29b-41d4-a716-446655440000&mode=fast");
        CHECK(r.has_value() && r->status == 200, "全部合法 -> 200");

        auto r2 = cli.get("/fmt?code=abc&uid=550e8400-e29b-41d4-a716-446655440000&mode=fast");
        CHECK(r2.has_value() && r2->status == 400, "正则不匹配 -> 400");

        auto r3 = cli.get("/fmt?code=ABC-1234&uid=not-uuid&mode=fast");
        CHECK(r3.has_value() && r3->status == 400, "UUID 错误 -> 400");

        auto r4 = cli.get("/fmt?code=ABC-1234&uid=550e8400-e29b-41d4-a716-446655440000&mode=medium");
        CHECK(r4.has_value() && r4->status == 400, "枚举不符 -> 400");
        if (r4) {
            CHECK(r4->body.find("其中之一") != std::string::npos, "提示枚举");
        }
    }

    // =====================================================================
    SECTION("8. trim");
    {
        auto r = cli.get("/trim?name=%20%20hello%20%20");
        CHECK(r.has_value() && r->status == 200, "trim 后长度合法 -> 200");
        if (r) {
            CHECK(r->body == "[hello]", "trim 生效");
            std::printf("     %s\n", r->body.c_str());
        }
    }

    // =====================================================================
    SECTION("9. 自定义错误信息");
    {
        auto r = cli.get("/msg");
        CHECK(r.has_value() && r->status == 400, "返回 400");
        if (r) {
            CHECK(r->body.find("验证码不能为空") != std::string::npos,
                  "自定义信息生效");
            std::printf("     %s\n", r->body.c_str());
        }
    }

    // =====================================================================
    SECTION("10. 浮点");
    {
        auto r = cli.get("/f?ratio=0.5");
        CHECK(r.has_value() && r->status == 200, "合法浮点 -> 200");
        if (r) std::printf("     %s\n", r->body.c_str());

        auto r2 = cli.get("/f?ratio=1.5");
        CHECK(r2.has_value() && r2->status == 400, "超范围 -> 400");

        auto r3 = cli.get("/f?ratio=abc");
        CHECK(r3.has_value() && r3->status == 400, "非数字 -> 400");
    }

    // =====================================================================
    SECTION("11. 错误 JSON 格式");
    {
        auto r = cli.get("/q?keyword=hi");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            std::printf("     %s\n", r->body.c_str());
            // 必须是合法 JSON 数组
            CHECK(r->body.front() == '[', "以 [ 开头");
            CHECK(r->body.back() == ']', "以 ] 结尾");
            CHECK(r->body.find("\"field\"") != std::string::npos, "有 field 字段");
            CHECK(r->body.find("\"message\"") != std::string::npos, "有 message 字段");
        }
    }

    std::printf("\n===== 校验 DSL 测试: %d 通过, %d 失败 =====\n", g_pass, g_fail);
    std::fflush(stdout);

    srv.stop();
    server.join();
    return g_fail == 0 ? 0 : 1;
}
