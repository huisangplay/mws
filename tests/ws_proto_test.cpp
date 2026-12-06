// ===========================================================================
// WebSocket 子协议协商 + permessage-deflate 压缩测试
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

static const uint16_t PORT = 18231;

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    Server srv;

    ws::WsServer<> ws(srv);

    // uWS 侧要开启压缩能力（permessage-deflate 的服务端）
    // 注意：必须在 route() 之前设置 —— route() 会把当前配置固化到行为对象里。
    ws.compression(uWS::CompressOptions::DEDICATED_COMPRESSOR);

    // ---- 路由 1：固定子协议列表（服务端偏好顺序）----
    ws.route("/proto", {
        .subprotocols = {"superchat", "chat"},
        .on_open = [](ws::WsServer<>::Conn& c) {
            (void)c.send_text(std::string("proto=") + std::string(c.subprotocol()));
        },
        .on_message = [](ws::WsServer<>::Conn& c, std::string_view msg, bool) {
            (void)c.send_text(std::string("echo:") + std::string(msg));
        },
    });

    // ---- 路由 2：自定义协商逻辑 ----
    ws.route("/custom", {
        .on_negotiate = [](std::string_view offered, std::string& selected) {
            // 客户端发了 "a, b, c"，我们选 "b"
            std::string list(offered);
            if (list.find("b") != std::string::npos) {
                selected = "b";
                return true;
            }
            return false;
        },
        .on_open = [](ws::WsServer<>::Conn& c) {
            (void)c.send_text(std::string("custom=") + std::string(c.subprotocol()));
        },
    });

    // ---- 路由 3：必须协商（客户端不提供就拒绝）----
    ws.route("/strict", {
        .subprotocols = {"only-this"},
        .on_open = [](ws::WsServer<>::Conn& c) {
            (void)c.send_text(std::string("strict=") + std::string(c.subprotocol()));
        },
    });

    // ---- 路由 4：开启压缩的 echo ----
    ws.route("/deflate", {
        .on_open = [](ws::WsServer<>::Conn& c) {
            (void)c.send_text("ready");
        },
        .on_message = [](ws::WsServer<>::Conn& c, std::string_view msg, bool) {
            (void)c.send_text(std::string("echo:") + std::string(msg));
        },
    });

    // ---- 路由 5：把连接元信息（path/query）回显出来 ----
    //
    // 用来验证「元信息是**每连接**的，不是服务器级的」。
    ws.route("/meta", {
        .on_open = [](ws::WsServer<>::Conn& c) {
            (void)c.send_text(std::string("path=") + std::string(c.path()) +
                        " query=" + std::string(c.query()));
        },
        .on_message = [](ws::WsServer<>::Conn& c, std::string_view msg, bool) {
            (void)c.send_text(std::string("path=") + std::string(c.path()) +
                        " msg=" + std::string(msg));
        },
    });

    std::thread th([&] { srv.run("127.0.0.1", PORT); });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    const std::string base = "ws://127.0.0.1:" + std::to_string(PORT);

    // =====================================================================
    std::printf("== 子协议：服务端偏好顺序匹配 ==\n");
    {
        ws::WsClient cli(base + "/proto");
        cli.timeout(std::chrono::milliseconds(3000));
        cli.subprotocols({"chat", "superchat"});
        check(cli.connect(), "proto: connect ok", cli.last_error());
        check(cli.subprotocol() == "superchat",
              "proto: 服务端按偏好顺序选了 superchat", cli.subprotocol());
        auto m = cli.recv(std::chrono::milliseconds(2000));
        check(m && m->payload == "proto=superchat", "proto: 服务端看到协商结果",
              m ? m->payload : "(none)");
        cli.close();
    }

    // =====================================================================
    std::printf("== 子协议：客户端顺序不影响服务端偏好 ==\n");
    {
        ws::WsClient cli(base + "/proto");
        cli.timeout(std::chrono::milliseconds(3000));
        cli.subprotocols({"superchat", "chat"});
        check(cli.connect(), "proto2: connect ok", cli.last_error());
        check(cli.subprotocol() == "superchat",
              "proto2: 仍然选 superchat（服务端偏好优先）", cli.subprotocol());
        cli.close();
    }

    // =====================================================================
    std::printf("== 子协议：自定义协商逻辑 ==\n");
    {
        ws::WsClient cli(base + "/custom");
        cli.timeout(std::chrono::milliseconds(3000));
        cli.subprotocols({"a", "b", "c"});
        check(cli.connect(), "custom: connect ok", cli.last_error());
        check(cli.subprotocol() == "b", "custom: 自定义逻辑选了 b",
              cli.subprotocol());
        auto m = cli.recv(std::chrono::milliseconds(2000));
        check(m && m->payload == "custom=b", "custom: 服务端确认",
              m ? m->payload : "(none)");
        cli.close();
    }

    // =====================================================================
    std::printf("== 子协议：不匹配 -> 服务端拒绝握手 ==\n");
    {
        ws::WsClient cli(base + "/proto");
        cli.timeout(std::chrono::milliseconds(2000));
        cli.subprotocols({"nonexistent"});
        bool ok = cli.connect();
        check(!ok, "mismatch: connect fails");
        check(cli.handshake_status() == 400, "mismatch: HTTP 400",
              std::to_string(cli.handshake_status()));
    }

    // =====================================================================
    std::printf("== 子协议：客户端未提供但服务端要求 -> 拒绝 ==\n");
    {
        ws::WsClient cli(base + "/strict");
        cli.timeout(std::chrono::milliseconds(2000));
        bool ok = cli.connect();
        check(!ok, "strict: connect fails without protocol");
        check(cli.handshake_status() == 400, "strict: HTTP 400",
              std::to_string(cli.handshake_status()));
    }

    // =====================================================================
    std::printf("== 子协议：双方都提供时正常 ==\n");
    {
        ws::WsClient cli(base + "/strict");
        cli.timeout(std::chrono::milliseconds(2000));
        cli.subprotocols({"only-this"});
        check(cli.connect(), "strict2: connect ok", cli.last_error());
        check(cli.subprotocol() == "only-this", "strict2: 协商成功",
              cli.subprotocol());
        cli.close();
    }

    // =====================================================================
    std::printf("== permessage-deflate 压缩 ==\n");
    {
        ws::WsClient cli(base + "/deflate");
        cli.timeout(std::chrono::milliseconds(3000));
        cli.deflate(true);
        check(cli.connect(), "deflate: connect ok", cli.last_error());
        check(cli.deflate_active(), "deflate: 服务端同意压缩");

        // 服务端的第一条消息
        auto m = cli.recv(std::chrono::milliseconds(2000));
        check(m.has_value(), "deflate: 收到 ready");

        // 发一条高度可压缩的大消息
        std::string big;
        for (int i = 0; i < 2000; ++i) big += "hello world 1234567890 ";
        check(cli.send_text(big), "deflate: send ok");

        auto r = cli.recv(std::chrono::milliseconds(3000));
        check(r.has_value(), "deflate: recv ok");
        check(r && r->payload == "echo:" + big, "deflate: 内容一致",
              std::to_string(r ? r->payload.size() : 0));

        cli.close();
    }

    // =====================================================================
    std::printf("== permessage-deflate：连续多条消息（上下文连续）==\n");
    {
        ws::WsClient cli(base + "/deflate");
        cli.timeout(std::chrono::milliseconds(3000));
        cli.deflate(true);
        check(cli.connect(), "deflate2: connect ok", cli.last_error());
        (void)cli.recv(std::chrono::milliseconds(2000));   // ready

        bool all_ok = true;
        for (int i = 0; i < 10; ++i) {
            std::string msg = "msg-" + std::to_string(i) + "-" + std::string(500, 'z');
            if (!cli.send_text(msg)) { all_ok = false; break; }
            auto r = cli.recv(std::chrono::milliseconds(2000));
            if (!r || r->payload != "echo:" + msg) { all_ok = false; break; }
        }
        check(all_ok, "deflate2: 10 条连续消息全部正确");
        cli.close();
    }

    // =====================================================================
    std::printf("== permessage-deflate：未协商时也能正常收发 ==\n");
    {
        ws::WsClient cli(base + "/deflate");
        cli.timeout(std::chrono::milliseconds(3000));
        check(cli.connect(), "nocompress: connect ok", cli.last_error());
        check(!cli.deflate_active(), "nocompress: 未启用压缩");

        (void)cli.recv(std::chrono::milliseconds(2000));
        check(cli.send_text("plain"), "nocompress: send ok");
        auto r = cli.recv(std::chrono::milliseconds(2000));
        check(r && r->payload == "echo:plain", "nocompress: 内容正确",
              r ? r->payload : "(none)");
        cli.close();
    }

    // =====================================================================
    std::printf("== 子协议 + 压缩同时使用 ==\n");
    {
        ws::WsClient cli(base + "/proto");
        cli.timeout(std::chrono::milliseconds(3000));
        cli.subprotocols({"chat"});
        cli.deflate(true);
        check(cli.connect(), "both: connect ok", cli.last_error());
        check(cli.subprotocol() == "chat", "both: 子协议协商成功（唯一候选）",
              cli.subprotocol());
        auto m = cli.recv(std::chrono::milliseconds(2000));
        check(m && m->payload == "proto=chat", "both: 服务端确认子协议",
              m ? m->payload : "(none)");
        cli.close();
    }

    // =====================================================================
    std::printf("== 每连接元信息：path / query 不串号 ==\n");
    //
    // 原来：path/query 存在**服务器级**变量里（pending_path_ 等），
    //       upgrade 和 open 之间可能插入别的连接的 upgrade，
    //       于是 A 连接会拿到 B 连接的路径。
    // 现在：元信息打包进 UserData，跟着 socket 走。
    {
        // 先建立一条 /meta?x=1 的连接，**保持不关**
        ws::WsClient a(base + "/meta?x=1");
        a.timeout(std::chrono::milliseconds(3000));
        check(a.connect(), "meta: 连接 A 成功", a.last_error());
        auto ma = a.recv(std::chrono::milliseconds(2000));
        check(ma && ma->payload == "path=/meta query=x=1",
              "meta: A 看到自己的 path/query",
              ma ? ma->payload : "(none)");

        // 再建立一条 /meta?x=2 的连接（此时 A 还在）
        ws::WsClient b(base + "/meta?x=2");
        b.timeout(std::chrono::milliseconds(3000));
        check(b.connect(), "meta: 连接 B 成功", b.last_error());
        auto mb = b.recv(std::chrono::milliseconds(2000));
        check(mb && mb->payload == "path=/meta query=x=2",
              "meta: B 看到自己的 path/query（没有串到 A 的）",
              mb ? mb->payload : "(none)");

        // A 再发一条消息 —— 路径必须还是 A 的
        check(a.send_text("ping"), "meta: A 发送成功");
        auto ma2 = a.recv(std::chrono::milliseconds(2000));
        check(ma2 && ma2->payload == "path=/meta msg=ping",
              "meta: A 的后续消息仍带着自己的 path",
              ma2 ? ma2->payload : "(none)");

        a.close();
        b.close();
    }

    srv.stop();
    th.join();

    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
