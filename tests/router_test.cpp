// ===========================================================================
// 路由约束 + 路由元数据 测试
// ===========================================================================
#include "mws.hpp"
#include "mws_client.hpp"

#include <cstdio>
#include <string>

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

static const uint16_t PORT = 18411;

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    Server srv;

    // ---- 约束路由 ----
    srv.get("/users/:id<int>", [](const Req& req, Res& res) {
        res.text("id=" + std::to_string(req.param_int("id").value_or(-1)));
    });

    srv.get("/users/:name<slug>", [](const Req& req, Res& res) {
        res.text("name=" + std::string(req.param("name")));
    });

    srv.get("/num/:v<float>", [](const Req& req, Res& res) {
        res.text("v=" + std::to_string(req.param_double("v").value_or(-1.0)));
    });

    srv.get("/flag/:b<bool>", [](const Req& req, Res& res) {
        res.text("b=" + std::string(req.param_bool("b").value_or(false) ? "1" : "0"));
    });

    srv.get("/uuid/:u<uuid>", [](const Req& req, Res& res) {
        res.text("u=" + std::string(req.param("u")));
    });

    srv.get("/hex/:h<hex>", [](const Req& req, Res& res) {
        res.text("h=" + std::string(req.param("h")));
    });

    srv.get("/len/:s<len=3>", [](const Req& req, Res& res) {
        res.text("s=" + std::string(req.param("s")));
    });

    srv.get("/range/:s<min=2,max=4>", [](const Req& req, Res& res) {
        res.text("s=" + std::string(req.param("s")));
    });

    // ⚠️ 回归用例 —— "<len=0>" 的 max_len == 0 曾经被当成「不限」，
    //    导致 ":s<len=0>" 匹配**任意长度**（约束完全失效）。
    //    现在用 has_max_len 区分「没设」和「设成 0」。
    //
    // ⚠️ 参数**不能放在最后一段**：
    //    路由器（uWS 和 mws 的约束路由器都）会跳过空段，
    //    所以 "/zerolen/" 的段数是 1，而路由 "/zerolen/:s" 是 2 段 ——
    //    永远匹配不上（404）。
    //    所以这里把参数放在**中间**：/zerolen/:s/end
    srv.get("/zerolen/:s<len=0>/end", [](const Req& req, Res& res) {
        res.text("s=[" + std::string(req.param("s")) + "]");
    });

    // 类型 + 长度**组合**约束（曾经的 bug：min/max 会把 int 类型覆盖掉）
    srv.get("/combo/:n<int,min=1,max=3>", [](const Req& req, Res& res) {
        res.text("n=" + std::string(req.param("n")));
    });

    srv.get("/plain/:any", [](const Req& req, Res& res) {
        res.text("any=" + std::string(req.param("any")));
    });

    // ---- 带元数据的路由 ----
    srv.get("/meta/:id<int>",
            [](const Req&, Res& res) { res.text("meta"); },
            RouteBuilder("GET", "/meta/:id<int>")
                .tag("admin")
                .summary("按 ID 查")
                .description("详细说明")
                .version("v1")
                .deprecated());

    srv.get("/tagged", [](const Req&, Res& res) { res.text("t"); },
            RouteBuilder("GET", "/tagged").tag("public").summary("公开接口"));

    // ---- 自定义 HTTP 方法 ----
    //
    // ⚠️ 回归用例：README 里一度写的是 srv.custom_method("PURGE", ...)，
    //    但代码里从来没有这个方法 —— 照 README 写直接编译不过。
    //    现在正式提供 Server::method()（并和 RouteGroup 对称）。
    srv.method("PURGE", "/cache", [](const Req&, Res& res) {
        res.text("purged");
    });
    // 方法名大小写不敏感（统一转大写）
    srv.method("lock", "/doc", [](const Req&, Res& res) {
        res.text("locked");
    });
    // 分组里的自定义方法（验证 RouteGroup::method 存在且会加前缀）
    auto api = srv.group("/api");
    api.method("PURGE", "/cache", [](const Req&, Res& res) {
        res.text("api-purged");
    });

    std::thread th([&] { srv.run("127.0.0.1", PORT); });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    Client cli("http://127.0.0.1:" + std::to_string(PORT));

    std::printf("== <int> 约束 ==\n");
    {
        auto r = cli.get("/users/123");
        check(r && r->status == 200, "int: valid ok");
        check(r && r->body == "id=123", "int: value parsed",
              r ? r->body : "");

        // "abc" 不是整数 —— 但它是合法 slug，会走 <slug> 那条路由。
        // 所以这里用一个「既不是 int 也不是 slug」的值：
        // "ABC"（大写，slug 不允许）
        auto r2 = cli.get("/users/ABC");
        check(r2 && r2->status == 400, "int: invalid -> 400",
              std::to_string(r2 ? r2->status : -1));
    }

    std::printf("== <slug> 约束 ==\n");
    {
        auto r = cli.get("/users/john-doe");
        check(r && r->status == 200, "slug: valid ok");
        check(r && r->body == "name=john-doe", "slug: value",
              r ? r->body : "");

        auto r2 = cli.get("/users/John_Doe");
        check(r2 && r2->status == 400, "slug: invalid -> 400",
              std::to_string(r2 ? r2->status : -1));
    }

    std::printf("== 同名不同约束的路由可以共存 ==\n");
    {
        // /users/123 应该走 <int>，/users/abc 应该走 <slug>
        auto r1 = cli.get("/users/123");
        check(r1 && r1->body == "id=123", "coexist: int route wins for 123",
              r1 ? r1->body : "");
        auto r2 = cli.get("/users/abc");
        check(r2 && r2->body == "name=abc", "coexist: slug route wins for abc",
              r2 ? r2->body : "");
    }

    std::printf("== <float> 约束 ==\n");
    {
        auto r = cli.get("/num/3.14");
        check(r && r->status == 200, "float: valid ok");
        // 注意：std::to_string(double) 的输出格式依赖标准库实现，
        // 这里只验证「数值对」，不验证具体的小数位格式
        check(r && r->body.starts_with("v=3.14"), "float: value",
              r ? r->body : "");

        auto r2 = cli.get("/num/abc");
        check(r2 && r2->status == 400, "float: invalid -> 400");
    }

    std::printf("== <bool> 约束 ==\n");
    {
        auto r = cli.get("/flag/true");
        check(r && r->status == 200, "bool: true ok");
        check(r && r->body == "b=1", "bool: true value", r ? r->body : "");

        auto r2 = cli.get("/flag/false");
        check(r2 && r2->body == "b=0", "bool: false value", r2 ? r2->body : "");

        auto r3 = cli.get("/flag/xyz");
        check(r3 && r3->status == 400, "bool: invalid -> 400");
    }

    std::printf("== <uuid> 约束 ==\n");
    {
        auto r = cli.get("/uuid/123e4567-e89b-12d3-a456-426614174000");
        check(r && r->status == 200, "uuid: valid ok");

        auto r2 = cli.get("/uuid/not-a-uuid");
        check(r2 && r2->status == 400, "uuid: invalid -> 400");
    }

    std::printf("== <hex> 约束 ==\n");
    {
        auto r = cli.get("/hex/DEADBEEF");
        check(r && r->status == 200, "hex: valid ok");

        auto r2 = cli.get("/hex/xyz");
        check(r2 && r2->status == 400, "hex: invalid -> 400");
    }

    std::printf("== <len=N> 约束 ==\n");
    {
        auto r = cli.get("/len/abc");
        check(r && r->status == 200, "len: exact length ok");

        auto r2 = cli.get("/len/ab");
        check(r2 && r2->status == 400, "len: too short -> 400");

        auto r3 = cli.get("/len/abcd");
        check(r3 && r3->status == 400, "len: too long -> 400");
    }

    std::printf("== <min=N,max=N> 约束 ==\n");
    {
        auto r = cli.get("/range/ab");
        check(r && r->status == 200, "range: min ok");
        auto r2 = cli.get("/range/abcd");
        check(r2 && r2->status == 200, "range: max ok");
        auto r3 = cli.get("/range/a");
        check(r3 && r3->status == 400, "range: below min -> 400");
        auto r4 = cli.get("/range/abcde");
        check(r4 && r4->status == 400, "range: above max -> 400");
    }

    std::printf("== <len=0> 精确零长度约束 ==\n");
    //
    // ⚠️ 回归用例 —— 曾经的 bug：
    //   max_len 用 0 表示「不限」，所以 "<len=0>"（长度正好 0）
    //   被解析成「长度不限」—— ":s<len=0>" 匹配**任意长度**，约束彻底失效。
    //
    //   现在用 has_max_len 单独表示「是否设置过上限」，
    //   max_len == 0 就是真的 0。
    {
        // 空参数：/zerolen//end -> 中间那段是空串（长度 0）
        auto r = cli.get("/zerolen//end");
        check(r && r->status == 200, "zerolen: 空串 ok",
              std::to_string(r ? r->status : -1));
        if (r) check(r->body == "s=[]", "zerolen: 参数为空", r->body);

        // 长度 1 -> 必须被拒（这正是旧 bug 漏掉的情况）
        auto r2 = cli.get("/zerolen/a/end");
        check(r2 && r2->status == 400, "zerolen: 长度 1 -> 400",
              std::to_string(r2 ? r2->status : -1));

        // 长度 3 -> 必须被拒
        auto r3 = cli.get("/zerolen/abc/end");
        check(r3 && r3->status == 400, "zerolen: 长度 3 -> 400",
              std::to_string(r3 ? r3->status : -1));
    }

    std::printf("== 无约束路由不受影响 ==\n");
    {
        auto r = cli.get("/plain/!!!");
        check(r && r->status == 200, "plain: any value ok");
        check(r && r->body == "any=!!!", "plain: value", r ? r->body : "");
    }

    std::printf("== <int,min=N,max=N> 组合约束 ==\n");
    //
    // 曾经的 bug：
    //   约束串 "<int,min=1,max=3>" 解析时，min/max 的处理会
    //   **无条件**把 kind 设成 length —— 把 int 的类型检查顶掉了。
    //   结果："/combo/abc"（3 个字符，长度合法）居然能通过！
    {
        auto r = cli.get("/combo/12");
        check(r && r->status == 200, "combo: 合法值 ok");
        check(r && r->body == "n=12", "combo: 值正确", r ? r->body : "");

        // 长度不合法（超过 max=3）
        auto r2 = cli.get("/combo/1234");
        check(r2 && r2->status == 400, "combo: 超过 max -> 400",
              std::to_string(r2 ? r2->status : -1));

        // 类型不合法（"abc" 长度 3 合法，但不是整数）
        // —— 这条是核心回归：以前会返回 200
        auto r3 = cli.get("/combo/abc");
        check(r3 && r3->status == 400, "combo: 非整数 -> 400（类型检查没被覆盖）",
              std::to_string(r3 ? r3->status : -1));
    }

    std::printf("== 自定义 HTTP 方法 ==\n");
    //
    // ⚠️ 回归用例 —— 验证 Server::method() / RouteGroup::method() 真的存在，
    //    且自定义方法能匹配到路由。
    {
        // PURGE（标准 WebDAV/Redis 风格的大写方法）
        auto r = cli.request("PURGE", "/cache");
        check(r && r->status == 200, "method: PURGE 命中路由",
              std::to_string(r ? r->status : -1));
        check(r && r->body == "purged", "method: PURGE 响应体",
              r ? r->body : "");

        // 小写方法名 -> 统一转大写后仍能匹配
        auto r2 = cli.request("LOCK", "/doc");
        check(r2 && r2->status == 200, "method: LOCK 命中路由（小写注册）",
              std::to_string(r2 ? r2->status : -1));
        check(r2 && r2->body == "locked", "method: LOCK 响应体",
              r2 ? r2->body : "");

        // RouteGroup::method() 会自动加前缀 -> 实际路径是 /api/cache
        auto r3 = cli.request("PURGE", "/api/cache");
        check(r3 && r3->status == 200, "method: 分组前缀生效",
              std::to_string(r3 ? r3->status : -1));
        check(r3 && r3->body == "api-purged", "method: 分组响应体",
              r3 ? r3->body : "");

        // 没注册的方法 -> 404
        auto r4 = cli.request("PURGE", "/nope");
        check(r4 && r4->status == 404, "method: 未注册路径 -> 404",
              std::to_string(r4 ? r4->status : -1));
    }

    std::printf("== 路由元数据反射 ==\n");
    {
        const auto& routes = srv.routes();
        check(!routes.empty(), "meta: routes not empty",
              std::to_string(routes.size()));

        // 找 /meta/:id<int>
        bool found = false;
        for (auto& m : routes) {
            if (m.path == "/meta/:id<int>") {
                found = true;
                check(m.method == "GET", "meta: method GET");
                check(m.tag == "admin", "meta: tag", m.tag);
                check(m.summary == "按 ID 查", "meta: summary", m.summary);
                check(m.description == "详细说明", "meta: description");
                check(m.version == "v1", "meta: version", m.version);
                check(m.deprecated, "meta: deprecated");
                check(m.constraints.size() == 1, "meta: 1 constraint",
                      std::to_string(m.constraints.size()));
                check(!m.constraints.empty() &&
                      m.constraints[0].name == "id", "meta: constraint name");
                check(!m.constraints.empty() &&
                      m.constraints[0].type_name() == "integer",
                      "meta: constraint type");
                break;
            }
        }
        check(found, "meta: found /meta/:id<int>");

        // 按 tag 筛选
        auto tagged = srv.routes_by_tag("admin");
        check(tagged.size() == 1, "meta: routes_by_tag admin",
              std::to_string(tagged.size()));

        auto pub = srv.routes_by_tag("public");
        check(pub.size() == 1, "meta: routes_by_tag public",
              std::to_string(pub.size()));

        // 按方法筛选
        auto gets = srv.routes_by_method("GET");
        check(gets.size() == routes.size(), "meta: routes_by_method GET",
              std::to_string(gets.size()));

        // OpenAPI JSON
        std::string doc = srv.openapi_json();
        check(doc.find("\"routes\"") != std::string::npos, "meta: openapi json");
        check(doc.find("/meta/:id<int>") != std::string::npos,
              "meta: openapi contains constrained path");
        check(doc.find("\"tag\": \"admin\"") != std::string::npos,
              "meta: openapi contains tag");
    }

    srv.stop();
    th.join();

    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
