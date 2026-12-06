// ===========================================================================
// WebSocket 客户端测试
// ===========================================================================
#include "mws.hpp"
#include "mws_client.hpp"
#include "mws_ws.hpp"
#include "mws_ws_client.hpp"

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

static const uint16_t PORT = 18211;

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    Server srv;

    // ---- 服务端：echo + 主动推送 ----
    ws::WsServer<> ws(srv);
    ws.route("/ws", {
        .on_open = [](ws::WsServer<>::Conn& c) {
            (void)c.send_text("welcome");
        },
        .on_message = [](ws::WsServer<>::Conn& c, std::string_view msg, bool is_text) {
            if (msg == "ping-me") {
                (void)c.send_text("pong-from-server");
            } else if (msg == "binary") {
                (void)c.send_binary(std::string_view("\x01\x02\x03", 3));
            } else {
                (void)c.send_text("echo: " + std::string(msg));
            }
        },
    });

    std::thread th([&] { srv.run("127.0.0.1", PORT); });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    std::printf("== 握手 ==\n");
    {
        ws::WsClient cli("ws://127.0.0.1:" + std::to_string(PORT) + "/ws");
        cli.timeout(std::chrono::milliseconds(3000));
        bool ok = cli.connect();
        check(ok, "connect: handshake ok", cli.last_error());
        check(cli.handshake_status() == 101, "connect: status 101",
              std::to_string(cli.handshake_status()));

        if (ok) {
            // 服务端 on_open 发的 welcome
            auto m = cli.recv(std::chrono::milliseconds(2000));
            check(m.has_value(), "connect: got welcome frame");
            check(m && m->payload == "welcome", "connect: welcome payload",
                  m ? m->payload : "(none)");
            check(m && m->is_text, "connect: welcome is text");

            cli.close();
        }
    }

    std::printf("== 文本收发 ==\n");
    {
        ws::WsClient cli("ws://127.0.0.1:" + std::to_string(PORT) + "/ws");
        cli.timeout(std::chrono::milliseconds(3000));
        check(cli.connect(), "text: connect ok", cli.last_error());

        // 吃掉 welcome
        auto w = cli.recv(std::chrono::milliseconds(1000));
        check(w.has_value(), "text: welcome received");

        check(cli.send_text("hello"), "text: send ok");
        auto m = cli.recv(std::chrono::milliseconds(2000));
        check(m.has_value(), "text: recv ok");
        check(m && m->payload == "echo: hello", "text: echo payload",
              m ? m->payload : "(none)");

        cli.close();
    }

    std::printf("== 二进制收发 ==\n");
    {
        ws::WsClient cli("ws://127.0.0.1:" + std::to_string(PORT) + "/ws");
        cli.timeout(std::chrono::milliseconds(3000));
        check(cli.connect(), "bin: connect ok", cli.last_error());
        (void)cli.recv(std::chrono::milliseconds(1000));   // welcome

        check(cli.send_text("binary"), "bin: trigger send");
        auto m = cli.recv(std::chrono::milliseconds(2000));
        check(m.has_value(), "bin: recv ok");
        check(m && !m->is_text, "bin: is binary");
        check(m && m->payload.size() == 3, "bin: payload size 3",
              std::to_string(m ? m->payload.size() : 0));
        check(m && m->payload == std::string("\x01\x02\x03", 3),
              "bin: payload content");

        cli.close();
    }

    std::printf("== 大消息（多字节长度字段）==\n");
    {
        ws::WsClient cli("ws://127.0.0.1:" + std::to_string(PORT) + "/ws");
        cli.timeout(std::chrono::milliseconds(3000));
        check(cli.connect(), "big: connect ok", cli.last_error());
        (void)cli.recv(std::chrono::milliseconds(1000));

        std::string big(70000, 'x');   // > 65535，走 64 位长度
        check(cli.send_text(big), "big: send ok");
        auto m = cli.recv(std::chrono::milliseconds(3000));
        check(m.has_value(), "big: recv ok");
        check(m && m->payload == "echo: " + big, "big: echo matches",
              std::to_string(m ? m->payload.size() : 0));

        cli.close();
    }

    std::printf("== 回调模式 ==\n");
    {
        std::string got;
        ws::WsClient cli("ws://127.0.0.1:" + std::to_string(PORT) + "/ws");
        cli.timeout(std::chrono::milliseconds(3000));
        cli.on_text([&](std::string_view s) { got = std::string(s); });
        check(cli.connect(), "cb: connect ok", cli.last_error());

          (void)cli.send_text("cbtest");
        // 等回调触发
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
        while (got.empty() && std::chrono::steady_clock::now() < deadline) {
            us_loop_pump(nullptr);   // 占位，实际靠下面的 sleep
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(got == "welcome" || got == "echo: cbtest", "cb: on_text fired",
              got);

        cli.close();
    }

    std::printf("== ping / pong ==\n");
    {
        ws::WsClient cli("ws://127.0.0.1:" + std::to_string(PORT) + "/ws");
        cli.timeout(std::chrono::milliseconds(3000));
        check(cli.connect(), "ping: connect ok", cli.last_error());
        (void)cli.recv(std::chrono::milliseconds(1000));

        // 发 ping（服务端应该自动回 pong）
        check(cli.send_ping("hi"), "ping: send ok");

        // 服务端不一定会发 pong 回来（uWS 默认自动应答但不发消息帧），
        // 这里验证连接还活着即可
        check(cli.send_text("ping-me"), "ping: still alive after ping");
        auto m = cli.recv(std::chrono::milliseconds(2000));
        check(m && m->payload == "pong-from-server", "ping: server still works",
              m ? m->payload : "(none)");

        cli.close();
    }

    std::printf("== 关闭握手 ==\n");
    {
        ws::WsClient cli("ws://127.0.0.1:" + std::to_string(PORT) + "/ws");
        cli.timeout(std::chrono::milliseconds(3000));
        check(cli.connect(), "close: connect ok", cli.last_error());
        (void)cli.recv(std::chrono::milliseconds(1000));

        cli.close(1000, "bye");
        check(cli.closed(), "close: client marked closed");
    }

    std::printf("== 连接到不存在的服务器 ==\n");
    {
        ws::WsClient cli("ws://127.0.0.1:19999/ws");
        cli.timeout(std::chrono::milliseconds(1000));
        bool ok = cli.connect();
        check(!ok, "fail: connect to dead port fails");
        check(!cli.last_error().empty(), "fail: error message set",
              cli.last_error());
    }

    std::printf("== 连接到错误路径（服务端 404）==\n");
    {
        ws::WsClient cli("ws://127.0.0.1:" + std::to_string(PORT) + "/nope");
        cli.timeout(std::chrono::milliseconds(2000));
        bool ok = cli.connect();
        check(!ok, "http404: connect fails");
        check(cli.handshake_status() == 404, "http404: status 404",
              std::to_string(cli.handshake_status()));
    }

    std::printf("== 多个客户端并发 ==\n");
    {
        std::atomic<int> ok{0};
        std::vector<std::thread> ts;
        for (int i = 0; i < 3; ++i) {
            ts.emplace_back([&] {
                ws::WsClient cli("ws://127.0.0.1:" + std::to_string(PORT) + "/ws");
                cli.timeout(std::chrono::milliseconds(3000));
                if (!cli.connect()) return;
                (void)cli.recv(std::chrono::milliseconds(1000));
                if (!cli.send_text("concurrent")) return;
                auto m = cli.recv(std::chrono::milliseconds(2000));
                if (m && m->payload == "echo: concurrent") ok.fetch_add(1);
                cli.close();
            });
        }
        for (auto& t : ts) t.join();
        check(ok.load() == 3, "multi: 3 concurrent clients ok",
              std::to_string(ok.load()));
    }

    srv.stop();
    th.join();

    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
