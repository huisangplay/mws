// ===========================================================================
// json_variant_test.cpp —— JsonValue variant 化专项测试
//
// 覆盖 variant 化引入的新语义：
//   1. 「一个节点只持有一种类型」的不变量
//   2. 类型不匹配时的读取行为（返回静态空值，不 UB）
//   3. 拷贝 / 移动后代理的 owner 正确重绑
//   4. 惰性索引的生命周期（unique_ptr 分配 / 作废 / 重建）
//   5. 尺寸回归（防止以后有人不小心加回并列字段）
// ===========================================================================
#include "mws_json.hpp"

#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using mws::json::JsonValue;

static int g_fail = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::printf("  [FAIL] %s  (%s:%d)\n", std::string(msg).c_str(),    \
                        __FILE__, __LINE__);                                   \
            ++g_fail;                                                          \
        }                                                                      \
    } while (0)

#define CHECK_EQ(a, b, msg)                                                   \
    do {                                                                       \
        auto _a = (a);                                                        \
        auto _b = (b);                                                        \
        if (!(_a == _b)) {                                                     \
            std::printf("  [FAIL] %s: %s != %s  (%s:%d)\n",                    \
                        std::string(msg).c_str(), #a, #b, __FILE__, __LINE__);  \
            ++g_fail;                                                          \
        }                                                                      \
    } while (0)

// ===========================================================================
// 1. 类型不变量：一个节点只持有一种类型
// ===========================================================================
static void test_type_invariant() {
    std::printf("[类型不变量]\n");

    // 数字节点：读字符串应该拿到空值，而不是残留的垃圾
    JsonValue n(42);
    CHECK(n.is_number(), "数字节点类型正确");
    CHECK_EQ(static_cast<double>(n.number), 42.0, "number 值正确");
    CHECK(n.str.empty(), "数字节点的 str 应为空");
    CHECK(n.array.empty(), "数字节点的 array 应为空");
    CHECK(n.object.empty(), "数字节点的 object 应为空");
    CHECK(!n.boolean, "数字节点的 boolean 应为 false");

    // 字符串节点
    JsonValue s("hello");
    CHECK(s.is_string(), "字符串节点类型正确");
    CHECK(s.str == "hello", "str 值正确");
    CHECK_EQ(static_cast<double>(s.number), 0.0, "字符串节点的 number 应为 0");

    // ⭐ 类型切换：写 number 会把节点切成 Number，
    //    旧的 String 数据**自动消失**（不是残留）
    JsonValue sw("hello");
    sw.number = 3.5;
    CHECK(sw.is_number(), "写 number 后类型切成 Number");
    CHECK(sw.str.empty(), "写 number 后旧字符串消失");
    CHECK_EQ(static_cast<double>(sw.number), 3.5, "number 值正确");

    // 反向：写 str 会把 Number 节点切成 String
    JsonValue nw(42);
    nw.str = "converted";
    CHECK(nw.is_string(), "写 str 后类型切成 String");
    CHECK_EQ(static_cast<double>(nw.number), 0.0, "写 str 后旧数字归零");

    // 数组节点
    JsonValue a = JsonValue::make_array();
    a.push_back(1);
    a.push_back("two");
    CHECK(a.is_array(), "数组节点类型正确");
    CHECK_EQ(a.array.size(), size_t(2), "数组长度正确");
    CHECK(a.str.empty(), "数组节点的 str 应为空");

    // 对象节点
    JsonValue o = JsonValue::make_object();
    o["k"] = "v";
    CHECK(o.is_object(), "对象节点类型正确");
    CHECK_EQ(o.object.size(), size_t(1), "对象字段数正确");
    CHECK(o.array.empty(), "对象的 array 应为空");

    // ⭐ operator[] 在类型不匹配时会切换类型
    JsonValue t(123);
    t["key"] = "value";
    CHECK(t.is_object(), "字符串下标把节点切成 Object");
    CHECK_EQ(t.value("key", std::string()), std::string("value"), "值正确");

    JsonValue t2(123);
    t2[0] = 1;
    CHECK(t2.is_array(), "数字下标把节点切成 Array");
    CHECK_EQ(t2.array.size(), size_t(1), "数组长度正确");
}

// ===========================================================================
// 2. 拷贝 / 移动：代理的 owner 必须重绑
// ===========================================================================
static void test_copy_move() {
    std::printf("[拷贝 / 移动]\n");

    JsonValue original = JsonValue::make_object();
    original["name"] = "zhangsan";
    original["age"] = 30;

    // ---- 拷贝 ----
    JsonValue copied = original;
    CHECK(copied.is_object(), "拷贝后类型正确");
    CHECK_EQ(copied.value("name", std::string()), std::string("zhangsan"),
             "拷贝后字段正确");

    // ⭐ 关键：改副本不能影响原对象
    copied["name"] = "lisi";
    copied["extra"] = "added";
    CHECK_EQ(original.value("name", std::string()), std::string("zhangsan"),
             "改副本不影响原对象的已有字段");
    CHECK(!original.contains("extra"), "改副本不影响原对象的新增字段");
    CHECK(copied.contains("extra"), "副本确实有新字段");

    // ⭐ 拷贝后副本的代理必须指向副本自己（不是原对象）
    copied.number = 99.0;
    CHECK(copied.is_number(), "写副本的 number 切换的是副本的类型");
    CHECK(original.is_object(), "写副本不影响原对象的类型");

    // ---- 移动 ----
    JsonValue src = JsonValue::make_object();
    src["k"] = "v";
    JsonValue moved = std::move(src);
    CHECK(moved.is_object(), "移动后类型正确");
    CHECK_EQ(moved.value("k", std::string()), std::string("v"), "移动后字段正确");

    // ⭐ 移动后代理必须指向新对象
    moved.number = 7.0;
    CHECK(moved.is_number(), "写移动后的 number 切换的是新对象的类型");

    // ---- 赋值 ----
    JsonValue dst;
    dst = original;
    CHECK(dst.is_object(), "赋值后类型正确");
    CHECK_EQ(dst.value("name", std::string()), std::string("zhangsan"),
             "赋值后字段正确");
    dst["name"] = "changed";
    CHECK_EQ(original.value("name", std::string()), std::string("zhangsan"),
             "赋值后改副本不影响原对象");

    // ---- 自赋值要安全 ----
    JsonValue self = JsonValue::make_object();
    self["k"] = "v";
    JsonValue& self_ref = self;
    self = self_ref;
    CHECK_EQ(self.value("k", std::string()), std::string("v"), "自赋值安全");
}

// ===========================================================================
// 3. 惰性索引：超过阈值才建索引，修改后要作废
// ===========================================================================
static void test_lazy_index() {
    std::printf("[惰性索引]\n");

    JsonValue obj = JsonValue::make_object();

    // 小对象：线性扫描（不建索引）
    for (int i = 0; i < 10; ++i) {
        obj["field_" + std::to_string(i)] = i;
    }
    CHECK(obj.contains("field_5"), "小对象查找正常");
    CHECK_EQ(obj.value("field_5", 0), 5, "小对象取值正常");

    // 超过阈值：建索引
    for (int i = 10; i < 30; ++i) {
        obj["field_" + std::to_string(i)] = i;
    }
    CHECK_EQ(obj.value("field_25", 0), 25, "大对象取值正常（走索引）");
    CHECK(obj.contains("field_25"), "大对象查找正常（走索引）");
    CHECK(!obj.contains("nonexistent"), "大对象查找不存在的键");

    // ⭐ 修改后索引必须作废并重建（否则会读到错的值）
    obj["field_25"] = 999;
    CHECK_EQ(obj.value("field_25", 0), 999, "修改后索引正确重建");
    obj["field_25"] = "changed";
    CHECK_EQ(obj.value("field_25", std::string()), std::string("changed"),
             "改类型后索引正确重建");

    // 删除式修改（重新赋值整个对象）
    JsonValue fresh = JsonValue::make_object();
    for (int i = 0; i < 20; ++i) {
        fresh["k" + std::to_string(i)] = i;
    }
    CHECK_EQ(fresh.value("k19", 0), 19, "重建前取值正常");
    fresh = JsonValue::make_object();
    fresh["only"] = 1;
    CHECK_EQ(fresh.value("only", 0), 1, "整体替换后取值正常");
    CHECK(!fresh.contains("k19"), "整体替换后旧字段消失");

    // 拷贝后索引要重建（不能指向旧对象的内存）
    JsonValue big = JsonValue::make_object();
    for (int i = 0; i < 20; ++i) {
        big["b" + std::to_string(i)] = i;
    }
    CHECK_EQ(big.value("b15", 0), 15, "大对象取值正常");
    JsonValue big_copy = big;
    CHECK_EQ(big_copy.value("b15", 0), 15, "拷贝后取值正常（索引重建）");
    big_copy["b15"] = 777;
    CHECK_EQ(big_copy.value("b15", 0), 777, "拷贝后可独立修改");
    CHECK_EQ(big.value("b15", 0), 15, "拷贝不污染原对象");
}

// ===========================================================================
// 4. 序列化往返
// ===========================================================================
static void test_roundtrip() {
    std::printf("[序列化往返]\n");

    JsonValue j = JsonValue::make_object();
    j["s"] = "text";
    j["n"] = 42.5;
    j["b"] = true;
    j["nul"] = JsonValue();
    JsonValue arr = JsonValue::make_array();
    arr.push_back(1);
    arr.push_back(2);
    arr.push_back("three");
    j["arr"] = arr;
    JsonValue nested = JsonValue::make_object();
    nested["deep"] = "value";
    j["nested"] = nested;

    std::string dumped = j.dump();
    CHECK(dumped.find("\"s\":\"text\"") != std::string::npos, "字符串被序列化");
    CHECK(dumped.find("\"n\":42.5") != std::string::npos, "数字被序列化");
    CHECK(dumped.find("\"b\":true") != std::string::npos, "布尔被序列化");
    CHECK(dumped.find("\"nul\":null") != std::string::npos, "null 被序列化");
    CHECK(dumped.find("\"arr\":[1,2,\"three\"]") != std::string::npos, "数组被序列化");
    CHECK(dumped.find("\"deep\":\"value\"") != std::string::npos, "嵌套对象被序列化");

    // 重新解析，验证内容一致
    mws::detail::JsonParser p(dumped);
    JsonValue reparsed = p.parse();
    CHECK(reparsed.is_object(), "重新解析得到对象");
    CHECK_EQ(reparsed.value("s", std::string()), std::string("text"), "往返后字符串一致");
    CHECK_EQ(reparsed.value("n", 0.0), 42.5, "往返后数字一致");
    CHECK_EQ(reparsed.value("b", false), true, "往返后布尔一致");
    CHECK(reparsed["nul"].is_null(), "往返后 null 一致");
    CHECK_EQ(reparsed["arr"].size(), size_t(3), "往返后数组长度一致");
    CHECK_EQ(reparsed["nested"].value("deep", std::string()), std::string("value"),
             "往返后嵌套对象一致");
}

// ===========================================================================
// 5. 尺寸回归 —— 防止以后不小心加回并列字段
// ===========================================================================
static void test_size_regression() {
    std::printf("[尺寸回归]\n");

    // ⚠️ 这是 variant 化的核心收益。
    //    如果有人把 storage_ 改回「6 个并列字段」，
    //    这个断言会失败 —— 提醒他为什么不能那么做。
    //
    // 改造前：160 字节（variant 40 + 索引 56 + 代理 40 + padding）
    // 现在：  88 字节
    constexpr size_t kExpectedMax = 96;
    CHECK(sizeof(JsonValue) <= kExpectedMax,
          "JsonValue 不应超过 96 字节（variant 化的收益）");

    std::printf("  sizeof(JsonValue)      = %zu\n", sizeof(JsonValue));
    std::printf("  sizeof(pair<string,JV>)= %zu\n",
                sizeof(std::pair<std::string, JsonValue>));
}

int main() {
    std::printf("=== JsonValue variant 化测试 ===\n\n");

    test_type_invariant();
    test_copy_move();
    test_lazy_index();
    test_roundtrip();
    test_size_regression();

    std::printf("\n");
    if (g_fail == 0) {
        std::printf("=== 全部通过 ===\n");
        return 0;
    }
    std::printf("=== %d 个失败 ===\n", g_fail);
    return 1;
}
