// ===========================================================================
// sanitizer_stub_req.hpp —— **仅供 sanitizer 测试用**的 Req 桩
//
// 目的：
//   mws_validate.hpp 需要 mws.hpp（因为 Validator::for_request 收 const Req&），
//   而 mws.hpp 会拉进 uWebSockets / zlib ——
//
//   * MinGW 编译：这没问题（整个库就是这么编的）
//   * clang 的 MSVC sanitizer target：MinGW 的 zlib 头和 MSVC 的 CRT 头
//     混在一起会炸（EINVAL/ERANGE 之类都找不到）
//
//   所以这里给一个**最小 Req 桩**，只实现 mws_validate.hpp 真正用到的 4 个方法：
//     query(name) / param(name) / header(name) / query_params()
//
// ⚠️ 这不是库的正式代码，只是测试辅助。
//    真实的 Req 行为由 tests/validate_test.cpp 覆盖（那里链的是真服务器）。
// ===========================================================================
#pragma once

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace mws {

// 最小 Req 桩 —— 只为让 mws_validate.hpp 能独立编译
class Req {
public:
    // 预置一些值，方便测试
    void stub_query(std::string k, std::string v) { query_[std::move(k)] = std::move(v); }
    void stub_param(std::string k, std::string v) { param_[std::move(k)] = std::move(v); }
    void stub_header(std::string k, std::string v) { header_[std::move(k)] = std::move(v); }

    [[nodiscard]] std::string_view query(std::string_view name) const {
        auto it = query_.find(std::string(name));
        return it == query_.end() ? std::string_view{} : std::string_view(it->second);
    }
    [[nodiscard]] std::string_view param(std::string_view name) const {
        auto it = param_.find(std::string(name));
        return it == param_.end() ? std::string_view{} : std::string_view(it->second);
    }
    [[nodiscard]] std::string_view header(std::string_view name) const {
        auto it = header_.find(std::string(name));
        return it == header_.end() ? std::string_view{} : std::string_view(it->second);
    }
    [[nodiscard]] const std::map<std::string, std::string>& query_params() const {
        return query_;
    }

private:
    std::map<std::string, std::string> query_;
    std::map<std::string, std::string> param_;
    std::map<std::string, std::string> header_;
};

}  // namespace mws
