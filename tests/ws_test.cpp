// WebSocket 测试
#include "mws.hpp"
#include "mws_ws.hpp"

#include <cstdio>
#include <string>

// 每连接的用户数据
struct ClientState {
    int id = 0;
    std::string name;
};

int main() {
    mws::Server srv;

    // 带类型化状态的 ws 服务
    mws::ws::WsServer<ClientState> ws(srv);
    ws.max_payload(64 * 1024)
      .idle_timeout(60)
      .send_pings(true);

    ws.route("/ws", {
        .on_open = [](mws::ws::WsServer<ClientState>::Conn& c) {
            auto* st = c.user_data();
            if (!st) return;   // 理论上不会为 null，但解引用前先确认
            st->id = 42;
            st->name = "client";
            (void)c.send_text("welcome");
            std::fprintf(stderr, "[ws] open path=%s\n",
                         std::string(c.path()).c_str());
        },
        .on_message = [](mws::ws::WsServer<ClientState>::Conn& c,
                         std::string_view msg, bool is_text) {
            if (is_text) {
                (void)c.send_text("echo: " + std::string(msg));
            } else {
                (void)c.send_binary(msg);
            }
        },
        .on_close = [](mws::ws::WsServer<ClientState>::Conn& c,
                       const mws::ws::CloseInfo& info) {
            std::fprintf(stderr, "[ws] close code=%d reason=%s\n",
                         info.code, info.reason.c_str());
        },
    });

    // 无状态版本
    mws::ws::SimpleWs simple(srv);
    simple.route("/simple", {
        .on_message = [](mws::ws::SimpleWs::Conn& c, std::string_view msg, bool) {
            (void)c.send_text("simple echo: " + std::string(msg));
        },
    });

    // http 路由，用于测试
    srv.get("/api/hello", [](const mws::Req&, mws::Res& res) {
        res.text("hello");
    });
    srv.get("/api/wsinfo", [&ws](const mws::Req&, mws::Res& res) {
        res.json(std::map<std::string, int>{
            {"connections", static_cast<int>(ws.connection_count())}});
    });

    srv.run("127.0.0.1", 38083);
    return 0;
}
