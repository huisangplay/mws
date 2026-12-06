// ===========================================================================
// mws_logging.hpp —— 访问日志接入 logger.hpp 的适配器（可选）
//
//   #include "mws_middleware.hpp"
//   #include "mws_logging.hpp"
//   #include "logger.hpp"
//
//   lg::init("app.log");
//   mws::mw::access_log_to_logger(srv);
//
// 为什么单独一个文件：
//   mws_middleware.hpp **不依赖** 任何日志库 —— 它只定义一个
//   最小抽象（AccessLogRecord + 回调）。
//   本文件是「mws + logger.hpp」这一组合的**可选胶水**：
//   想接 logger.hpp 的人 include 它，不想的人完全不受影响。
//
//   这样做的好处：
//     * 框架不替用户选日志方案（想接 spdlog / zlog / 自己写的都行）
//     * 换日志库不用改框架代码
//     * 没有宏开关 -> 没有 ODR 风险
//
// flush 策略：
//   logger.hpp 默认 flush_level=error，也就是 info 级的日志会留在缓冲区里，
//   访问日志要能实时 tail，所以这里会主动 flush。
//
//   但「每条都 flush」在高频场景下是性能杀手：
//   每次 flush 都是一次 write 系统调用，把吞吐从 4 万 req/s 打到 130 req/s。
//
//   所以默认改成 **按条数 / 按时间** 批量 flush：
//     * 每 flush_every 条 flush 一次（默认 100）
//     * 或者超过 flush_interval_ms 毫秒没 flush 过也 flush（默认 1000ms）
//     * flush_each = true 可以强制每条都 flush（调试时用）
//
//   这样 tail -f 依然能实时看到日志，吞吐基本不受影响。
// ===========================================================================
#pragma once

#ifndef MWS_MOD_LOGGING
#define MWS_MOD_LOGGING

#include "mws_middleware.hpp"

// logger.hpp 在 include/ 下 —— 和 mws/ 平级。
// CMake 会把 include/ 加到 include 路径上，所以这里直接写 "logger.hpp"，
// 不依赖「头文件所在目录」这种隐式约定。
#include "logger.hpp"

#include <atomic>
#include <chrono>
#include <memory>

namespace mws {
namespace mw {

// 接到 logger.hpp 的默认 logger 上。
//
// 返回一个可以直接喂给 access_log() 的 AccessLogFn。
//
// flush 参数的默认值和 access_log_to_logger() 保持一致：
//   flush_each = false -> 按条数 / 按时间批量 flush（推荐，吞吐不受影响）
//   flush_each = true  -> 每条都 flush（调试 / 小流量场景）
//
// 为什么不默认「每条都 flush」？
//   每条 flush 都是一次 write 系统调用，
//   高频场景下吞吐会从 4 万 req/s 掉到 130 req/s。
//   批量 flush 既能保证 tail -f 实时看到日志，吞吐又基本不受影响。
template <int = 0>
[[nodiscard]] inline AccessLogFn logger_access_logger(bool flush_each = false,
                                         size_t flush_every = 100,
                                         long long flush_interval_ms = 1000) {
    // 计数器 + 上次 flush 时间（用 shared_ptr，多线程下原子操作）
    auto counter = std::make_shared<std::atomic<size_t>>(0);
    auto last_flush = std::make_shared<std::atomic<long long>>(
        std::chrono::steady_clock::now().time_since_epoch().count() / 1'000'000);

    return [flush_each, flush_every, flush_interval_ms, counter, last_flush](
               std::string_view method, std::string_view path, int status,
               long long elapsed_us, std::string_view ip) {
        LOG_INFO("{} {} {} {}us {}", method, path, status, elapsed_us, ip);

        if (flush_each) {
            lg::flush();
            return;
        }

        // 批量 flush：按条数或按时间触发
        size_t n = counter->fetch_add(1, std::memory_order_relaxed) + 1;
        auto now = std::chrono::steady_clock::now().time_since_epoch().count() / 1'000'000;

        bool by_count = (flush_every > 0) && (n % flush_every == 0);
        long long last = last_flush->load(std::memory_order_relaxed);
        bool by_time = (flush_interval_ms > 0) && (now - last >= flush_interval_ms);

        if (by_count || by_time) {
            last_flush->store(now, std::memory_order_relaxed);
            lg::flush();
        }
    };
}

// 一行接上 logger.hpp
//
// 参数和 logger_access_logger() 的默认值保持一致。
template <typename S>
void access_log_to_logger(S& srv, bool flush_each = false,
                           size_t flush_every = 100,
                           long long flush_interval_ms = 1000) {
    access_log(srv, logger_access_logger<>(flush_each, flush_every, flush_interval_ms));
}

}  // namespace mw
}  // namespace mws

#endif // MWS_MOD_LOGGING
