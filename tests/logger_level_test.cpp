// ===========================================================================
// logger 的 level 枚举 <-> 整数转换测试（std::to_underlying 改造）
//
// ⚠️ 背景：
//    改造前用 static_cast<int>(lv) 把 level 转成整数存进 std::atomic<int>。
//    问题：
//      * static_cast<int> 把目标类型**硬编码**成 int。
//        如果以后 level 的底层类型变了（比如 enum class level : uint8_t
//        省内存），static_cast<int> 会静默扩宽 —— 而 to_underlying
//        返回**精确的**底层类型，不会。
//      * static_cast<std::size_t>(lv) 做数组下标时，读起来像是
//        「level 本来就是 size_t」，容易误解。
//
//    现在统一用 std::to_underlying（C++23）。
//
// 这个测试同时验证：**改造后 level 的语义没变**（等级比较、名字映射、
// 字符串解析、sink 过滤全部照旧）。
// ===========================================================================
#include "logger.hpp"

#include <cstdio>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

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

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    // ------------------------------------------------------------------
    // 1. to_underlying 返回精确的底层类型
    // ------------------------------------------------------------------
    std::printf("== to_underlying 的类型正确性 ==\n");
    {
        static_assert(std::is_same_v<std::underlying_type_t<lg::level>, int>,
                      "level 的底层类型应该是 int");
        static_assert(
            std::is_same_v<decltype(std::to_underlying(lg::level::info)), int>,
            "to_underlying(level) 应该返回 underlying_type_t<level>");

        // 数值没变
        check(std::to_underlying(lg::level::trace) == 0, "trace == 0");
        check(std::to_underlying(lg::level::debug) == 1, "debug == 1");
        check(std::to_underlying(lg::level::info) == 2, "info == 2");
        check(std::to_underlying(lg::level::warn) == 3, "warn == 3");
        check(std::to_underlying(lg::level::error) == 4, "error == 4");
        check(std::to_underlying(lg::level::critical) == 5, "critical == 5");
        check(std::to_underlying(lg::level::off) == 6, "off == 6");

        // 严格递增（等级比较依赖这个）
        check(std::to_underlying(lg::level::warn) >
                  std::to_underlying(lg::level::info),
              "等级严格递增");
    }

    // ------------------------------------------------------------------
    // 2. 名字映射没变
    // ------------------------------------------------------------------
    std::printf("== 名字映射 ==\n");
    {
        check(lg::to_string(lg::level::trace) == "trace", "to_string(trace)");
        check(lg::to_string(lg::level::info) == "info", "to_string(info)");
        check(lg::to_string(lg::level::off) == "off", "to_string(off)");

        check(lg::to_short_string(lg::level::info) == "I",
              "to_short_string(info)");
        check(lg::to_short_string(lg::level::error) == "E",
              "to_short_string(error)");
    }

    // ------------------------------------------------------------------
    // 3. 字符串解析没变
    // ------------------------------------------------------------------
    std::printf("== 字符串解析 ==\n");
    {
        auto v = lg::try_level_from_string("warn");
        check(v.has_value() && *v == lg::level::warn, "解析 'warn'");
        check(lg::try_level_from_string("WARN").has_value(),
              "解析 'WARN'（不区分大小写）");
        check(lg::try_level_from_string("E").value_or(lg::level::off) ==
                  lg::level::error,
              "解析首字母 'E'");
        check(!lg::try_level_from_string("nope").has_value(),
              "解析非法字符串返回 nullopt");
        check(lg::level_from_string("nope", lg::level::error) ==
                  lg::level::error,
              "level_from_string 用 fallback");
    }

    // ------------------------------------------------------------------
    // 4. sink 的等级过滤没变
    // ------------------------------------------------------------------
    std::printf("== sink 等级过滤 ==\n");
    {
        // 一个记录收到的等级的空 sink
        class rec_sink final : public lg::sink {
        public:
            explicit rec_sink(lg::level lv) : lg::sink(lv) {}
            void log(lg::level lv, std::string_view) override {
                last_ = lv;
                count_++;
            }
            lg::level last_ = lg::level::trace;
            int count_ = 0;
        };

        auto s = std::make_shared<rec_sink>(lg::level::warn);
        check(s->get_level() == lg::level::warn, "sink: get_level 正确");

        check(!s->should_log(lg::level::info), "sink: info 被 warn 级别过滤");
        check(s->should_log(lg::level::warn), "sink: warn 通过");
        check(s->should_log(lg::level::error), "sink: error 通过");

        // off 是「全部关闭」
        auto s2 = std::make_shared<rec_sink>(lg::level::off);
        check(!s2->should_log(lg::level::error),
              "sink: off 级别连 error 都不过");
        check(!s2->should_log(lg::level::off), "sink: off 级别自己也不过");

        // set_level 之后行为跟着变
        s->set_level(lg::level::debug);
        check(s->get_level() == lg::level::debug, "sink: set_level 生效");
        check(s->should_log(lg::level::info), "sink: 改级别后 info 通过");
    }

    // ------------------------------------------------------------------
    // 5. logger 的等级过滤没变
    // ------------------------------------------------------------------
    std::printf("== logger 等级过滤 ==\n");
    {
        lg::logger lg1("t", lg::level::info);
        check(lg1.get_level() == lg::level::info, "logger: get_level 正确");
        check(lg1.should_log(lg::level::info), "logger: info 通过");
        check(lg1.should_log(lg::level::error), "logger: error 通过");
        check(!lg1.should_log(lg::level::debug), "logger: debug 被过滤");

        lg1.set_level(lg::level::trace);
        check(lg1.get_level() == lg::level::trace, "logger: set_level 生效");
        check(lg1.should_log(lg::level::debug), "logger: 改级别后 debug 通过");
    }

    // ------------------------------------------------------------------
    // 6. flush_level 没变
    // ------------------------------------------------------------------
    std::printf("== flush_level ==\n");
    {
        lg::logger lg1("t", lg::level::info);
        check(lg1.flush_level() == lg::level::error,
              "logger: 默认 flush_level 是 error");
        lg1.set_flush_level(lg::level::warn);
        check(lg1.flush_level() == lg::level::warn,
              "logger: set_flush_level 生效");
    }

    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
