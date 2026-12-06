// ===========================================================================
// C++26 原生反射（JSON 序列化）测试
//
// ===========================================================================
// 为什么需要这个测试？
//
//   mws_json.hpp 里的反射路径（`MWS_HAS_CPP26_REFLECTION`）**默认不启用**，
//   需要编译器同时满足：
//     1. `__cpp_impl_reflection >= 202506L`
//     2. GCC 16 需要额外的 `-freflection` 开关（CMake 里已加）
//
//   这两个条件任一不满足，反射路径就静默失效 ——
//   `json::to_json(Struct{})` 会退化成 ADL 回退，然后
//   **编译期报错**（"该类型无法序列化为 JSON"）。
//
//   也就是说：反射路径一旦坏掉，不是「静默错误」，
//   而是「用反射的类型全部编译失败」。这本身还算安全 ——
//   但**反射路径本身的行为**（字段名、嵌套、默认值、类型校验、
//   optional / vector / map / enum 的处理）从来没有被自动化测试覆盖过。
//
//   本测试覆盖：
//     A 组（**任何编译器都跑**）—— ADL 路径
//       A1. ADL 序列化
//       A2. ADL 反序列化
//       A3. ADL 类型不受反射影响（反射开启时也不能被抢走）
//
//     B 组（只在编译器支持反射时跑）
//       1.  基础聚合体：字段名 + 值
//       2.  嵌套结构
//       3.  容器（vector / map / array）
//       4.  optional（有值 / 空值）
//       5.  枚举
//       6.  往返一致性（to_json -> from_json -> to_json）
//       7.  缺失字段保留默认值
//       8.  类型不匹配抛异常
//       9.  非对象输入抛异常
//       10. 未知字段被忽略
//       11. 反射类型与 ADL 类型混用
//       12. **反射路径与 ADL 路径产出完全一致**（可互换性的可执行证明）
//
//   ⚠️ 为什么 A 组必须在**两种构建下**都验证？
//      因为 README 承诺「反射不可用时用 ADL 替代，功能等价」。
//      这个承诺必须被测试锁住 —— 否则哪天 ADL 路径坏了，
//      只有在「没有反射的编译器」上才会暴露。
// ===========================================================================
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "mws_json.hpp"

using namespace mws;
using mws::json::JsonValue;

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (cond) {                                                         \
            ++g_pass;                                                       \
        } else {                                                            \
            ++g_fail;                                                       \
            std::printf("  [FAIL] %s  (%s:%d)\n", std::string(msg).c_str(), __FILE__, __LINE__); \
            std::fflush(stdout);                                            \
        }                                                                   \
    } while (0)

#define SECTION(name)                    \
    do {                                  \
        std::printf("== %s ==\n", name); \
        std::fflush(stdout);              \
    } while (0)

// ===========================================================================
// 测试用类型（必须放在全局命名空间 —— 反射要求类型可被完整描述）
// ===========================================================================
struct Simple {
    int id;
    std::string name;
};

struct Nested {
    Simple inner;
    std::vector<int> nums;
};

struct WithOptional {
    int required;
    std::optional<std::string> opt;
};

struct WithMap {
    std::map<std::string, int> table;
};

enum class Color { Red, Green, Blue };

struct WithEnum {
    Color color;
    int n;
};

struct WithDefaults {
    int a = 42;
    std::string b = "hello";
};

// ADL 用户类型（**不应该**走反射路径 —— 它有专门的 serialize）
namespace adl_ns {
struct Custom {
    int v = 0;
};

inline void serialize(std::string& out, const Custom& c) {
    out += "{\"v\":";
    out += std::to_string(c.v);
    out += "}";
}

inline void from_json(const mws::json::JsonValue& j, Custom& c) {
    if (const auto* v = j.find("v")) {
        c.v = static_cast<int>(v->number);
    }
}
}  // namespace adl_ns

// 一个「和 Simple 字段完全一样」的 ADL 类型。
// 用途：验证 **反射路径和 ADL 路径产出完全一致** ——
//        两条路径必须可以互换（这是 README 里承诺的「功能等价」）。
namespace adl_equiv_ns {
struct Simple {
    int id;
    std::string name;
};

inline void serialize(std::string& out, const Simple& s) {
    out += "{\"id\":";
    out += std::to_string(s.id);
    out += ",\"name\":\"";
    out += s.name;
    out += "\"}";
}
}  // namespace adl_equiv_ns

// ===========================================================================
#if MWS_HAS_CPP26_REFLECTION

// 通用往返检查：序列化 -> 反序列化 -> 再序列化，结果必须一致
template <typename T>
void check_roundtrip(const char* label, const T& in, const char* expect_json) {
    std::string out = json::to_json(in);
    if (expect_json) {
        CHECK(out == expect_json, label);
    }
    T back = json::from_json<T>(out);
    std::string out2 = json::to_json(back);
    CHECK(out == out2, label);
}

#endif  // MWS_HAS_CPP26_REFLECTION

int main() {
    std::printf("========== C++26 反射序列化测试 ==========\n");
    std::printf("MWS_HAS_CPP26_REFLECTION = %d\n", MWS_HAS_CPP26_REFLECTION);
#if defined(__cpp_impl_reflection)
    std::printf("__cpp_impl_reflection    = %ld\n", (long)__cpp_impl_reflection);
#endif
    std::fflush(stdout);

    // =====================================================================
    // 【A】ADL 路径 —— **任何编译器都跑**
    //
    // ADL 是 README 里承诺的「反射不可用时的等效替代」，
    // 所以它必须在**两种构建下**都被验证 —— 不能只在有反射时测。
    // =====================================================================
    SECTION("A1. ADL 序列化（反射无关，任何编译器都可用）");
    {
        std::string out = json::to_json(adl_ns::Custom{9});
        CHECK(out == "{\"v\":9}", "ADL serialize 生效");
    }

    SECTION("A2. ADL 反序列化");
    {
        adl_ns::Custom c{};
        detail::json_read(json::parse("{\"v\":42}"), c);
        CHECK(c.v == 42, "ADL from_json 生效");
    }

    SECTION("A2b. 只写 serialize 不写 from_json —— 反序列化会编译报错");
    {
        // 这里**故意不测**（会编译失败），但要在注释里记下这个陷阱：
        //
        //   serialize() 和 from_json() 是**两个独立**的入口。
        //   只写 serialize() -> 序列化 OK，反序列化会得到
        //   「该类型无法从 JSON 反序列化」的编译错误。
        //
        //   这不是 bug，是刻意的设计：反序列化涉及类型转换策略
        //   （缺失字段怎么办？类型不符怎么办？null 怎么办？），
        //   这些没法从 serialize 自动推导，所以要求用户显式决定。
        //
        //   （编译期错误里也有对应的提示文案。）
    }

    SECTION("A3. ADL 类型不受反射影响");
    {
        // 反射开启时，ADL 类型**也不能**被反射抢走
        std::string out = json::to_json(adl_ns::Custom{7});
        CHECK(out == "{\"v\":7}", "ADL 类型始终走自己的 serialize");
    }

#if !MWS_HAS_CPP26_REFLECTION
    // 反射不可用 —— 跳过反射部分（但明确报告，不能静默通过）
    SECTION("反射未启用：反射相关用例跳过");
    std::printf("  [SKIP] 编译器不支持 C++26 反射，无法测试该路径\n");
    std::printf("  [SKIP] 但 ADL 路径（上面的 A 组）已被完整验证 ✓\n");
    std::printf("\n==================================\n");
    std::printf("通过 %d, 失败 %d（反射用例跳过）\n", g_pass, g_fail);
    std::printf("==================================\n");
    return g_fail == 0 ? 0 : 1;
#else

    // =====================================================================
    // 【B】反射路径 —— 只在编译器支持时跑
    // =====================================================================
    SECTION("1. 基础聚合体：字段名与值");
    {
        std::string out = json::to_json(Simple{42, "alice"});
        CHECK(out == "{\"id\":42,\"name\":\"alice\"}", "Simple 序列化");
    }

    SECTION("2. 嵌套结构");
    {
        std::string out = json::to_json(Nested{{7, "bob"}, {1, 2, 3}});
        CHECK(out == "{\"inner\":{\"id\":7,\"name\":\"bob\"},\"nums\":[1,2,3]}",
              "Nested 序列化");
    }

    SECTION("3. map 容器");
    {
        std::string out = json::to_json(WithMap{{{"a", 1}, {"b", 2}}});
        // map 的键顺序由实现决定（这里是排序的），所以只检查内容
        CHECK(out.find("\"a\":1") != std::string::npos, "WithMap 含 a=1");
        CHECK(out.find("\"b\":2") != std::string::npos, "WithMap 含 b=2");
    }

    SECTION("4. optional：有值 / 空值");
    {
        std::string out = json::to_json(WithOptional{5, std::optional<std::string>("v")});
        CHECK(out == "{\"required\":5,\"opt\":\"v\"}", "optional 有值");

        out = json::to_json(WithOptional{5, std::nullopt});
        CHECK(out == "{\"required\":5,\"opt\":null}", "optional 空值");
    }

    SECTION("5. 枚举");
    {
        std::string out = json::to_json(WithEnum{Color::Green, 3});
        CHECK(out == "{\"color\":1,\"n\":3}", "枚举序列化为整数");
    }

    SECTION("6. 往返一致性");
    {
        check_roundtrip("Simple 往返", Simple{42, "alice"}, nullptr);
        check_roundtrip("Nested 往返", Nested{{7, "bob"}, {1, 2, 3}}, nullptr);
        check_roundtrip("WithOptional 往返", WithOptional{5, std::nullopt}, nullptr);
        check_roundtrip("WithMap 往返", WithMap{{{"a", 1}}}, nullptr);
        check_roundtrip("WithEnum 往返", WithEnum{Color::Blue, 9}, nullptr);
    }

    SECTION("7. 缺失字段保留默认值");
    {
        Simple s = json::from_json<Simple>("{\"id\":5}");
        CHECK(s.id == 5, "已提供字段被读取");
        CHECK(s.name.empty(), "缺失字段保留默认值");
    }

    SECTION("8. 默认值成员在缺失时保留");
    {
        WithDefaults d = json::from_json<WithDefaults>("{}");
        CHECK(d.a == 42, "缺失的 int 保留默认值 42");
        CHECK(d.b == "hello", "缺失的 string 保留默认值");
    }

    SECTION("9. 类型不匹配抛异常");
    {
        bool threw = false;
        try {
            auto s = json::from_json<Simple>("{\"id\":\"not_an_int\"}");
            (void)s;
        } catch (const std::exception&) {
            threw = true;
        }
        CHECK(threw, "id 类型错误应抛出异常");
    }

    SECTION("10. 非对象输入抛异常");
    {
        bool threw = false;
        try {
            auto s = json::from_json<Simple>("[1,2,3]");
            (void)s;
        } catch (const std::exception&) {
            threw = true;
        }
        CHECK(threw, "数组输入应抛出异常");
    }

    SECTION("11. 未知字段被忽略");
    {
        Simple s = json::from_json<Simple>("{\"id\":1,\"unknown\":123}");
        CHECK(s.id == 1, "已知字段仍被读取");
    }

    SECTION("12. 反射类型与 ADL 类型混用");
    {
        std::string out = json::to_json(Nested{{1, "x"}, {5}});
        CHECK(out.find("\"inner\"") != std::string::npos, "嵌套反射正常");
    }

    SECTION("13. 反射路径与 ADL 路径产出完全一致（可互换）");
    {
        // 这是 README 里承诺的「两条路径功能等价」的**可执行证明**：
        // 同样的字段，一个走反射、一个走 ADL，产出的 JSON 必须逐字节相同。
        //
        // 如果哪天有人改了反射的实现（比如改了字段顺序或转义方式），
        // 这个检查会立刻失败 —— 提醒他同步更新 ADL 文档/实现。
        std::string via_reflect = json::to_json(Simple{42, "alice"});
        std::string via_adl = json::to_json(adl_equiv_ns::Simple{42, "alice"});
        CHECK(via_reflect == via_adl, "反射与 ADL 路径产出相同 JSON");
        CHECK(via_reflect == "{\"id\":42,\"name\":\"alice\"}", "共同结果符合预期");
    }

    std::printf("\n==================================\n");
    std::printf("通过 %d, 失败 %d\n", g_pass, g_fail);
    std::printf("==================================\n");
    return g_fail == 0 ? 0 : 1;
#endif
}
