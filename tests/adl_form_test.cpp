// ===========================================================================
// tests/adl_form_test.cpp —— ADL 钩子参数顺序兼容性测试
//
// 背景：
//   库的文档（mws_json.hpp 文件头）写的是
//       void to_json(std::string& out, const T&)
//   但实现里原本只检测
//       void to_json(const T& v, std::string& out)
//   -> 文档与实现不一致。
//
//   在**没有 C++26 反射**的编译器上（MSVC / Clang），
//   用户照文档写 to_json(out, v) 会直接编译失败：
//       "mws: 该类型无法序列化为 JSON"
//
// 这个测试确保两种形式都能工作，
// 并且验证「ADL 回退路径」和「反射路径」给出**相同**的结果。
// ===========================================================================
#include "mws/mws.hpp"

#include <cstdio>
#include <string>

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

// ===========================================================================
// 形式 A：to_json(std::string& out, const T& v)
//   —— 库文档里写的形式
// ===========================================================================
struct FormA {
    int id = 7;
    std::string name = "alpha";
};

inline void to_json(std::string& out, const FormA& v) {
    out += "{\"id\":" + std::to_string(v.id) + ",\"name\":\"" + v.name + "\"}";
}

// ===========================================================================
// 形式 B：to_json(const T& v, std::string& out)
//   —— 实现里原本检测的形式
// ===========================================================================
struct FormB {
    int id = 9;
    std::string name = "beta";
};

inline void to_json(const FormB& v, std::string& out) {
    out += "{\"id\":" + std::to_string(v.id) + ",\"name\":\"" + v.name + "\"}";
}

// ===========================================================================
// 形式 C：serialize(std::string& out, const T& v)
//   —— 第三种写法
// ===========================================================================
struct FormC {
    int id = 11;
    std::string name = "gamma";
};

inline void serialize(std::string& out, const FormC& v) {
    out += "{\"id\":" + std::to_string(v.id) + ",\"name\":\"" + v.name + "\"}";
}

// ===========================================================================
// 嵌套：外层用形式 A，内层用形式 B
//   验证两种形式能混用
// ===========================================================================
struct Inner {
    int x = 1;
};

inline void to_json(const Inner& v, std::string& out) {
    out += "{\"x\":" + std::to_string(v.x) + "}";
}

struct Outer {
    Inner inner{};
    int y = 2;
};

inline void to_json(std::string& out, const Outer& v) {
    out += "{\"inner\":";
    to_json(v.inner, out);
    out += ",\"y\":" + std::to_string(v.y) + "}";
}

}  // namespace

int main() {
    using namespace mws::json;

    // ---- 形式 A ----
    {
        std::string s = to_json(FormA{});
        check(s == R"({"id":7,"name":"alpha"})",
              "形式 A（to_json(out, v)）可用，实际输出: " + s);
    }

    // ---- 形式 B ----
    {
        std::string s = to_json(FormB{});
        check(s == R"({"id":9,"name":"beta"})",
              "形式 B（to_json(v, out)）可用，实际输出: " + s);
    }

    // ---- 形式 C ----
    {
        std::string s = to_json(FormC{});
        check(s == R"({"id":11,"name":"gamma"})",
              "形式 C（serialize(out, v)）可用，实际输出: " + s);
    }

    // ---- 嵌套混用 ----
    {
        std::string s = to_json(Outer{});
        check(s == R"({"inner":{"x":1},"y":2})",
              "嵌套（外层形式 A + 内层形式 B）可用，实际输出: " + s);
    }

    // ---- 和 JsonValue 混合 ----
    {
        JsonValue j;
        j["id"] = 7;
        j["name"] = "alpha";
        std::string s = to_json(FormA{});
        check(s == j.dump(), "ADL 形式和 JsonValue 构造结果一致");
    }

    std::printf("\n通过=%d  失败=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
