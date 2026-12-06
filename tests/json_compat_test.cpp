// ===========================================================================
// nlohmann 兼容性测试 —— 验证 static_web 迁移需要的每个 API
// ===========================================================================
#include "mws_json.hpp"

#include <cstdio>
#include <string>
#include <vector>

using mws::json::JsonValue;
using json = mws::json::JsonValue;

static int g_fail = 0;
#define CHECK(cond, msg)                                                      \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::printf("  [FAIL] %s  (line %d)\n", std::string(msg).c_str(), __LINE__);            \
            ++g_fail;                                                          \
        }                                                                      \
    } while (0)
#define CHECK_EQ(a, b, msg)                                                   \
    do {                                                                       \
        auto _a = (a); auto _b = (b);                                         \
        if (!(_a == _b)) {                                                     \
            std::printf("  [FAIL] %s: %s != %s  (line %d)\n", std::string(msg).c_str(), #a, #b,    \
                        __LINE__);                                             \
            ++g_fail;                                                          \
        }                                                                      \
    } while (0)

int main() {
    std::printf("=== nlohmann 兼容性 ===\n");

    // ---- 1. json::object() / json::array() ----
    std::printf("[构造]\n");
    JsonValue o = JsonValue::make_object();
    JsonValue a = JsonValue::make_array();
    a.push_back(1);
    a.push_back("x");
    CHECK_EQ(a.size(), size_t(2), "array size");
    CHECK(a[1].as_string("") == "x", "array[1]");

    // ---- 2. json{{"k", v}, ...} ----
    JsonValue body = {{"success", false}, {"message", "err"}};
    CHECK_EQ(body.value("success", false), false, "init list bool");
    CHECK_EQ(body.value("message", std::string()), std::string("err"), "init list string");

    // ---- 3. 嵌套 init list ----
    JsonValue nested = {{"data", {{"id", 1}, {"name", "n"}}}};
    CHECK_EQ(nested.value_at_path("data.id", 0), 1, "嵌套 init list");

    // ---- 4. .value() 各种类型 ----
    std::printf("[value()]\n");
    auto dom = mws::json::parse(
        R"({"s":"str","n":42,"d":3.5,"b":true,"nil":null,"arr":[1,2],"obj":{"k":"v"}})");
    CHECK_EQ(dom.value("s", std::string()), std::string("str"), "value string");
    CHECK_EQ(dom.value("n", 0), 42, "value int");
    CHECK_EQ(dom.value("d", 0.0), 3.5, "value double");
    CHECK_EQ(dom.value("b", false), true, "value bool");
    CHECK_EQ(dom.value("nil", 0), 0, "value null -> fallback");
    CHECK_EQ(dom.value("missing", std::string("d")), std::string("d"), "value missing");
    CHECK_EQ(dom.value("n", 0LL), 42LL, "value long long");

    // ---- 5. .contains() ----
    std::printf("[contains/size/empty]\n");
    CHECK(dom.contains("s"), "contains true");
    CHECK(!dom.contains("nope"), "contains false");
    CHECK_EQ(dom.size(), size_t(7), "size");
    CHECK(!dom.empty(), "empty");

    // ---- 6. operator[] 读 + 写 ----
    std::printf("[operator[]]\n");
    CHECK_EQ(dom["obj"].value("k", std::string()), std::string("v"), "operator[] read");
    dom["newField"] = 123;
    CHECK_EQ(dom.value("newField", 0), 123, "operator[] write");

    // ---- 7. .dump() ----
    std::printf("[dump]\n");
    std::string d = dom.dump();
    CHECK(d.find("\"newField\":123") != std::string::npos, "dump contains new field");
    CHECK(d.find(' ') == std::string::npos, "dump 紧凑无空格");

    // ---- 8. .items() 遍历对象 ----
    std::printf("[items 遍历]\n");
    int cnt = 0;
    for (const auto& [k, v] : dom.object) { (void)k; (void)v; ++cnt; }
    CHECK_EQ(cnt, 8, "object 字段数（7 原始 + newField）");

    // ---- 9. 数组遍历 ----
    const JsonValue* arr = dom.find("arr");
    int sum = 0;
    if (arr) { for (const auto& e : arr->as_array()) sum += static_cast<int>(e.as_number(0)); }
    CHECK_EQ(sum, 3, "数组求和");

    // ---- 10. is_* 判断 ----
    std::printf("[is_*]\n");
    CHECK(dom.find("s")->is_string(), "is_string");
    CHECK(dom.find("n")->is_number(), "is_number");
    CHECK(dom.find("b")->is_bool(), "is_bool");
    CHECK(dom.find("nil")->is_null(), "is_null");
    CHECK(dom.find("arr")->is_array(), "is_array");
    CHECK(dom.find("obj")->is_object(), "is_object");

    // ---- 11. 数组作为值放进对象 ----
    std::printf("[数组入对象]\n");
    JsonValue p = {{"taskIds", JsonValue::make_array()}};
    p["taskIds"].push_back("t1");
    p["taskIds"].push_back("t2");
    CHECK_EQ(p["taskIds"].size(), size_t(2), "数组入对象");
    CHECK_EQ(p.dump(), std::string(R"({"taskIds":["t1","t2"]})"), "数组序列化");

    // ---- 12. 字符串隐式转换（migration 关键）----
    std::printf("[隐式转换]\n");
    std::string user_id = "u1";
    JsonValue payload = {{"userId", user_id}, {"pageNum", 1}};
    CHECK_EQ(payload.value("userId", std::string()), std::string("u1"), "string 隐式");
    CHECK_EQ(payload.value("pageNum", 0), 1, "int 隐式");

    if (g_fail == 0) {
        std::printf("\n全部通过\n");
        return 0;
    }
    std::printf("\n%d 个失败\n", g_fail);
    return 1;
}
