// 严格警告下的独立模块编译验证（Clang / GCC 通用）
//
// 目的：确认 mws_json / mws_str / mws_time / mws_url / mws_validate
//       这些纯逻辑模块在严格警告集下完全干净。
//
// 这些头文件是 header-only，且 mws_validate.hpp 通过 MWS_VALIDATE_STANDALONE
// 解耦了 uWebSockets / zlib 依赖，所以可以单独编译
// （ASan/UBSan 冒烟测试也是这么跑的）。
//
// 用法：
//   clang++ -std=c++20 -fsyntax-only -I include/mws tools/clang_strict_check.cpp
#include "mws_json.hpp"
#include "mws_str.hpp"
#include "mws_time.hpp"
#include "mws_url.hpp"

// mws_validate.hpp 需要 standalone 模式（否则会拉进 uWebSockets + zlib）。
#ifndef MWS_VALIDATE_STANDALONE
#define MWS_VALIDATE_STANDALONE
#endif
#include "mws_validate.hpp"

namespace {
// 引用公开入口，让模板实例化路径也被检查到。
// （实际的 API 覆盖面由 tests/sanitizer_smoke_test.cpp 的 263 项断言保证。）
[[maybe_unused]] void touch_all() {
    using namespace mws;

    // JSON：解析 + DOM 访问
    const json::JsonValue v = json::try_parse(R"({"a":1,"b":[2,3]})")
                                  .value_or(json::JsonValue{});
    (void)v.size();
    (void)v.find("a");
    (void)v.is_object();
    (void)v.is_array();

    // 字符串工具
    (void)detail::base64_encode("x");
    (void)detail::as_bytes("x");

    // URL
    (void)url::encode("a b");
    (void)url::decode("a%20b");
    (void)url::parse_query("a=1&b=2");

    // 时间（sys_time 是秒精度）
    (void)time::parse_iso8601("2026-01-01T00:00:00Z");
    (void)time::format_iso8601(std::chrono::time_point_cast<time::seconds>(
                                std::chrono::system_clock::now()));
    (void)time::parse_duration("1s");

    // 校验规则（standalone 模式下依然可用）
    valid::Validator val;
    val.query("id", valid::req_s());
    val.run();
    (void)val.ok();
    (void)val.errors();
}
}  // namespace

int main() { return 0; }
