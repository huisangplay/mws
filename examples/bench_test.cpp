// 基准测试专用：最小化 server，测 uWS 裸性能
#include "mws.hpp"

int main() {
    mws::Server srv;
    srv.get("/api/hello", [](const mws::Req&, mws::Res& res) {
        res.text("hello");
    });
    srv.run("127.0.0.1", 38085);
    return 0;
}
