// ===========================================================================
// json_dom_test.cpp —— mws::json 公开 API 测试
// ===========================================================================
#include "mws_json.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

using mws::json::JsonValue;

static int g_fail = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::printf("  [FAIL] %s  (%s:%d)\n", std::string(msg).c_str(), __FILE__, __LINE__);    \
            ++g_fail;                                                          \
        }                                                                      \
    } while (0)

#define CHECK_EQ(a, b, msg)                                                   \
    do {                                                                       \
        auto _a = (a);                                                        \
        auto _b = (b);                                                        \
        if (!(_a == _b)) {                                                     \
            std::printf("  [FAIL] %s: %s != %s  (%s:%d)\n", std::string(msg).c_str(),              \
                        #a, #b, __FILE__, __LINE__);                           \
            ++g_fail;                                                          \
        }                                                                      \
    } while (0)

static void test_write() {
    std::printf("[写侧]\n");

    JsonValue j = JsonValue::make_object();
    j["name"] = "zhangsan";
    j["age"] = 42;
    j["ok"] = true;

    CHECK(j.is_object(), "is_object");
    CHECK_EQ(j.value("name", std::string()), std::string("zhangsan"), "value(name)");
    CHECK_EQ(j.value("age", 0), 42, "value(age)");
    CHECK_EQ(j.value("ok", false), true, "value(ok)");

    j["name"] = "lisi";
    CHECK_EQ(j.value("name", std::string()), std::string("lisi"), "覆盖已有键");
    CHECK_EQ(j.size(), size_t(3), "size 不变");

    j["nested"]["deep"]["x"] = 1;
    CHECK(j.contains("nested"), "contains(nested)");
    CHECK(j["nested"]["deep"].contains("x"), "链式写入");

    JsonValue a = JsonValue::make_array();
    a.push_back(1);
    a.push_back("two");
    a.push_back(true);
    CHECK_EQ(a.size(), size_t(3), "array size");
    CHECK_EQ(a[0].as_number(0), 1.0, "array[0]");
    CHECK_EQ(a[1].as_string(""), std::string_view("two"), "array[1]");

    a[4] = 5;
    CHECK_EQ(a.size(), size_t(5), "越界扩容");
    // 注意：a[i] 走的是**可变** operator[]，它会扩容并返回引用，
    // 所以判断 null 要直接看 array[i]。
    CHECK(a.array[3].is_null(), "中间填 null");
    CHECK_EQ(a[4].as_number(0), 5.0, "a[4]");

    JsonValue s = JsonValue::make_object();
    s.set("k", "v");
    s.set("n", 7);
    CHECK_EQ(s.value("k", std::string()), std::string("v"), "set string");
    CHECK_EQ(s.value("n", 0), 7, "set int");
}

static void test_read() {
    std::printf("[读侧]\n");

    const std::string text =
        R"({"success":true,"errCode":"0","errMessage":"ok",)"
        R"("data":{"dataList":[{"id":1,"name":"a"},{"id":2,"name":"b"}],)"
        R"("pageNum":1,"total":100},"nullable":null,"num":3.5})";

    auto dom = mws::json::parse(text);

    CHECK(dom.is_object(), "根是对象");
    CHECK_EQ(dom.value("success", false), true, "bool");
    CHECK_EQ(dom.value("errCode", std::string()), std::string("0"), "string");
    CHECK_EQ(dom.value("num", 0.0), 3.5, "double");

    CHECK_EQ(dom.value("notExist", std::string("dflt")), std::string("dflt"), "缺失 -> fallback");
    CHECK_EQ(dom.value("errCode", 0), 0, "类型不匹配 -> fallback");

    CHECK(dom.find("nullable") && dom.find("nullable")->is_null(), "null 值");

    // 点号路径
    const JsonValue* p = dom.at_path("data.pageNum");
    CHECK(p && p->as_number(0) == 1.0, "at_path");
    CHECK(dom.at_path("data.notExist") == nullptr, "at_path 找不到");

    // value() 只查顶层键
    CHECK_EQ(dom.value("data", 0), 0, "value 不做路径解析");

    // value_at_path() 支持点号路径
    CHECK_EQ(dom.value_at_path("data.pageNum", 0), 1, "value_at_path");
    CHECK_EQ(dom.value_at_path("data.notExist", 99), 99, "value_at_path 找不到");
    CHECK_EQ(dom.value_at_path("data.total", 0LL), 100LL, "value_at_path long long");

    // value() 返回 std::string（字面量 fallback 也一样）
    std::string name = dom.value("errCode", "");
    CHECK_EQ(name, std::string("0"), "value 返回 std::string");
    CHECK_EQ(name.size(), size_t(1), "可以调 .size()");

    // 数组遍历
    const JsonValue* list = dom.at_path("data.dataList");
    CHECK(list && list->as_array().size() == 2, "dataList 大小");
}

static void test_dump() {
    std::printf("[dump]\n");

    JsonValue j = JsonValue::make_object();
    j["b"] = 2;
    j["a"] = 1;
    j["s"] = "x";
    j["arr"] = JsonValue::make_array();
    j["arr"].push_back(1);
    j["arr"].push_back(2);

    std::string compact = j.dump();
    CHECK_EQ(compact, std::string(R"({"b":2,"a":1,"s":"x","arr":[1,2]})"), "紧凑输出");

    std::string pretty = j.dump(2);
    CHECK(pretty.find('\n') != std::string::npos, "缩进含换行");
    CHECK(pretty.find("  \"a\": 1") != std::string::npos, "缩进格式");

    auto reparsed = mws::json::parse(compact);
    CHECK_EQ(reparsed.value("a", 0), 1, "往返一致");

    CHECK_EQ(mws::json::to_json(j), compact, "to_json(dom) 可用");

    JsonValue empty_o = JsonValue::make_object();
    CHECK_EQ(empty_o.dump(), std::string("{}"), "空对象");
    JsonValue empty_a = JsonValue::make_array();
    CHECK_EQ(empty_a.dump(), std::string("[]"), "空数组");

    // 数字格式：整数不带小数点
    JsonValue n = JsonValue::make_object();
    n["i"] = 42;
    n["d"] = 3.5;
    CHECK_EQ(n.dump(), std::string(R"({"i":42,"d":3.5})"), "数字格式");
}

static void test_typed() {
    std::printf("[强类型]\n");

    struct User {
        int         id;
        std::string name;
    };

    User u{7, "bob"};
    std::string s = mws::json::to_json(u);
    CHECK_EQ(s, std::string(R"({"id":7,"name":"bob"})"), "反射序列化");

    User back = mws::json::from_json<User>(s);
    CHECK_EQ(back.id, 7, "反序列化 id");
    CHECK_EQ(back.name, std::string("bob"), "反序列化 name");
}

static void test_generic_assign() {
    std::printf("[泛型赋值]\n");

    struct Range {
        std::string start;
        std::string end;
        std::map<std::string, int> counts;
    };

    std::vector<Range> ranges;
    ranges.push_back({"2026-01-01", "2026-01-07", {{"TK1", 3}, {"TK2", 5}}});
    ranges.push_back({"2026-01-08", "2026-01-14", {{"TK1", 1}}});

    JsonValue result = JsonValue::new_object();
    result["weeks"] = ranges;
    result["total"] = std::map<std::string, int>{{"TK1", 4}};

    CHECK_EQ(result["weeks"].size(), size_t(2), "vector<struct> 大小");
    CHECK_EQ(result["weeks"][0]["start"].as_string(""),
             std::string("2026-01-01"), "嵌套字段");
    CHECK_EQ(static_cast<int>(result["weeks"][0]["counts"]["TK2"].as_number(0)), 5, "嵌套 map");
    CHECK_EQ(static_cast<int>(result["total"]["TK1"].as_number(0)), 4, "map 赋值");

    // 标量直接赋值
    result["n"] = 42;
    result["s"] = "str";
    result["b"] = true;
    CHECK_EQ(result.value("n", 0), 42, "int 赋值");
    CHECK_EQ(result.value("s", std::string()), std::string("str"), "string 赋值");
    CHECK_EQ(result.value("b", false), true, "bool 赋值");
}

struct FileRecord { int id; std::string name; };

static void test_file_io() {
    std::printf("[文件读写]\n");
    namespace fs = std::filesystem;
    fs::path dir = fs::temp_directory_path() / "mws_json_file_test";
    fs::create_directories(dir);
    fs::path path = dir / "record.json";
    FileRecord value{42, "mws"};
    std::string error;

    CHECK(mws::json::to_file(path.string(), value, 2, &error), "to_file 成功");
    CHECK(error.empty(), "to_file 无错误信息");
    auto loaded = mws::json::from_file<FileRecord>(path.string(), &error);
    CHECK(loaded.has_value(), "from_file 成功");
    if (loaded) {
        CHECK_EQ(loaded->id, 42, "from_file id");
        CHECK_EQ(loaded->name, std::string("mws"), "from_file name");
    }
    auto dom = mws::json::parse_file(path.string(), &error);
    CHECK(dom.has_value(), "parse_file 成功");
    if (dom) CHECK_EQ(dom->value("name", std::string()), std::string("mws"), "parse_file DOM");

    { std::ofstream f(path, std::ios::binary | std::ios::trunc); f << "\xEF\xBB\xBF" << "{\"id\":1,\"name\":\"bom\"}"; }
    auto bom = mws::json::from_file<FileRecord>(path.string(), &error);
    CHECK(bom.has_value() && bom->name == "bom", "识别 UTF-8 BOM");
    auto bom_dom = mws::json::from_file<JsonValue>(path.string(), &error);
    CHECK(bom_dom.has_value() && bom_dom->value("name", std::string()) == "bom",
          "from_file<JsonValue> 返回 DOM");

    error.clear();
    CHECK(!mws::json::parse_file((dir / "missing.json").string(), &error).has_value(), "文件不存在返回 nullopt");
    CHECK(!error.empty(), "文件不存在填充错误信息");

    JsonValue dom_value = JsonValue::make_object();
    dom_value["k"] = static_cast<const char*>(nullptr);
    CHECK(dom_value.dump() == R"({"k":null})", "空 const char* 写为 JSON null");

    fs::remove_all(dir);
}

static void test_object_proxy_index_invalidation() {
    JsonValue v = JsonValue::make_object();
    for (int i = 0; i < 20; ++i) {
        v[std::to_string(i)] = i;
    }
    CHECK_EQ(v.value("19", 0), 19, "索引建立后可查找");
    // ObjectProxy::clear() 通过 Object& 绕过显式写入路径；索引必须重建，
    // 否则 find() 会按旧下标访问越界元素。
    v.object.clear();
    CHECK(v.find("19") == nullptr, "proxy clear 后旧索引失效");
    v["fresh"] = 1;
    CHECK_EQ(v.value("fresh", 0), 1, "proxy clear 后可继续写入并查找");
}

static void test_wrong_type_proxy_no_shared_state_leak() {
    JsonValue v = JsonValue::make_object();
    v["wrong"] = "string";
    v["wrong"].array.push_back(123);

    JsonValue other = JsonValue::make_object();
    other["other"] = "string";
    CHECK(other["other"].array.empty(), "错误类型代理写操作不污染其它节点");
    CHECK(v.dump() == R"({"wrong":"string"})", "错误类型代理写操作不修改自身");
}

int main() {
    std::printf("=== mws::json 测试 ===\n");
    test_write();
    test_read();
    test_dump();
    test_typed();
    test_generic_assign();
    test_file_io();
    test_object_proxy_index_invalidation();
    test_wrong_type_proxy_no_shared_state_leak();

    if (g_fail == 0) {
        std::printf("\n全部通过\n");
        return 0;
    }
    std::printf("\n%d 个断言失败\n", g_fail);
    return 1;
}
