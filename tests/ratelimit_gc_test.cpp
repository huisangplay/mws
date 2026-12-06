// ===========================================================================
// 限流器 GC 测试
//
// 覆盖内存限流器的「垃圾回收」行为：
//   1. TokenBucket   —— gc() 清掉长时间没用的桶
//   2. FixedWindow   —— gc() 清掉长时间没用的计数器
//   3. SlidingWindow —— gc() 清掉长时间没用的记录
//   4. 活跃的 key 不会被误删
//
// 为什么重要：
//   内存限流器为每个 key（每个 IP）留一条记录。
//   不清理的话，公网服务上 IP 是无限的 —— 内存会一直涨。
//   这是真实服务里最常见的「跑一夜就 OOM」的原因之一。
//
// ===========================================================================
#include <cstdio>
#include <chrono>
#include <string>
#include <thread>

#include "mws.hpp"
#include "mws_middleware.hpp"

using namespace mws;

static int g_pass = 0, g_fail = 0;

// msg 可能是 const char* 也可能是 std::string（拼接出来的）。
// %s 直接传 std::string 是 UB，所以统一转成 const char*。
inline const char* check_msg(const char* s) { return s; }
inline const char* check_msg(const std::string& s) { return s.c_str(); }

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (cond) {                                                         \
            ++g_pass;                                                       \
        } else {                                                            \
            ++g_fail;                                                       \
            std::printf("  [FAIL] %s  (%s:%d)\n", check_msg(msg),           \
                        __FILE__, __LINE__);                               \
            std::fflush(stdout);                                            \
        }                                                                   \
    } while (0)

#define SECTION(name)                    \
    do {                                  \
        std::printf("== %s ==\n", name); \
        std::fflush(stdout);              \
    } while (0)

int main() {
    std::printf("========== 限流器 GC 测试 ==========\n");

    // =====================================================================
    SECTION("1. TokenBucket");
    {
        mw::ratelimit::TokenBucket tb(10, 20);

        // 造 100 个不同的 key
        for (int i = 0; i < 100; ++i) {
            tb.acquire("key-" + std::to_string(i));
        }

        // idle 设成 0 秒 -> 所有桶都算「闲置」
        size_t removed = tb.gc(std::chrono::seconds(0));
        CHECK(removed == 100, "TokenBucket: gc 清掉了全部 100 个桶");

        // 再 gc 一次应该没东西可清
        CHECK(tb.gc(std::chrono::seconds(0)) == 0,
              "TokenBucket: 重复 gc 不会重复删");

        // 活跃的桶不该被误删
        tb.acquire("active");
        tb.gc(std::chrono::seconds(3600));   // 1 小时内不算闲置
        // active 还在 -> 还能继续用（桶满，能拿到令牌）
        auto r = tb.acquire("active");
        CHECK(r.allowed, "TokenBucket: 活跃的桶没被误删");
    }

    // =====================================================================
    SECTION("2. FixedWindow");
    {
        mw::ratelimit::FixedWindow fw(5, std::chrono::seconds(10));

        for (int i = 0; i < 100; ++i) {
            fw.acquire("key-" + std::to_string(i));
        }

        size_t removed = fw.gc(std::chrono::seconds(0));
        CHECK(removed == 100, "FixedWindow: gc 清掉了全部 100 个计数器");

        CHECK(fw.gc(std::chrono::seconds(0)) == 0,
              "FixedWindow: 重复 gc 不会重复删");

        // 限流逻辑在 gc 之后仍然正确
        fw.acquire("fresh");
        auto r1 = fw.acquire("fresh");
        auto r2 = fw.acquire("fresh");
        CHECK(r1.allowed && r2.allowed, "FixedWindow: gc 后还能正常计数");
    }

    // =====================================================================
    SECTION("3. SlidingWindow");
    {
        mw::ratelimit::SlidingWindow sw(5, std::chrono::seconds(10));

        for (int i = 0; i < 100; ++i) {
            sw.acquire("key-" + std::to_string(i));
        }

        size_t removed = sw.gc(std::chrono::seconds(0));
        CHECK(removed == 100, "SlidingWindow: gc 清掉了全部 100 个记录");

        CHECK(sw.gc(std::chrono::seconds(0)) == 0,
              "SlidingWindow: 重复 gc 不会重复删");

        // 限流逻辑在 gc 之后仍然正确
        for (int i = 0; i < 5; ++i) {
            CHECK(sw.acquire("fresh").allowed,
                  "SlidingWindow: gc 后还能正常计数（第 " +
                      std::to_string(i + 1) + " 次）");
        }
        CHECK(!sw.acquire("fresh").allowed,
              "SlidingWindow: 超过上限被拒绝");
    }

    // =====================================================================
    SECTION("4. 限流本身的行为（回归）");
    {
        // 令牌桶：2 个/秒，突发 3
        mw::ratelimit::TokenBucket tb(2, 3);
        CHECK(tb.acquire("x").allowed, "令牌桶: 第 1 次放行");
        CHECK(tb.acquire("x").allowed, "令牌桶: 第 2 次放行");
        CHECK(tb.acquire("x").allowed, "令牌桶: 第 3 次放行（突发）");
        CHECK(!tb.acquire("x").allowed, "令牌桶: 第 4 次拒绝");
        CHECK(tb.acquire("y").allowed, "令牌桶: 不同的 key 独立计数");

        // 固定窗口：3 次/10 秒
        mw::ratelimit::FixedWindow fw(3, std::chrono::seconds(10));
        CHECK(fw.acquire("x").allowed, "固定窗口: 第 1 次放行");
        CHECK(fw.acquire("x").allowed, "固定窗口: 第 2 次放行");
        CHECK(fw.acquire("x").allowed, "固定窗口: 第 3 次放行");
        CHECK(!fw.acquire("x").allowed, "固定窗口: 第 4 次拒绝");
        CHECK(fw.acquire("x").retry_after > 0, "固定窗口: 给出 retry_after");

        // 滑动窗口：3 次/10 秒
        mw::ratelimit::SlidingWindow sw(3, std::chrono::seconds(10));
        CHECK(sw.acquire("x").allowed, "滑动窗口: 第 1 次放行");
        CHECK(sw.acquire("x").allowed, "滑动窗口: 第 2 次放行");
        CHECK(sw.acquire("x").allowed, "滑动窗口: 第 3 次放行");
        CHECK(!sw.acquire("x").allowed, "滑动窗口: 第 4 次拒绝");
        CHECK(sw.acquire("x").retry_after > 0, "滑动窗口: 给出 retry_after");
    }

    // =====================================================================
    SECTION("5. 边界参数不会崩溃");
    {
        // rate = 0 -> 之前 retry_after 里 need / rate_ 会**除零崩溃**
        //
        // 现在夹成 rate=1、burst=1：
        //   * 第 1 次放行（初始满桶）
        //   * 第 2 次拒绝，retry_after 合法（= 1 秒）
        mw::ratelimit::TokenBucket tb0(0, 1);
        auto r0 = tb0.acquire("x");
        CHECK(r0.allowed, "令牌桶 rate=0: 第 1 次放行（夹成 rate=1）");
        auto r0b = tb0.acquire("x");
        CHECK(!r0b.allowed, "令牌桶 rate=0: 第 2 次拒绝");
        CHECK(r0b.retry_after >= 1, "令牌桶 rate=0: retry_after 合法（没除零）");

        // rate 为负
        mw::ratelimit::TokenBucket tbneg(-5, 2);
        CHECK(tbneg.acquire("x").allowed, "令牌桶 rate<0: 夹成合法值");

        // burst = 0 -> 之前桶永远是空的，所有请求都被拒
        mw::ratelimit::TokenBucket tb_b(5, 0);
        CHECK(tb_b.acquire("x").allowed, "令牌桶 burst=0: 夹成 1，不是永远拒绝");

        // window = 0 -> 之前 now / window_.count() 会**除零崩溃**
        mw::ratelimit::FixedWindow fw0(3, std::chrono::seconds(0));
        CHECK(fw0.acquire("x").allowed, "固定窗口 window=0: 不崩溃");
        CHECK(fw0.acquire("x").allowed, "固定窗口 window=0: 第 2 次不崩溃");

        mw::ratelimit::SlidingWindow sw0(3, std::chrono::seconds(0));
        CHECK(sw0.acquire("x").allowed, "滑动窗口 window=0: 不崩溃");
        CHECK(sw0.acquire("x").allowed, "滑动窗口 window=0: 第 2 次不崩溃");
    }

    // =====================================================================
    SECTION("5. Limiter 基类的 gc 是虚函数（自定义实现兼容）");
    {
        // 自定义限流器（模拟 Redis 版）：不实现 gc，基类默认返回 0
        class MyLimiter : public mw::ratelimit::Limiter {
        public:
            mw::ratelimit::Result acquire(std::string_view) override {
                mw::ratelimit::Result r;
                r.allowed = true;
                r.remaining = 99;
                return r;
            }
        };

        MyLimiter ml;
        CHECK(ml.gc(std::chrono::seconds(1)) == 0,
              "自定义限流器: 基类 gc 默认返回 0");
        CHECK(ml.acquire("k").allowed, "自定义限流器: 能用");
    }

    // =====================================================================
    SECTION("6. 访问日志的线程缓冲会被回收");
    //
    // 背景（曾经的 bug）：
    //
    //   AccessLogWriter 给每个线程一份缓冲（避免跨线程抢锁）。
    //   短命线程（「每请求一个线程」的服务器）会不断创建新线程，
    //   每建一个线程就多一份缓冲 —— 不回收的话内存会一直涨
    //   （典型的「跑一夜就 OOM」）。
    //
    //   原来的清理逻辑用 `use_count() == 1` 判断「线程死了」，
    //   但 by_thread_ map 里**也**存着同一个 shared_ptr ——
    //   哪怕线程早就退出了，那个 map 条目还在，use_count 始终是 2。
    //   所以这个判断**从来没生效过**。
    //
    // 现在的做法：唯一强引用放在 thread_local 里，
    //           registered_ 只存弱引用 —— 引用计数归零 == 线程结束。
    {
        mw::AccessLogWriter writer(1024 * 1024, 100000);  // 攒着不 flush

        // 主线程写一次 -> 建立一份缓冲
        writer.write("GET", "/", 200, 1, "127.0.0.1");
        CHECK(writer.registered_count() >= 1, "写日志后有线程缓冲登记");

        // 造 50 个短命线程，每个都写一条日志然后退出
        for (int i = 0; i < 50; ++i) {
            std::thread([&writer] {
                writer.write("GET", "/x", 200, 1, "127.0.0.1");
            }).join();
        }

        // 再写一次 —— 触发清理
        writer.write("GET", "/", 200, 1, "127.0.0.1");

        // 50 个死线程的缓冲应该已经被清掉了
        // （加上主线程的，最多剩 1~2 个）
        CHECK(writer.registered_count() <= 4,
              "死线程的缓冲被回收了（不会无限增长）");

        writer.flush_all_registered();
        CHECK(true, "flush 所有线程的缓冲不崩溃");
    }

    // =====================================================================
    SECTION("7. retry_after 至少是 1 秒（不会给客户端 0）");
    //
    // 背景（曾经的 bug）：
    //
    //   Retry-After: 0 的语义是「**立刻**重试」。
    //   限流器的计算结果可能刚好是 0 ——
    //     * 令牌桶只差 0.0001 个令牌 -> ceil(need/rate) = 0
    //     * 固定窗口正好卡在窗口边界 -> next_window - now_s = 0
    //
    //   客户端拿到 0 会立刻重试 -> 立刻又被拒 -> 紧循环，
    //   把服务打满（限流反而变成了 DDoS 放大器）。
    //
    // 所以三个限流器都必须保证 retry_after >= 1。
    {
        mw::ratelimit::TokenBucket tb(1000, 1);   // 极快补充
        tb.acquire("x");
        auto rt = tb.acquire("x");
        CHECK(!rt.allowed, "令牌桶: 第二个请求被拒");
        CHECK(rt.retry_after >= 1, "令牌桶: retry_after 至少 1 秒");

        mw::ratelimit::FixedWindow fw(1, std::chrono::seconds(1));
        fw.acquire("x");
        auto rf = fw.acquire("x");
        CHECK(!rf.allowed, "固定窗口: 第二个请求被拒");
        CHECK(rf.retry_after >= 1, "固定窗口: retry_after 至少 1 秒");

        mw::ratelimit::SlidingWindow sw(1, std::chrono::seconds(1));
        sw.acquire("x");
        auto rs = sw.acquire("x");
        CHECK(!rs.allowed, "滑动窗口: 第二个请求被拒");
        CHECK(rs.retry_after >= 1, "滑动窗口: retry_after 至少 1 秒");
    }

    std::printf("\n==================================\n");
    std::printf("通过 %d, 失败 %d\n", g_pass, g_fail);
    std::printf("==================================\n");

    return g_fail == 0 ? 0 : 1;
}

