// ===========================================================================
// 带类型取值测试
//
// 覆盖 Req 和 ClientResponse 上新增的类型化取值接口：
//   query_int / query_ll / query_uint / query_double / query_bool
//   header_int / header_ll / header_uint / header_double / header_bool
//   param_int / param_ll / param_uint / param_double / param_bool
//   ClientResponse::header_int / header_uint / ...
//
// 关键语义：**严格解析**
//   "12abc" 必须失败，而不是静默变成 12。
//   这是全 SDK 共用的一份实现（mws_str.hpp 的 detail::num::parse_int）。
//
// 注意：mws 用 C++26 编译，所以 std::to_string(double) 输出的是
// 最短可往返表示（"3.5" 而不是 "3.500000"）。
// ===========================================================================
#include <cstdio>
#include <string>
#include <thread>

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

#define SECTION(name)                    \
    do {                                  \
        std::printf("== %s ==\n", name); \
        std::fflush(stdout);              \
    } while (0)

// 把 optional 转成字符串（缺失 -> "nil"）
template <typename T>
static std::string opt_str(const std::optional<T>& v) {
    if (!v) return "nil";
    return std::to_string(*v);
}

static void setup_routes(Server& srv) {
    // query 类型化取值
    srv.get("/q", [](const Req& req, Res& res) {
        std::string out;
        out += "i=" + opt_str(req.query_int("i"));
        out += " l=" + opt_str(req.query_ll("l"));
        out += " u=" + opt_str(req.query_uint("u"));
        out += " d=" + opt_str(req.query_double("d"));
        out += " b=";
        out += req.query_bool("b") ? (*req.query_bool("b") ? "1" : "0") : "nil";
        // fallback 版本
        out += " fb=" + std::to_string(req.query_int("missing", -7));
        res.text(out).end_stream();
    });

    // header 类型化取值
    srv.get("/h", [](const Req& req, Res& res) {
        std::string out;
        out += "i=" + opt_str(req.header_int("x-int"));
        out += " u=" + opt_str(req.header_uint("x-uint"));
        out += " d=" + opt_str(req.header_double("x-double"));
        out += " b=";
        out += req.header_bool("x-bool") ? (*req.header_bool("x-bool") ? "1" : "0") : "nil";
        res.text(out).end_stream();
    });

    // param 类型化取值
    srv.get("/p/:id/:ratio/:flag", [](const Req& req, Res& res) {
        std::string out;
        out += "i=" + opt_str(req.param_int("id"));
        out += " d=" + opt_str(req.param_double("ratio"));
        out += " b=";
        out += req.param_bool("flag") ? (*req.param_bool("flag") ? "1" : "0") : "nil";
        res.text(out).end_stream();
    });

    // ---- 带默认值的重载（每个类型都要有）----
    //
    // 以前只有 int 有 fallback 重载，其它类型必须写 .value_or(...)，
    // 和 int 不对齐。现在 param/query/header 三组都补齐了。
    srv.get("/fb", [](const Req& req, Res& res) {
        std::string out;

        // param_* 的 fallback 版
        out += "pi=" + std::to_string(req.param_int("missing", -1));
        out += " pll=" + std::to_string(req.param_ll("missing", -2LL));
        out += " pu=" + std::to_string(req.param_uint("missing", 3u));
        out += " pd=" + std::to_string(req.param_double("missing", 4.5));
        out += " pb=" + std::to_string(req.param_bool("missing", true) ? 1 : 0);

        // query_* 的 fallback 版
        out += " qi=" + std::to_string(req.query_int("missing", -5));
        out += " qll=" + std::to_string(req.query_ll("missing", -6LL));
        out += " qu=" + std::to_string(req.query_uint("missing", 7u));
        out += " qd=" + std::to_string(req.query_double("missing", 8.5));
        out += " qb=" + std::to_string(req.query_bool("missing", true) ? 1 : 0);

        // header_* 的 fallback 版
        out += " hi=" + std::to_string(req.header_int("missing", -9));
        out += " hll=" + std::to_string(req.header_ll("missing", -10LL));
        out += " hu=" + std::to_string(req.header_uint("missing", 11u));
        out += " hd=" + std::to_string(req.header_double("missing", 12.5));
        out += " hb=" + std::to_string(req.header_bool("missing", true) ? 1 : 0);

        // 存在时用真实值，不用 fallback
        out += " real=" + std::to_string(req.query_int("i", -99));

        res.text(out).end_stream();
    });
}

int main(int argc, char** argv) {
    int port = 18271;
    if (argc > 1) port = atoi(argv[1]);

    Server srv;
    setup_routes(srv);

    std::thread server([&] { srv.run("127.0.0.1", static_cast<uint16_t>(port)); });

    std::string base = "http://127.0.0.1:" + std::to_string(port);
    Client cli(base);
    for (int i = 0; i < 200; ++i) {
        auto r = cli.get("/q");
        if (r) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // =====================================================================
    SECTION("1. query 类型化取值");
    {
        auto r = cli.get("/q?i=42&l=9999999999&u=7&d=3.5&b=true");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(r->body == "i=42 l=9999999999 u=7 d=3.5 b=1 fb=-7",
                  "全部类型化取值正确");
        }
    }

    // 严格解析：带垃圾的必须失败
    {
        auto r = cli.get("/q?i=42abc&l=1x&u=2y&d=3.5z&b=maybe");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECK(r->body == "i=nil l=nil u=nil d=nil b=nil fb=-7",
                  "严格解析 —— 全部拒绝");
        }
    }

    // 缺失的参数
    {
        auto r = cli.get("/q");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECK(r->body == "i=nil l=nil u=nil d=nil b=nil fb=-7",
                  "缺失参数返回 nullopt");
        }
    }

    // bool 的各种字面量
    {
        auto r = cli.get("/q?b=false");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECK(r->body.find("b=0") != std::string::npos, "bool false -> 0");
        }
        auto r2 = cli.get("/q?b=OFF");
        CHECK(r2.has_value(), "请求成功");
        if (r2) {
            CHECK(r2->body.find("b=0") != std::string::npos,
                  "bool OFF（大小写不敏感）-> 0");
        }
    }

    // 负数
    {
        auto r = cli.get("/q?i=-5");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECK(r->body.find("i=-5") != std::string::npos, "负整数");
        }
        auto r2 = cli.get("/q?u=-5");
        CHECK(r2.has_value(), "请求成功");
        if (r2) {
            CHECK(r2->body.find("u=nil") != std::string::npos,
                  "unsigned 拒绝负数");
        }
    }

    // =====================================================================
    SECTION("2. header 类型化取值");
    {
        auto r = cli.get("/h", Client::H("x-int", "5", "x-uint", "9",
                                         "x-double", "2.25", "x-bool", "yes"));
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(r->body == "i=5 u=9 d=2.25 b=1", "header 类型化取值正确");
        }
    }

    // 严格解析
    {
        auto r = cli.get("/h", Client::H("x-int", "5abc", "x-uint", "9x",
                                         "x-double", "2.25z", "x-bool", "nope"));
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECK(r->body == "i=nil u=nil d=nil b=nil", "header 严格解析");
        }
    }

    // =====================================================================
    SECTION("3. param 类型化取值");
    {
        auto r = cli.get("/p/42/3.5/true");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(r->body == "i=42 d=3.5 b=1", "param 类型化取值正确");
        }
    }

    // =====================================================================
    SECTION("4. 客户端响应的类型化头");
    {
        auto r = cli.get("/q?i=1");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            // content-length 应该能解析成整数
            auto len = r->header_int("content-length");
            CHECK(len.has_value(), "content-length 能解析成整数");
            if (len) {
                CHECK(*len >= 0, "content-length 非负");
            }
            // 不存在的头
            CHECK(!r->header_int("x-nonexistent").has_value(),
                  "不存在的头返回 nullopt");
            // 严格解析
            CHECK(!r->header_int("content-type").has_value(),
                  "非数字的头返回 nullopt");
        }
    }

    // =====================================================================
    SECTION("5. 带默认值的重载（param / query / header 全类型）");
    {
        // 每个类型都必须有「带默认值」的重载 ——
        // 以前只有 int 有，其它类型得写 .value_or(...)，和 int 不对齐。
        auto r = cli.get("/fb?i=42");
        CHECK(r.has_value(), "请求成功");
        if (r) {
            CHECK(r->status == 200, "状态码 200");
            CHECK(r->body ==
                      "pi=-1 pll=-2 pu=3 pd=4.5 pb=1 "
                      "qi=-5 qll=-6 qu=7 qd=8.5 qb=1 "
                      "hi=-9 hll=-10 hu=11 hd=12.5 hb=1 "
                      "real=42",
                  "所有类型的 fallback 重载都正确");
        }
    }

    std::printf("\n==================================\n");
    std::printf("通过 %d, 失败 %d\n", g_pass, g_fail);
    std::printf("==================================\n");

    srv.stop();
    server.join();
    return g_fail == 0 ? 0 : 1;
}
