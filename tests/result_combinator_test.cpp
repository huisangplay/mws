// ===========================================================================
// Result<T> 的组合子（transform / and_then）测试
//
// ⚠️ 回归背景：
//    Result<T> 以前有个 map()：
//        template <typename U>
//        requires(std::is_void_v<T> && !std::is_void_v<U>)
//        Result<U> map() const { ... }
//    它是**永远调不到的死代码** ——
//      * requires 要求 T 是 void
//      * 但 Result<void> 是独立的 class 特化体，里面没有 map
//      * 于是 Result<T>(T!=void) 上 map 不存在，Result<void> 上也不存在
//    而且就算能调，成功分支 `return Result<U>{}` 也会**丢弃原值**。
//
// 现在换成语义正确的 transform() / and_then()。
// ===========================================================================
#include "mws/mws_result.hpp"

#include <cstdio>
#include <string>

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

struct User {
    int id;
    std::string name;
};

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    // ---- transform：成功时转换值 ----
    std::printf("== transform ==\n");
    {
        Result<User> r{User{42, "alice"}};

        auto s = r.transform([](const User& u) { return u.name; });
        check(s.ok(), "transform: 成功态保持成功");
        check(s.ok() && s.value() == "alice", "transform: 值被正确转换",
              s.ok() ? s.value() : "");

        // 类型确实是 Result<std::string>
        static_assert(std::is_same_v<decltype(s), Result<std::string>>,
                      "transform 的返回类型应为 Result<U>");
    }

    // ---- transform：失败时错误透传 ----
    {
        Result<User> r{Fail<User>(404, "USER_NOT_FOUND", "not found")};

        auto s = r.transform([](const User& u) { return u.name; });
        check(!s.ok(), "transform: 失败态保持失败");
        check(s.status() == 404, "transform: 状态码透传",
              std::to_string(s.status()));
        check(s.code() == "USER_NOT_FOUND", "transform: 错误码透传", s.code());
        check(s.message() == "not found", "transform: 消息透传", s.message());
    }

    // ---- transform：lambda 没被调用（失败时短路）----
    {
        Result<User> r{Fail<User>(500, "X", "x")};
        bool called = false;
        auto s = r.transform([&](const User&) {
            called = true;
            return std::string("never");
        });
        check(!called, "transform: 失败时不调用 lambda");
        check(!s.ok(), "transform: 失败时不调用 lambda（结果仍失败）");
    }

    // ---- transform：支持改变类型（不是 string -> string）----
    {
        Result<User> r{User{7, "bob"}};
        auto n = r.transform([](const User& u) { return u.id * 2; });
        check(n.ok() && n.value() == 14, "transform: 改变值类型 (User -> int)",
              n.ok() ? std::to_string(n.value()) : "");
    }

    // ---- and_then：链式处理 ----
    std::printf("== and_then ==\n");
    {
        Result<User> r{User{1, "carol"}};

        auto s = r.and_then([](const User& u) -> Result<std::string> {
            return Ok(u.name + "!");
        });
        check(s.ok(), "and_then: 成功");
        check(s.ok() && s.value() == "carol!", "and_then: 链式结果",
              s.ok() ? s.value() : "");
    }

    // ---- and_then：失败时短路，返回原始错误 ----
    {
        Result<User> r{Fail<User>(403, "FORBIDDEN", "no")};

        bool called = false;
        auto s = r.and_then([&](const User&) -> Result<std::string> {
            called = true;
            return Ok(std::string("never"));
        });
        check(!called, "and_then: 失败时不调用 lambda");
        check(!s.ok(), "and_then: 失败态保持失败");
        check(s.status() == 403, "and_then: 原始错误透传",
              std::to_string(s.status()));
        check(s.code() == "FORBIDDEN", "and_then: 原始错误码透传", s.code());
    }

    // ---- Result<void> 的 transform：保持原状 ----
    std::printf("== Result<void>::transform ==\n");
    {
        Result<void> ok;
        auto s = ok.transform([](const void*) {});
        check(s.ok(), "Result<void>::transform: 成功仍是成功");

        Result<void> bad{Fail<void>(404, "NF", "nf")};
        auto t = bad.transform([](const void*) {});
        check(!t.ok(), "Result<void>::transform: 失败仍是失败");
        check(t.status() == 404, "Result<void>::transform: 错误透传",
              std::to_string(t.status()));
    }

    // ---- 默认态的语义（两个类型故意相反）----
    std::printf("== 默认构造的语义 ==\n");
    {
        Result<int> a;      // 默认 = 失败（没给值 -> 当成出错）
        Result<void> b;     // 默认 = 成功（没值 -> 什么都不做）
        check(!a.ok(), "Result<int> 默认构造 = 失败");
        check(b.ok(), "Result<void> 默认构造 = 成功");
    }

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
