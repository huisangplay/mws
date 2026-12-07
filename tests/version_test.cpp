// ===========================================================================
// tests/version_test.cpp —— 版本宏测试
//
// 验证 MWS_VERSION / MWS_VERSION_MAJOR / ... 这些宏存在且自洽。
//
// 为什么需要：
//   版本宏是用户判断「库版本」的依据。
//   如果宏不存在，用户就得去翻头文件文本 —— 容易出错。
//   如果宏之间不自洽（major/minor/patch 和字符串对不上），
//   用户按数值做条件编译就会做出错误判断。
// ===========================================================================
#include "mws.hpp"

#include <cstdio>
#include <cstring>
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

// 把 "0.1.0" 拆成三个数字
bool parse_version(const char* v, int& ma, int& mi, int& pa) {
    int n = 0;
    int parts[3] = {0, 0, 0};
    int cur = 0;
    for (const char* p = v; ; ++p) {
        if (*p >= '0' && *p <= '9') {
            cur = cur * 10 + (*p - '0');
        } else if (*p == '.' || *p == '\0') {
            if (n < 3) parts[n] = cur;
            ++n;
            cur = 0;
            if (*p == '\0') break;
        } else {
            return false;   // 非法字符
        }
    }
    if (n != 3) return false;
    ma = parts[0];
    mi = parts[1];
    pa = parts[2];
    return true;
}

}  // namespace

int main() {
    // ---- 宏存在 ----
    check(true, "MWS_VERSION 宏已定义");

    std::string ver = MWS_VERSION;

    // ---- 格式 ----
    int ma = 0, mi = 0, pa = 0;
    bool ok = parse_version(MWS_VERSION, ma, mi, pa);
    check(ok, "MWS_VERSION 格式是 MAJOR.MINOR.PATCH（实际: " + ver + "）");

    if (ok) {
        // ---- 字符串和数字宏一致 ----
        check(ma == MWS_VERSION_MAJOR,
              std::string("MAJOR 一致（字符串 ") + std::to_string(ma) +
                  " vs 宏 " + std::to_string(MWS_VERSION_MAJOR) + "）");
        check(mi == MWS_VERSION_MINOR,
              std::string("MINOR 一致（字符串 ") + std::to_string(mi) +
                  " vs 宏 " + std::to_string(MWS_VERSION_MINOR) + "）");
        check(pa == MWS_VERSION_PATCH,
              std::string("PATCH 一致（字符串 ") + std::to_string(pa) +
                  " vs 宏 " + std::to_string(MWS_VERSION_PATCH) + "）");

        // ---- HEX 和数字宏一致 ----
        unsigned long long expect =
            (static_cast<unsigned long long>(MWS_VERSION_MAJOR) << 16) |
            (static_cast<unsigned long long>(MWS_VERSION_MINOR) << 8) |
            static_cast<unsigned long long>(MWS_VERSION_PATCH);
        check(static_cast<unsigned long long>(MWS_VERSION_HEX) == expect,
              std::string("HEX 一致（期望 0x") + std::to_string(expect) + "）");
    }

    // ---- 数值可比较（编译期就用得上）----
    static_assert(MWS_VERSION_MAJOR >= 0, "主版本号不能为负");
    static_assert(MWS_VERSION_HEX >= 0, "HEX 不能为负");
    check(true, "版本宏可用于编译期条件（static_assert 已通过）");

    std::printf("\n通过=%d  失败=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
