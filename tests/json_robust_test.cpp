// ===========================================================================
// JSON 解析健壮性测试
//
// 覆盖：
//   1. 深度嵌套保护（防栈溢出 DoS）
//   2. 各种畸形输入不崩溃（抛异常而不是 UB）
//   3. 正常解析不受影响
//   4. 往返（序列化 -> 反序列化）一致
//   5. Unicode 转义
//   6. 数字边界
// ===========================================================================
#include "mws_json.hpp"

#include <cstdio>
#include <string>

using namespace mws::detail;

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

// 解析并返回是否抛异常
static bool parse_throws(std::string_view s, JsonValue* out = nullptr) {
    try {
        JsonParser p(s);
        JsonValue v = p.parse();
        if (out) *out = std::move(v);
        return false;
    } catch (const std::exception&) {
        return true;
    }
}

// ---- ADL 回退测试用的类型 ----
//
// 必须放在**命名空间作用域**（不能是函数内的局部类型）——
// ADL 靠「类型关联的命名空间」找函数，局部类型没有关联命名空间，
// 只能靠同作用域查找 —— 但模板里的查找受两阶段查找规则限制，
// 局部类型根本进不了 ADL。
namespace adl_test {

struct Custom {
    int v = 0;
};

// ADL 找的就是这两个（必须在 Custom 关联的命名空间里）
inline void serialize(std::string& out, const Custom& c) {
    out += "{\"v\":";
    out += std::to_string(c.v);
    out += "}";
}

inline void from_json(const JsonValue& j, Custom& c) {
    if (j.type() == JsonValue::Type::Object) {
        if (const JsonValue* v = j.find("v")) {
            c.v = static_cast<int>(v->number);
        }
    }
}

}  // namespace adl_test

int main() {
    std::printf("========== JSON 健壮性测试 ==========\n");

    // =====================================================================
    SECTION("1. 深度嵌套保护（防栈溢出 DoS）");
    {
        // 200 层：应该在限制内，正常解析
        {
            std::string deep;
            for (int i = 0; i < 190; ++i) deep += "[";
            for (int i = 0; i < 190; ++i) deep += "]";
            CHECK(!parse_throws(deep), "190 层嵌套：正常解析（不误伤）");
        }

        // 100000 层：之前会**栈溢出崩溃**（不是抛异常）
        // 现在应该抛异常
        {
            std::string deep;
            deep.reserve(200000);
            for (int i = 0; i < 100000; ++i) deep += "[";
            for (int i = 0; i < 100000; ++i) deep += "]";
            CHECK(parse_throws(deep), "100000 层嵌套：抛异常（不是栈溢出）");
        }

        // 对象嵌套同理
        {
            std::string deep;
            for (int i = 0; i < 50000; ++i) deep += "{\"a\":";
            deep += "1";
            for (int i = 0; i < 50000; ++i) deep += "}";
            CHECK(parse_throws(deep), "50000 层对象嵌套：抛异常");
        }

        // 混合嵌套
        {
            std::string deep;
            for (int i = 0; i < 30000; ++i) deep += "[{\"a\":";
            deep += "1";
            for (int i = 0; i < 30000; ++i) deep += "}]";
            CHECK(parse_throws(deep), "30000 层混合嵌套：抛异常");
        }

        // 自定义深度
        {
            std::string s = "[[[[1]]]]";
            JsonParser p(s);
            p.max_depth(3);
            bool threw = false;
              try {
                  (void)p.parse();
              } catch (const std::exception&) {
                  threw = true;
              }
            CHECK(threw, "max_depth(3) 生效");

            // 深度够的时候不报错
            JsonParser p2(s);
            p2.max_depth(10);
            bool threw2 = false;
              try {
                  (void)p2.parse();
              } catch (const std::exception&) {
                  threw2 = true;
              }
            CHECK(!threw2, "max_depth(10) 不报错");
        }
    }

    // =====================================================================
    SECTION("2. 畸形输入不崩溃");
    {
        const char* bad[] = {
            "",              // 空
            "{",             // 未闭合对象
            "[",             // 未闭合数组
            "{\"a\"",        // 键没值
            "{\"a\":}",      // 值缺失
            "[1,2,",         // 尾部逗号
            "[,]",           // 前导逗号
            "tru",           // 半截 true
            "nul",           // 半截 null
            "\"unterminated",// 未闭合字符串
            "\"\\q",         // 非法转义
            "\"\\u12",       // 半截 unicode
            "{\"a\":1,}",    // 对象尾部逗号
            "01",            // 前导零（宽松接受）
            "--1",           // 双负号
            "1.2.3",         // 双小数点
            "1e",            // 半截指数
            "\x01\x02",      // 控制字符
            "{'a':1}",       // 单引号
        };
        for (auto s : bad) {
            // 只要求「不崩溃」——抛异常是正确行为
            bool threw = parse_throws(s);
            (void)threw;   // 两种结果都合法
        }
        CHECK(true, "畸形输入全部未崩溃");
    }

    // =====================================================================
    SECTION("3. 正常解析");
    {
        JsonValue v;
        CHECK(!parse_throws("{\"name\":\"alice\",\"age\":30,\"tags\":[\"a\",\"b\"]}",
                            &v), "正常对象解析");
        CHECK(v.type() == JsonValue::Type::Object, "类型是 Object");
        CHECK(v.find("name") && v.find("name")->str == "alice", "字段 name");
        CHECK(v.find("age") && v.find("age")->number == 30, "字段 age");
        CHECK(v.find("tags") && v.find("tags")->array.size() == 2, "数组字段");

        CHECK(!parse_throws("[]", &v) && v.array.empty(), "空数组");
        CHECK(!parse_throws("{}", &v) && v.object.empty(), "空对象");
        CHECK(!parse_throws("null", &v) && v.is_null(), "null");
        CHECK(!parse_throws("true", &v) && v.boolean, "true");
        CHECK(!parse_throws("false", &v) && !v.boolean, "false");
        CHECK(!parse_throws("  123  ", &v) && v.number == 123, "带空白数字");
    }

    // =====================================================================
    SECTION("4. Unicode 转义");
    {
        JsonValue v;
        CHECK(!parse_throws("\"\\u4f60\\u597d\"", &v), "中文 unicode 转义");
        CHECK(v.str == "\xe4\xbd\xa0\xe5\xa5\xbd", "\\u4f60\\u597d -> 你好");

        CHECK(!parse_throws("\"\\u0041\"", &v), "ASCII unicode 转义");
        CHECK(v.str == "A", "\\u0041 -> A");

        CHECK(!parse_throws("\"\\ud83d\\ude00\"", &v), "代理对");
        CHECK(v.str.size() == 4, "代理对 -> 4 字节 UTF-8");
    }

    // =====================================================================
    SECTION("5. 数字边界");
    {
        JsonValue v;
        CHECK(!parse_throws("1e10", &v), "科学计数法");
        CHECK(v.number == 1e10, "1e10 值正确");

        CHECK(!parse_throws("-0.5", &v), "负小数");
        CHECK(v.number == -0.5, "-0.5 值正确");

        CHECK(!parse_throws("0", &v) && v.number == 0, "0");
    }

    // =====================================================================
    SECTION("6. BOM 处理");
    {
        std::string with_bom = "\xEF\xBB\xBF{\"a\":1}";
        JsonValue v;
        CHECK(!parse_throws(with_bom, &v), "带 BOM 能解析");
        CHECK(v.find("a") != nullptr, "BOM 后的内容正确");
    }

    // =====================================================================
    SECTION("7. 序列化 / 反序列化往返");
    {
        struct Inner {
            int x = 0;
            std::string s;
        };
        struct Outer {
            int id = 0;
            std::string name;
            Inner inner;
            std::vector<int> nums;
        };

        Outer o;
        o.id = 42;
        o.name = "hello";
        o.inner.x = 7;
        o.inner.s = "world";
        o.nums = {1, 2, 3};

        std::string js = to_json(o);
        CHECK(!js.empty(), "序列化出内容");
        CHECK(js.find("\"id\":42") != std::string::npos, "id 在 JSON 里");
        CHECK(js.find("\"name\":\"hello\"") != std::string::npos, "name 在 JSON 里");
        CHECK(js.find("\"x\":7") != std::string::npos, "嵌套字段在 JSON 里");
        CHECK(js.find("[1,2,3]") != std::string::npos, "数组在 JSON 里");

        Outer back = from_json<Outer>(js);
        CHECK(back.id == 42, "往返 id");
        CHECK(back.name == "hello", "往返 name");
        CHECK(back.inner.x == 7, "往返嵌套 x");
        CHECK(back.inner.s == "world", "往返嵌套 s");
        CHECK(back.nums.size() == 3 && back.nums[2] == 3, "往返数组");
    }

    // =====================================================================
    SECTION("8. 转义正确性");
    {
        struct S { std::string v; };
        S s;
        s.v = "quote\" backslash\\ newline\n tab\t";
        std::string js = to_json(s);
        // 解析回来必须完全一致
        S back = from_json<S>(js);
        CHECK(back.v == s.v, "特殊字符往返一致");
    }

    // =====================================================================
    SECTION("9. 容器类型");
    {
        JsonValue v;
        CHECK(!parse_throws("[1,\"two\",null,true,{\"k\":1}]", &v), "混合数组");
        CHECK(v.array.size() == 5, "5 个元素");
        CHECK(v.array[0].type() == JsonValue::Type::Number, "元素 0 是数字");
        CHECK(v.array[1].type() == JsonValue::Type::String, "元素 1 是字符串");
        CHECK(v.array[2].is_null(), "元素 2 是 null");
        CHECK(v.array[3].boolean, "元素 3 是 true");
        CHECK(v.array[4].type() == JsonValue::Type::Object, "元素 4 是对象");
    }

    // =====================================================================
    SECTION("10. 严格的数字语法（RFC 8259）");
    //
    // 曾经的 bug：
    //   数字是「一直吃到下一个非数字字符」，剩下的交给 strtod。
    //   strtod 只解析**前缀**，所以非法输入被静默接受：
    //
    //     "1.2.3" -> 1.2   （".3" 被吞掉）
    //     "1e"    -> 1     （"e" 被吞掉）
    //     "--5"   -> 0
    //     "+5"    -> 5     （JSON 不允许前导 '+'）
    //     "007"   -> 7     （JSON 不允许前导 0）
    //
    //   静默接受非法数字比报错更危险 ——
    //   下游拿到的是一个「看起来对」的值。
    {
        // 非法数字必须抛异常
        const char* bad_numbers[] = {
            "1.2.3",     // 双小数点
            "1e",        // 半截指数
            "1e+",       // 半截指数（带符号）
            "--5",       // 双负号
            "+5",        // 前导 '+'
            "007",       // 前导零
            "0.5.5",     // 双小数点
            "1.0e",      // 小数 + 半截指数
            "1..2",      // 双小数点
        };
        for (auto s : bad_numbers) {
            // 注意：CHECK 的消息参数必须是 const char*（用 %s 打印），
            // 所以这里不能直接传 std::string。
            char msg[64];
            std::snprintf(msg, sizeof(msg), "非法数字被拒绝: %s", s);
            CHECK(parse_throws(s), msg);
        }

        // 合法数字必须正常解析
        JsonValue v;
        CHECK(!parse_throws("0", &v) && v.number == 0, "0 合法");
        CHECK(!parse_throws("-0", &v) && v.number == 0, "-0 合法");
        CHECK(!parse_throws("0.5", &v) && v.number == 0.5, "0.5 合法");
        CHECK(!parse_throws("-1", &v) && v.number == -1, "-1 合法");
        CHECK(!parse_throws("1e10", &v) && v.number == 1e10, "1e10 合法");
        CHECK(!parse_throws("1E+10", &v) && v.number == 1e10, "1E+10 合法");
        CHECK(!parse_throws("1e-10", &v) && v.number == 1e-10, "1e-10 合法");
        CHECK(!parse_throws("-1.25e-3", &v) && v.number == -1.25e-3,
              "-1.25e-3 合法");
        CHECK(!parse_throws("123456789", &v) && v.number == 123456789,
              "大整数合法");
    }

    // =====================================================================
    SECTION("11. 字符串里的控制字符必须转义（RFC 8259 §7）");
    //
    // 曾经的 bug：
    //   解析字符串时，裸的控制字符（U+0000 ~ U+001F）被直接收进去。
    //   于是 "\n"（真正的换行字节）会被当成合法字符串内容 ——
    //   反序列化出来的值带裸控制字符，
    //   直接写进日志 / HTML / SQL 就是注入面。
    {
        // 裸换行 / 制表符 / 回车 -> 必须拒绝
        CHECK(parse_throws("\"a\nb\""), "裸换行被拒绝");
        CHECK(parse_throws("\"a\tb\""), "裸制表符被拒绝");
        CHECK(parse_throws("\"a\rb\""), "裸回车被拒绝");
        CHECK(parse_throws(std::string("\"a\x01""b\"")),
              "裸 0x01 被拒绝");

        // 转义过的版本必须正常
        JsonValue v;
        CHECK(!parse_throws("\"a\\nb\"", &v), "\\n 转义正常");
        CHECK(v.str == "a\nb", "\\n 解码成换行");
        CHECK(!parse_throws("\"a\\tb\"", &v), "\\t 转义正常");
        CHECK(v.str == "a\tb", "\\t 解码成制表符");
    }

    // =====================================================================
    SECTION("12. std::pair 的读写对称");
    //
    // 曾经的 bug：
    //   写侧有 pair 的专门重载（序列化成 [a, b]），
    //   读侧**没有** —— 反序列化 pair 会掉进 ADL 回退分支，
    //   然后撞上 static_assert（"该类型无法从 JSON 反序列化"）。
    //
    //   能写不能读 = 不对称。用户序列化 pair 没问题，
    //   反序列化同一个类型却编译不过。
    {
        using P = std::pair<std::string, int>;

        P p{"hello", 42};
        std::string js = to_json(p);
        CHECK(js == "[\"hello\",42]", "pair 序列化成数组");

        P back = from_json<P>(js);
        CHECK(back.first == "hello", "pair 往返 first");
        CHECK(back.second == 42, "pair 往返 second");

        // pair 嵌在容器里也要能用
        std::vector<P> v{{"a", 1}, {"b", 2}};
        std::string vjs = to_json(v);
        auto vback = from_json<std::vector<P>>(vjs);
        CHECK(vback.size() == 2, "vector<pair> 往返大小");
        CHECK(vback.size() == 2 && vback[1].first == "b" && vback[1].second == 2,
              "vector<pair> 往返内容");

        // 长度不对必须报错（不能默默截断）
        //
        // 注意：错误是在**反序列化**阶段抛的（pair 必须是 2 元素数组），
        // 不是在 JSON 解析阶段 —— "[1]" 本身是合法的 JSON 数组。
        bool threw = false;
        try {
            (void)from_json<P>("[1]");
        } catch (...) {
            threw = true;
        }
        CHECK(threw, "pair 元素不足时报错");

        threw = false;
        try {
            (void)from_json<P>("[1,2,3]");
        } catch (...) {
            threw = true;
        }
        CHECK(threw, "pair 元素过多时报错");

        // 不是数组也要报错
        threw = false;
        try {
            (void)from_json<P>("{\"a\":1}");
        } catch (...) {
            threw = true;
        }
        CHECK(threw, "pair 不是数组时报错");
    }

    // =====================================================================
    SECTION("13. ADL 回退路径仍然可用");
    //
    // JsonGeneric concept 这轮改过（pair 排除规则变了），
    // 要确认「用户自己提供 serialize / from_json」这条路没被堵死。
    //
    // 注意：ADL 找的是**和类型关联的命名空间**里的 serialize / from_json，
    // 所以 Custom 必须定义在命名空间作用域（见文件顶部 adl_test）。
    {
        using adl_test::Custom;

        // 直接用
        Custom c;
        c.v = 7;
        std::string js = to_json(c);
        CHECK(js == "{\"v\":7}", "ADL serialize 生效");

        Custom back = from_json<Custom>(js);
        CHECK(back.v == 7, "ADL from_json 生效");

        // 嵌在容器里（容器重载内部是依赖调用，更容易出问题）
        std::vector<Custom> v(2);
        v[0].v = 1;
        v[1].v = 2;

        std::string vjs = to_json(v);
        CHECK(vjs.find("1") != std::string::npos, "vector<Custom> 序列化");
        CHECK(vjs.find("2") != std::string::npos, "vector<Custom> 序列化（第二个）");

        auto vback = from_json<std::vector<Custom>>(vjs);
        CHECK(vback.size() == 2, "vector<Custom> 反序列化大小");
        CHECK(vback.size() == 2 && vback[1].v == 2, "vector<Custom> 反序列化内容");
    }

    std::printf("\n==================================\n");
    std::printf("通过 %d, 失败 %d\n", g_pass, g_fail);
    std::printf("==================================\n");
    return g_fail == 0 ? 0 : 1;
}
