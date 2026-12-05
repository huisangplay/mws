// 访问日志接入 logger.hpp 的验证
//
// 关键点：mws_middleware.hpp **不** include logger.hpp ——
// 框架不替用户选日志方案。适配在 mws_logging.hpp 里（可选胶水）。
#include "mws.hpp"
#include "mws_logging.hpp"
#include "mws_middleware.hpp"
#include "logger.hpp"

int main() {
    // 初始化日志（控制台 + 文件）
    lg::init(lg::cfg().file("logs/access.log").level(lg::level::debug));

    mws::Server srv;
    // 访问日志接到 logger.hpp（而不是 stderr）
    mws::mw::access_log_to_logger(srv);

    srv.get("/api/x", [](const mws::Req&, mws::Res& res) {
        LOG_INFO("业务日志：处理 /api/x");
        res.text("ok");
    });

    LOG_INFO("服务器启动中...");
    srv.run("127.0.0.1", 38099);
    lg::flush();
    return 0;
}
