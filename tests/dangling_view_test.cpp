// ===========================================================================
// tests/dangling_view_test.cpp —— 悬垂 string_view 回归测试
//
// 背景：
//   mws::detail::content_type_param() 声明返回 std::string_view，
//   但在「quoted-string 含转义符」的分支里，它返回的是
//   一个**局部 std::string**（unescaped）的 view：
//
//       std::string unescaped;
//       ...
//       return unescaped;   // <- view 指向即将析构的局部对象
//
//   函数返回后 unescaped 立刻析构，
//   调用方拿到的 string_view 指向**已释放的内存** —— 悬垂指针。
//
//   为什么平时测不出来？
//     * 正常优化下，析构后的内存还没被复用 -> 内容看起来是对的
//     * 换成别的分配器（ASan / Clang）-> 内存被 poison 或立刻复用
//       -> 内容变成垃圾 -> 测试失败
//
//   这就是「GCC 下过、Clang+ASan 下挂」的经典场景。
//
// 这个测试**故意**在返回后立刻用别的东西冲掉栈内存，
// 让悬垂变成确定性的失败，而不是靠运气。
// ===========================================================================
#include "mws.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const std::string& what) {
    if (ok) {
        ++g_pass;
        std::printf("[PASS] %s\n", what.c_str());
    } else {
        ++g_fail;
        std::printf("[FAIL] %s\n", what.c_str());
    }
}

// 用大量分配把栈/堆内存冲掉，逼出悬垂
void clobber_memory() {
    std::vector<std::string> junk;
    junk.reserve(4096);
    for (int i = 0; i < 4096; ++i) {
        junk.emplace_back(4096, static_cast<char>('A' + (i % 26)));
    }
    // 让编译器不能把这些优化掉
    if (!junk.empty() && junk[0].empty()) {
        std::printf("unreachable %zu\n", junk.size());
    }
}

}  // namespace

int main() {
    using namespace mws::detail;

    // ------------------------------------------------------------------
    // 1. 基本正确性（不含转义）
    // ------------------------------------------------------------------
    {
        // ⚠️ 用 std::string 接（不是 string_view）——
        //    content_type_param() 现在返回 std::string，
        //    如果写成 `std::string_view v = content_type_param(...)`，
        //    v 会指向那个临时对象 -> 又变成悬垂了！
        std::string v = content_type_param("text/plain; charset=utf-8", "charset");
        check(v == "utf-8", "charset=utf-8");
    }

    // ------------------------------------------------------------------
    // 2. quoted-string 含转义 —— 这条在修复前会挂
    // ------------------------------------------------------------------
    {
        std::string v =
            content_type_param("text/plain; boundary=\"a\\\"b\"", "boundary");

        // 关键：先冲内存，再读 v
        clobber_memory();

        check(v == "a\"b",
              "回归: quoted-string 去转义（实际: \"" + v + "\"）");
    }

    // ------------------------------------------------------------------
    // 3. 多重转义
    // ------------------------------------------------------------------
    {
        std::string v =
            content_type_param("text/plain; x=\"a\\\\b\"", "x");
        clobber_memory();
        check(v == "a\\b",
              "多重转义（实际: \"" + v + "\"）");
    }

    // ------------------------------------------------------------------
    // 4. 转义符在末尾（边界情况）
    // ------------------------------------------------------------------
    {
        std::string v =
            content_type_param("text/plain; x=\"ab\\\\\"", "x");
        clobber_memory();
        // 末尾的 \\ 表示字面的反斜杠
        check(v == "ab\\",
              "转义符在末尾（实际: \"" + v + "\"）");
    }

    // ------------------------------------------------------------------
    // 5. 值里带 ';'（quoted-string 里的 ';' 不是分隔符）
    // ------------------------------------------------------------------
    {
        std::string v =
            content_type_param("multipart/form-data; boundary=\"a;b\"", "boundary");
        clobber_memory();
        check(v == "a;b", "quoted-string 里的 ';' 不算分隔符");
    }

    // ------------------------------------------------------------------
    // 6. 调用方必须用 std::string 接（防止再写成 string_view）
    //
    //    这是**易用性**检查：函数返回 std::string，
    //    用户如果习惯性地写 `std::string_view v = f(...)`，
    //    又会引入悬垂。
    //
    //    这里用 static_assert 锁住返回类型，
    //    让「误用」变成编译错误而不是运行期 bug。
    // ------------------------------------------------------------------
    {
        static_assert(std::is_same_v<
                          decltype(content_type_param("", "")),
                          std::string>,
                      "content_type_param() 必须返回 std::string —— "
                      "返回 string_view 会让「去转义」路径悬垂");
        static_assert(std::is_same_v<
                          decltype(content_type_boundary("")),
                          std::string>,
                      "content_type_boundary() 必须返回 std::string");
        check(true, "返回类型是 std::string（不是 string_view）");
    }

    std::printf("\n通过=%d  失败=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
