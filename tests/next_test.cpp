// Next 的 std::function 构造 / 拷贝 / 移动路径回归测试
//
// 曾经的 bug（两个）：
//
//   1) Next(std::function<void()> fn) 从没给 ctx_ 赋值，
//      而 invoke_std 把 ctx_ 当 std::function* 解引用
//      -> 空指针解引用 -> 崩溃。
//
//   2) 编译器自动生成的拷贝/移动构造把 ctx_ 原样复制，
//      于是新对象的 ctx_ 指向**源对象**的 std_fn_：
//        * 源对象被 move 走 -> std_fn_ 为空 -> bad_function_call
//        * 源对象析构     -> 悬垂指针
#include "mws/mws.hpp"

#include <cstdio>
#include <functional>
#include <utility>

static int g_pass = 0, g_fail = 0;
static void check(bool c, const std::string& n) {
    if (c) { ++g_pass; printf("  [PASS] %s\n", n.c_str()); }
    else { ++g_fail; printf("  [FAIL] %s\n", n.c_str()); }
    fflush(stdout);
}

int main() {
    // 1. 空 std::function -> operator bool() == false，调用不崩
    {
        mws::Next n{std::function<void()>{}};
        check(!static_cast<bool>(n), "空 std::function -> !n");
        n();  // 必须不崩
        check(true, "空 std::function 调用不崩");
    }

    // 2. 有内容的 std::function -> 能被调用
    {
        int called = 0;
        mws::Next n{[&called]() { ++called; }};
        check(static_cast<bool>(n), "有内容的 std::function -> n");
        n();
        check(called == 1, "std::function 被调用一次");
        n();
        check(called == 2, "std::function 被调用两次");
    }

    // 3. 默认构造的 Next -> 调用不崩
    {
        mws::Next n;
        check(!static_cast<bool>(n), "默认构造 -> !n");
        n();
        check(true, "默认构造调用不崩");
    }

    // 4. 移动语义（曾经的 bad_function_call）
    {
        int called = 0;
        mws::Next a{[&called]() { ++called; }};
        mws::Next b{std::move(a)};
        b();
        check(called == 1, "移动后仍能调用");
        b();
        check(called == 2, "移动后能调用第二次");
    }

    // 5. 拷贝语义（ctx_ 必须重新指向自己的 std_fn_）
    {
        int called = 0;
        mws::Next a{[&called]() { ++called; }};
        mws::Next b{a};                 // 拷贝
        b();
        check(called == 1, "拷贝后能调用");
        // 源对象析构后（下面作用域结束），拷贝对象仍要能用
        {
            mws::Next c{a};
            a = mws::Next{};            // 把源对象掏空
            c();
            check(called == 2, "源对象被掏空后，拷贝对象仍能调用");
        }
    }

    // 6. 拷贝赋值
    {
        int called = 0;
        mws::Next a;
        mws::Next b{[&called]() { ++called; }};
        a = b;
        a();
        check(called == 1, "拷贝赋值后能调用");
    }

    // 7. 移动赋值
    {
        int called = 0;
        mws::Next a;
        mws::Next b{[&called]() { ++called; }};
        a = std::move(b);
        a();
        check(called == 1, "移动赋值后能调用");
    }

    // 8. 内部版本（void* + 函数指针）：拷贝应当原样保留 ctx
    {
        int x = 42;
        auto fn = [](void* p) { *static_cast<int*>(p) = 99; };
        mws::Next n{&x, fn};
        check(static_cast<bool>(n), "内部版本 -> n");
        n();
        check(x == 99, "内部版本调用生效");
        mws::Next n2{n};
        x = 0;
        n2();
        check(x == 99, "内部版本拷贝后仍生效");
    }

    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    fflush(stdout);
    return g_fail == 0 ? 0 : 1;
}
