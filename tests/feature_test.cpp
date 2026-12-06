// ===========================================================================
// 新增功能测试：路由分组 / Cookie / 请求体限制 / WS 主题 / 优雅退出
// ===========================================================================
#include "mws.hpp"
#include "mws_middleware.hpp"
#include "mws_signal.hpp"
#include "mws_ws.hpp"

#include <cstdio>
#include <string>

struct WsState {
    std::string room;
};

int main() {
    mws::Server srv;

    // ---- 请求体限制：1 KB ----
    srv.max_body_size(1024);

    // ---- 路由分组 ----
    auto api = srv.group("/api/v1");
    api.get("/ping", [](const mws::Req&, mws::Res& res) {
        res.text("pong");
    });
    api.get("/users/:id", [](const mws::Req& req, mws::Res& res) {
        res.text(std::string("user:") + std::string(req.param("id")));
    });
    api.post("/users", [](const mws::Req&, mws::Res& res, std::string body) {
        res.text("created:" + body);
    });

    // 嵌套分组
    auto admin = api.group("/admin");
    admin.get("/stats", [](const mws::Req&, mws::Res& res) {
        res.text("stats");
    });

    // ---- Cookie ----
    srv.get("/cookie", [](const mws::Req& req, mws::Res& res) {
        res.text("session=" + std::string(req.cookie("session")) +
                 "; has_uid=" + (req.has_cookie("uid") ? "1" : "0"));
    });
    srv.get("/setcookie", [](const mws::Req&, mws::Res& res) {
        res.cookie("session", "abc123", {{"Path", "/"}, {"HttpOnly", ""}});
        res.text("ok");
    });

    // ---- 请求体限制 ----
    srv.post("/echo", [](const mws::Req&, mws::Res& res, std::string body) {
        res.text("len=" + std::to_string(body.size()));
    });

    // ---- WebSocket 主题 ----
    mws::ws::WsServer<WsState> ws(srv);
    ws.route("/ws", {
          .on_open = [](mws::ws::WsServer<WsState>::Conn& c) {
              auto* st = c.user_data();
              if (!st) return;   // 连接已断开，user_data 拿不到
              st->room = "lobby";
              if (!c.subscribe("lobby")) {
                  // 订阅失败 = socket 已关闭，通知一下再退出
                  (void)c.send_text("subscribe failed");
                  return;
              }
              (void)c.send_text("subscribed");
          },
          .on_message = [](mws::ws::WsServer<WsState>::Conn& c, std::string_view msg,
                           bool) {
              // 发给房间里的所有人（不含自己）
              (void)c.publish("lobby", std::string("broadcast:") + std::string(msg));
          },
    });

    // ---- 优雅退出 ----
    (void)mws::signal::on_shutdown([&srv] {
        std::puts("[mws] shutting down...");
        srv.stop();
    });

    srv.run("127.0.0.1", 38088);
    return 0;
}
