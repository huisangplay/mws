// 最小服务端 —— 只为验证「服务端本身能不能正常响应」
#include "mws/mws.hpp"
#include <cstdio>

int main(int argc, char** argv) {
    const char* host = (argc > 1) ? argv[1] : "127.0.0.1";
    const int port_arg = (argc > 2) ? std::atoi(argv[2]) : 18098;
    // 端口是 uint16_t（0..65535）—— 夹一下，避免溢出成负数。
    const uint16_t port = (port_arg > 0 && port_arg <= 65535)
                              ? static_cast<uint16_t>(port_arg)
                              : 18098;

    mws::Server srv;
    srv.get("/ping", [](const mws::Req&, mws::Res& res) {
        res.header("content-type", "text/plain");
        res.write("pong");
        res.end_stream();   // ⚠️ write() 是流式接口，必须配对 end_stream()
    });
    srv.get("/json", [](const mws::Req&, mws::Res& res) {
        res.json_raw(R"({"ok":true})");
    });
    std::printf("[min_srv] listening on %s:%d\n", host, port);
    std::fflush(stdout);
    srv.run(host, port);
    return 0;
}
