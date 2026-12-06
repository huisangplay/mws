// ===========================================================================
// logger 的 sink 管理测试（add_sink / remove_sink / clear_sinks）
//
// ⚠️ 背景：
//    remove_sink() 原来手写 erase(remove(...))，改造为 std::erase_if（C++20）。
//    这个改动没有测试覆盖 —— 手写版一旦写错迭代器范围就是 UB，
//    而 std::erase_if 没有这种失配空间。
//
//    这个测试同时验证 remove_sink 的**语义没变**：
//      * 删掉指定的 sink，其它 sink 不受影响
//      * 删不存在的 sink 是**无操作**（不是报错，也不影响其它 sink）
//      * 同一个 sink 加两次，remove 一次后还剩一个（remove 删的是**全部**匹配项）
//      * 写时复制（copy-on-write）：remove 后，旧快照仍然有效
//
// ⚠️ 特别注意「删不存在的 sink」这条：
//    手写 erase(remove(...)) 在找不到时会把 end() 当作返回值传给 erase，
//    而 std::erase_if 内部用的是 forward_iterator 语义 ——
//    两者行为必须一致（都应该是无操作）。
// ===========================================================================
#include "logger.hpp"

#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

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

// 计数 sink —— 记录一共收到了多少条日志
class counting_sink final : public lg::sink {
public:
    explicit counting_sink(lg::level lv = lg::level::trace) : lg::sink(lv) {}
    void log(lg::level, std::string_view) override { ++count_; }
    int count_ = 0;
};

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    // ------------------------------------------------------------------
    // 1. add_sink / sinks() 基本行为
    // ------------------------------------------------------------------
    std::printf("== add_sink / sinks ==\n");
    {
        lg::logger lg1("t", lg::level::trace);
        check(lg1.sinks().empty(), "初始没有 sink");

        auto a = std::make_shared<counting_sink>();
        auto b = std::make_shared<counting_sink>();

        lg1.add_sink(a);
        check(lg1.sinks().size() == 1, "add_sink 后有 1 个 sink");
        check(lg1.sinks()[0] == a, "add_sink 的 sink 是同一个对象");

        lg1.add_sink(b);
        check(lg1.sinks().size() == 2, "再 add_sink 后有 2 个 sink");

        // 顺序：后加的在后面（写时复制是追加语义）
        check(lg1.sinks()[0] == a, "顺序：a 在前");
        check(lg1.sinks()[1] == b, "顺序：b 在后");

        // 传 nullptr 应该被忽略
        lg1.add_sink(nullptr);
        check(lg1.sinks().size() == 2, "add_sink(nullptr) 是无操作");
    }

    // ------------------------------------------------------------------
    // 2. remove_sink —— 核心路径（std::erase_if 改造处）
    // ------------------------------------------------------------------
    std::printf("== remove_sink ==\n");
    {
        lg::logger lg1("t", lg::level::trace);
        auto a = std::make_shared<counting_sink>();
        auto b = std::make_shared<counting_sink>();
        auto c = std::make_shared<counting_sink>();

        lg1.add_sink(a);
        lg1.add_sink(b);
        lg1.add_sink(c);
        check(lg1.sinks().size() == 3, "初始 3 个 sink");

        // 删中间那个
        lg1.remove_sink(b);
        check(lg1.sinks().size() == 2, "remove_sink 后剩 2 个");
        check(lg1.sinks()[0] == a, "remove_sink: 剩下的 a 顺序不变");
        check(lg1.sinks()[1] == c, "remove_sink: 剩下的 c 顺序不变");

        // 确认被删的真的不在列表里
        bool found_b = false;
        for (const auto& s : lg1.sinks()) {
            if (s == b) found_b = true;
        }
        check(!found_b, "remove_sink: b 已不在列表中");

        // 删头部
        lg1.remove_sink(a);
        check(lg1.sinks().size() == 1, "删头部后剩 1 个");
        check(lg1.sinks()[0] == c, "删头部后 c 还在");

        // 删尾部
        lg1.remove_sink(c);
        check(lg1.sinks().empty(), "删完后列表为空");
    }

    // ------------------------------------------------------------------
    // 3. remove_sink 删不存在的 sink —— 必须是**无操作**
    // ------------------------------------------------------------------
    std::printf("== remove_sink（不存在的） ==\n");
    {
        lg::logger lg1("t", lg::level::trace);
        auto a = std::make_shared<counting_sink>();
        auto ghost = std::make_shared<counting_sink>();

        lg1.add_sink(a);

        // 删一个从没加过的 sink
        lg1.remove_sink(ghost);
        check(lg1.sinks().size() == 1, "删不存在的 sink: 列表不变");
        check(lg1.sinks()[0] == a, "删不存在的 sink: a 还在");

        // 在空列表上删
        lg::logger lg2("t", lg::level::trace);
        lg2.remove_sink(ghost);
        check(lg2.sinks().empty(), "空列表上 remove_sink 是无操作");

        // 重复删同一个（第二次已经不在列表里）
        lg1.remove_sink(a);
        check(lg1.sinks().empty(), "第一次 remove 成功");
        lg1.remove_sink(a);
        check(lg1.sinks().empty(), "重复 remove 是无操作");
    }

    // ------------------------------------------------------------------
    // 4. 同一个 sink 加两次 —— remove 会删掉**全部**匹配项
    // ------------------------------------------------------------------
    std::printf("== 重复 add 同一个 sink ==\n");
    {
        lg::logger lg1("t", lg::level::trace);
        auto a = std::make_shared<counting_sink>();

        lg1.add_sink(a);
        lg1.add_sink(a);
        check(lg1.sinks().size() == 2, "同一个 sink 加两次 -> 2 个条目");

        lg1.remove_sink(a);
        // erase_if 删掉所有匹配项 -> 应该是 0
        check(lg1.sinks().empty(),
              "remove_sink 删掉全部匹配项（不是只删一个）");
    }

    // ------------------------------------------------------------------
    // 5. 写时复制：remove 之后旧快照仍然有效
    // ------------------------------------------------------------------
    std::printf("== 写时复制（copy-on-write） ==\n");
    {
        lg::logger lg1("t", lg::level::trace);
        auto a = std::make_shared<counting_sink>();
        auto b = std::make_shared<counting_sink>();

        lg1.add_sink(a);
        lg1.add_sink(b);

        // 先拿一份快照
        auto snapshot = lg1.sinks();
        check(snapshot.size() == 2, "快照有 2 个 sink");

        // 改列表
        lg1.remove_sink(b);
        check(lg1.sinks().size() == 1, "当前列表剩 1 个");
        check(snapshot.size() == 2,
              "旧快照不受影响（仍然是 2 个）—— 写时复制");
        check(snapshot[1] == b, "旧快照里的 sink 仍然有效");
    }

    // ------------------------------------------------------------------
    // 6. clear_sinks
    // ------------------------------------------------------------------
    std::printf("== clear_sinks ==\n");
    {
        lg::logger lg1("t", lg::level::trace);
        auto a = std::make_shared<counting_sink>();
        lg1.add_sink(a);
        check(lg1.sinks().size() == 1, "clear 前有 1 个");

        lg1.clear_sinks();
        check(lg1.sinks().empty(), "clear_sinks 后为空");

        // clear 之后还能继续加
        lg1.add_sink(a);
        check(lg1.sinks().size() == 1, "clear 后仍可 add_sink");
    }

    // ------------------------------------------------------------------
    // 7. 端到端：remove 掉的 sink 不再收到日志
    // ------------------------------------------------------------------
    std::printf("== 端到端：被移除的 sink 不再收日志 ==\n");
    {
        lg::logger lg1("t", lg::level::trace);
        auto a = std::make_shared<counting_sink>();
        auto b = std::make_shared<counting_sink>();

        lg1.add_sink(a);
        lg1.add_sink(b);

        lg1.info("hello");
        check(a->count_ == 1, "a 收到了 1 条");
        check(b->count_ == 1, "b 收到了 1 条");

        lg1.remove_sink(b);
        lg1.info("world");

        check(a->count_ == 2, "a 收到了 2 条");
        check(b->count_ == 1, "b 被移除后不再收日志（仍是 1 条）");
    }

    std::printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
