// ===========================================================================
// 全面自检：覆盖各功能的边界情况，用来发现 bug
// ===========================================================================
#include "mws.hpp"
#include "mws_middleware.hpp"
#include "mws_stream.hpp"
#include "mws_ws.hpp"

#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <vector>

// ---- 反射序列化测试类型 ----
struct Nested {
    int x;
    double y;
};

struct Big {
    int id;
    std::string name;
    std::vector<Nested> items;
    std::map<std::string, int> tags;
    std::optional<int> maybe;
    bool flag;
    double ratio;
};

struct Empty {};

int main() {
    mws::Server srv;

    // ---- JSON 序列化 ----
    srv.get("/json/big", [](const mws::Req&, mws::Res& res) {
        Big b{1, "test", {{1, 1.5}, {2, 2.5}}, {{"a", 1}, {"b", 2}}, std::nullopt,
              true, 0.5};
        res.json(b);
    });
    srv.get("/json/empty", [](const mws::Req&, mws::Res& res) {
        res.json(Empty{});
    });
    srv.get("/json/nested", [](const mws::Req&, mws::Res& res) {
        res.json(std::vector<Nested>{{1, 1.5}, {2, 2.5}});
    });
    srv.get("/json/map", [](const mws::Req&, mws::Res& res) {
        res.json(std::map<std::string, std::vector<int>>{{"x", {1, 2}}, {"y", {3}}});
    });
    srv.get("/json/prim", [](const mws::Req&, mws::Res& res) {
        res.json(std::map<std::string, std::string>{
            {"i", "42"}, {"f", "3.14"}, {"b", "true"}, {"n", "null"},
            {"esc", "quote\"back\\slash\nnewline"}});
    });

    // ---- JSON 反序列化 ----
    srv.post("/json/parse", [](const mws::Req&, mws::Res& res, std::string body) {
        try {
            Big b = mws::detail::from_json<Big>(body);
            res.json(std::map<std::string, std::string>{
                {"id", std::to_string(b.id)},
                {"name", b.name},
                {"items", std::to_string(b.items.size())},
                {"tags", std::to_string(b.tags.size())},
                {"maybe", b.maybe ? std::to_string(*b.maybe) : "null"},
                {"flag", b.flag ? "true" : "false"},
                {"ratio", std::to_string(b.ratio)},
            });
        } catch (const std::exception& e) {
            res.fail(400, e.what());
        }
    });

    // ---- 头部边界 ----
    srv.get("/hdr/empty", [](const mws::Req& req, mws::Res& res) {
        res.text(std::string("len=") + std::to_string(req.header("x-nope").size()));
    });
    srv.get("/hdr/multi", [](const mws::Req& req, mws::Res& res) {
        // 同一个 header 设两次 -> 后者覆盖
        res.header("x-dup", "first");
        res.header("X-DUP", "second");   // 大小写不同，应覆盖
        res.text("ok");
    });
    srv.get("/hdr/query", [](const mws::Req& req, mws::Res& res) {
        res.text(std::string("q=") + std::string(req.query("a")) +
                 "&raw=" + std::string(req.raw_query()));
    });
    srv.get("/hdr/param/:id/:name", [](const mws::Req& req, mws::Res& res) {
        res.text(std::string(req.param("id")) + "/" + std::string(req.param("name")));
    });

    // ---- 状态码 ----
    srv.get("/status/:code", [](const mws::Req& req, mws::Res& res) {
        res.status(std::stoi(std::string(req.param("code")))).text("ok");
    });

    // ---- 空响应（RAII 兜底）----
    srv.get("/empty", [](const mws::Req&, mws::Res&) {
        // 什么都不做 -> Res 析构时自动 end()
    });

    // ---- 异常处理 ----
    srv.get("/throw", [](const mws::Req&, mws::Res&) {
        throw std::runtime_error("boom");
    });
    srv.on_error([](const mws::Req& req, mws::Res& res, std::exception_ptr e) {
        std::string msg = "unknown";
        try {
            std::rethrow_exception(e);
        } catch (const std::exception& ex) {
            msg = ex.what();
        }
        res.fail(500, msg);
    });

    // ---- 线程池 ----
    srv.pool_threads(4);
    srv.get("/pool", [](const mws::Req&, mws::Res& res) {
        res.text("pool ok");
    });

    // ---- 静态文件 ----
    mws::staticfiles::StaticFiles files{"./public"};
    files.serve(srv, "/static");

    // ---- WebSocket ----
    mws::ws::SimpleWs ws(srv);
    ws.route("/ws", {
        .on_message = [](mws::ws::SimpleWs::Conn& c, std::string_view msg, bool) {
            (void)c.send_text(std::string("echo:") + std::string(msg));
        },
    });

    srv.run("127.0.0.1", 38084);
    return 0;
}
