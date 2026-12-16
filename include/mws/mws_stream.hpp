// ===========================================================================
// mws_stream.hpp —— 流式响应扩展（目录列表 / 静态文件挂载）
//
// 核心的 SSE、Content Provider、文件流式发送已经内置在 mws.hpp 里：
//   res.sse() / res.content_provider() / res.file(path)
//
// 本文件提供开箱即用的高层封装（mws::staticfiles）：
//   DirectoryListing —— 目录列表页面
//   StaticFiles      —— 静态文件服务（Range / ETag / 目录列表）
// ===========================================================================
#pragma once

#ifndef MWS_MOD_STREAM
#define MWS_MOD_STREAM

#include "mws.hpp"
#include "mws_compress.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace mws {
namespace staticfiles {

// ===========================================================================
// 路径安全 —— 静态文件服务的核心防护
//
// 目录列表和静态文件服务共用同一套检查。
// ===========================================================================
namespace path_guard {

// 检查相对路径里有没有危险成分，拒绝 ".."、"\""、盘符（"C:"）。
//
// 直接禁 ".." 而不是规范化后再判断：lexically_normal 不处理符号链接，
// 而且 "..." 这种名字是合法文件名（会被误伤，但安全优先）。
[[nodiscard]] inline bool looks_dangerous(std::string_view rel) {
    return rel.find("..") != std::string_view::npos ||
           rel.find('\\') != std::string_view::npos ||
           (rel.size() >= 2 && rel[1] == ':');
}

// 把相对路径拼到 root 下，并确认没有逃出 root。
// 返回 false 表示路径不合法（穿越 / 不存在 / 出错）。
//
// root 本身可能是符号链接（/var/www -> /data/www），请求路径也可能通过
// 符号链接绕出去，所以两边都 canonical 化，再做前缀匹配。
[[nodiscard]] inline bool resolve_within(std::string_view root, std::string_view rel,
                           std::filesystem::path& out) {
    std::error_code ec;

    // root 自身要能解析出来
    auto canon_root = std::filesystem::weakly_canonical(
        std::filesystem::path(root), ec);
    if (ec) return false;

    auto full = std::filesystem::path(root) / std::filesystem::path(std::string(rel));

    auto canon_full = std::filesystem::weakly_canonical(full, ec);
    if (ec) return false;

    // 前缀比较：full 必须以 root 开头。
    // 要加分隔符判断，否则 "/data/wwwsecret" 会被误判成 "/data/www" 的子路径。
    auto root_str = canon_root.string();
    auto full_str = canon_full.string();
    if (full_str.size() < root_str.size()) return false;
    if (!full_str.starts_with(root_str)) return false;
    if (full_str.size() > root_str.size()) {
        // root_str 结尾是分隔符的情况不用再查
        char last = root_str.back();
        bool root_ends_with_sep = (last == '/' || last == '\\');
        if (!root_ends_with_sep) {
            char next = full_str[root_str.size()];
            if (next != '/' && next != '\\') return false;
        }
    }

    out = full;
    return true;
}

}  // namespace path_guard

// ===========================================================================
// 1. 目录列表
//
// 生成 HTML 目录索引页（/ -> 列出 a.txt b.png subdir/，/sub/ -> subdir 里的内容）。
// 特性：路径穿越防护、父目录链接（..）、目录优先 + 名称排序、
//       文件大小 / 修改时间、HTML 转义（防 XSS）。
// ===========================================================================
class DirectoryListing {
public:
    explicit DirectoryListing(std::string root) : root_(std::move(root)) {}

    // 是否显示父目录链接
    DirectoryListing& show_parent(bool v) {
        show_parent_ = v;
        return *this;
    }

    // 目录索引页的标题
    DirectoryListing& title(std::string v) {
        title_ = std::move(v);
        return *this;
    }

    // 生成目录列表 HTML
    //
    // rel: 相对于 root 的路径（"" 表示根目录）
    // 返回 false 表示目录不存在
    [[nodiscard]] bool render(std::string_view rel, std::string& out_html) const {
        // ---- 路径穿越防护 ----
        if (path_guard::looks_dangerous(rel)) {
            return false;
        }

        std::filesystem::path full;
        if (!path_guard::resolve_within(root_, rel, full)) {
            return false;
        }

        std::error_code ec;
        if (!std::filesystem::is_directory(full, ec) || ec) {
            return false;
        }

        // ---- 收集条目 ----
        struct Entry {
            std::string name;
            bool is_dir = false;
            uintmax_t size = 0;
            std::string modified;
        };
        std::vector<Entry> entries;

        for (auto it = std::filesystem::directory_iterator(
                 full, std::filesystem::directory_options::skip_permission_denied, ec);
             it != std::filesystem::directory_iterator(); it.increment(ec)) {
            if (ec) break;
            Entry e;
            e.name = it->path().filename().string();

            // 每个 filesystem 查询前都要 ec.clear()：带 error_code 重载的函数
            // 成功时不会清除调用方传入的 ec，上一条查询的错误会粘到下一次判断。
            ec.clear();
            e.is_dir = it->is_directory(ec);

            if (!e.is_dir) {
                ec.clear();
                e.size = it->file_size(ec);
                if (ec) e.size = 0;
            }

            ec.clear();
            auto mt = it->last_write_time(ec);
            if (!ec) {
                // 转成可读的本地时间
                auto sys = std::chrono::time_point_cast<std::chrono::seconds>(
                    mt - std::filesystem::file_time_type::clock::now() +
                    std::chrono::system_clock::now());
                std::time_t tt = std::chrono::system_clock::to_time_t(sys);
                char buf[64];
                std::tm tm = detail::localtime_of(tt);
                std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
                e.modified = buf;
            }
            entries.push_back(std::move(e));
        }

        // 目录优先，然后按名称排序
        std::sort(entries.begin(), entries.end(),
                  [](const Entry& a, const Entry& b) {
                      if (a.is_dir != b.is_dir) return a.is_dir;
                      return a.name < b.name;
                  });

        // ---- 生成 HTML ----
        std::string out;
        out.reserve(1024 + entries.size() * 128);

        // 标题只转义一次，<title> 和 <h1> 共用。
        std::string esc_title;
        if (title_.empty()) {
            // "Index of " 无需转义，直接追加；rel 单独转义，避免整串拼接临时量。
            esc_title.reserve(9 + rel.size() + 16);
            esc_title += "Index of ";
            detail::html_escape(esc_title, rel);
        } else {
            esc_title = detail::html_escape(std::string_view(title_));
        }

        out += "<!DOCTYPE html>\n<html><head><meta charset=\"utf-8\">";
        out += "<title>";
        out += esc_title;
        out += "</title>\n";
        out += "<link rel=\"icon\" type=\"image/svg+xml\" href=\"data:image/svg+xml,"
               "%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'%3E"
               "%3Crect width='64' height='64' rx='12' fill='%230f172a'/%3E"
               "%3Crect x='9' y='10' width='46' height='32' rx='5' fill='none' stroke='%2338bdf8' stroke-width='4'/%3E"
               "%3Cpath d='M18 21l9 6-9 6' fill='none' stroke='%2338bdf8' stroke-width='4' stroke-linecap='round' stroke-linejoin='round'/%3E"
               "%3Cpath d='M31 35h11' stroke='%2334d399' stroke-width='4' stroke-linecap='round'/%3E"
               "%3Ccircle cx='19' cy='52' r='3.5' fill='%2334d399'/%3E"
               "%3Ccircle cx='32' cy='52' r='3.5' fill='%23fbbf24'/%3E"
               "%3Ccircle cx='45' cy='52' r='3.5' fill='%23f87171'/%3E"
               "%3C/svg%3E\">\n";
        out += "<style>"
               "body{font-family:system-ui,-apple-system,Segoe UI,sans-serif;"
               "width:70%;margin:2rem auto;padding:0 1rem;color:#222}"
               "@media(max-width:640px){body{width:92%}}"
               "h1{font-size:1.4rem;border-bottom:2px solid #eee;padding-bottom:.5rem}"
               "table{border-collapse:collapse;width:100%}"
               "th,td{text-align:left;padding:.45rem .6rem;border-bottom:1px solid #f2f2f2}"
               "th{background:#fafafa;font-weight:600}"
               "a{text-decoration:none;color:#0b57d0}a:hover{text-decoration:underline}"
               ".dir{font-weight:600}.size,.date{color:#777;white-space:nowrap;"
               "font-variant-numeric:tabular-nums}"
               "</style></head><body>\n";
        out += "<h1>";
        out += esc_title;
        out += "</h1>\n";
        out += "<table><thead><tr><th>Name</th><th>Size</th><th>Modified</th>"
               "</tr></thead><tbody>\n";

        // 父目录
        if (show_parent_ && !rel.empty()) {
            std::string parent = parent_path(rel);
            out += "<tr><td><a href=\"";
            detail::html_escape(out, parent);
            out += "\">../</a></td><td class=\"size\">-</td>"
                   "<td class=\"date\">-</td></tr>\n";
        }

        for (auto& e : entries) {
            out += "<tr><td><a href=\"";
            { std::string enc; enc.reserve(e.name.size()); url::encode_into(enc, e.name); detail::html_escape(out, enc); }
            if (e.is_dir) out += "/";
            out += "\">";
            detail::html_escape(out, e.name);
            if (e.is_dir) out += "/";
            out += "</a></td><td class=\"size\">";
            if (e.is_dir) {
                out += "-";
            } else {
                out += human_size(e.size);
            }
            out += "</td><td class=\"date\">";
            detail::html_escape(out, e.modified);
            out += "</td></tr>\n";
        }

        out += "</tbody></table>\n";
        out += "<hr><p style=\"color:#888;font-size:.85rem\">";
        detail::append_int(out, entries.size());
        out += " item(s) &middot; mws</p>\n";
        out += "</body></html>\n";

        out_html = std::move(out);
        return true;
    }

    // HTML 转义 / URL 编码直接用 mws::detail::html_escape 与 mws::url::encode_into，
    // 和其它地方共用同一份实现，避免规则不一致。

    // 人类可读的文件大小
    static std::string human_size(uintmax_t n) {
        static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
        double v = static_cast<double>(n);
        int u = 0;
        while (v >= 1024.0 && u < 4) {
            v /= 1024.0;
            ++u;
        }
        if (u == 0) {
            std::string s; s.reserve(24);
            detail::append_int(s, n);
            s += " B";
            return s;
        }
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.1f %s", v, units[u]);
        return buf;
    }

    // 求父目录路径（带尾斜杠）
    static std::string parent_path(std::string_view rel) {
        auto slash = rel.rfind('/');
        if (slash == std::string_view::npos) return "./";
        std::string out;
        out.reserve(slash + 1 + 3);
        out.append(rel.substr(0, slash + 1));
        out += "../";
        return out;
    }

private:
    std::string root_;
    bool show_parent_ = true;
    std::string title_;
};

// ===========================================================================
// 2. StaticFiles —— 静态文件服务（增强版）
//
//   mws::staticfiles::StaticFiles files{"./public"};
//   files.serve(srv, "/static");
//   files.directory_listing(true);
//   files.index("index.html");
//
// 用 res.file() 实现，所以支持 Range 请求、目录列表、自定义 404 页面。
// ===========================================================================
class StaticFiles {
public:
    explicit StaticFiles(std::string root) : root_(std::move(root)) {}

    StaticFiles& index(std::string name) {
        index_ = std::move(name);
        return *this;
    }

    StaticFiles& cache_control(std::string value) {
        cache_control_ = std::move(value);
        return *this;
    }

    // 是否对目录生成列表页
    StaticFiles& directory_listing(bool v) {
        dir_listing_ = v;
        return *this;
    }

    // 是否协商预压缩变体（.br / .gz 与原文件同目录同名）
    StaticFiles& precompressed(bool v = true) {
        precompressed_ = v;
        return *this;
    }
    [[nodiscard]] bool precompressed() const noexcept { return precompressed_; }

    // 挂载到服务器
    //
    // 必须用 get("/*") + head("/*")，不能用 any("/*")：
    // uWS 的路由树里，ANY 方法节点排在最后、通配 "*" 排在静态段之后，
    // 而 mws 自己的 catch-all 也是 ANY 方法节点下的 "/*"。
    // uWS 的 HttpRouter::add() 会先 remove 同 pattern 同优先级的旧路由，
    // 两个 any("/*") 互相替换，后注册的赢 —— 静态服务会把兜底路由顶掉。
    // 用具体的 GET / HEAD 就进不同的树，不会冲突。代价是未命中的 GET
    // 会走到静态服务（返回 404）而不是兜底路由。
    template <typename S>
    void serve(S& srv, std::string url_prefix = "/static") {
        if (!url_prefix.empty() && url_prefix.back() == '/') {
            url_prefix.pop_back();
        }
        // 非根挂载：注册前缀通配，多个 StaticFiles 可共存、各管各的前缀，
        // 且不与根 "/*" 冲突（路由树里静态段优先于通配）。
        // 根挂载（url_prefix==""）：保持旧的 get("/*") 行为。
        auto handler = [self = std::shared_ptr<StaticFiles>(this, [](StaticFiles*){}),
                        url_prefix](const Req& req, Res& res) {
            std::string_view path = req.path();
            if (!url_prefix.empty()) {
                if (path.size() <= url_prefix.size() || !path.starts_with(url_prefix)) {
                    res.fail(status::NOT_FOUND, "not found");
                    return;
                }
                char nc = path[url_prefix.size()];
                if (nc != '/' && nc != '\0') {
                    res.fail(status::NOT_FOUND, "not found");
                    return;
                }
                std::string_view rel = path.substr(url_prefix.size());
                if (!rel.empty() && rel.front() == '/') rel.remove_prefix(1);
                self->handle(rel, req, res);
                return;
            }
            std::string_view rel = path;
            if (!rel.empty() && rel.front() == '/') rel.remove_prefix(1);
            self->handle(rel, req, res);
        };
        if (url_prefix.empty()) {
            srv.get("/*", handler);
            srv.head("/*", handler);
        } else {
            srv.get(url_prefix + "/*", handler);
            srv.head(url_prefix + "/*", handler);
        }
    }

    // 处理一个相对路径。
    // 返回 void 而不是 bool：一定会写出响应（找不到 404、穿越 403），
    // 恒真的 bool 返回值容易让人误以为 false = 没处理、交给别人接手。
    void handle(std::string_view rel, const Req& req, Res& res) {
        if (!rel.empty() && rel.front() == '/') rel.remove_prefix(1);

        // ---- 路径穿越防护 ----
        if (path_guard::looks_dangerous(rel)) {
            res.fail(status::FORBIDDEN, "forbidden path");
            return;
        }

        std::filesystem::path full;
        if (!path_guard::resolve_within(root_, rel, full)) {
            // 分不清是穿越还是不存在，统一报 403，避免用状态码探测文件系统结构。
            res.fail(status::FORBIDDEN, "forbidden path");
            return;
        }

        std::error_code ec;

        // ---- 目录 -> 列表页 / index.html ----
        // 每次 filesystem 查询前都要 ec.clear()：带 error_code 重载的函数
        // 成功时不会清除传入的 ec，上一行 is_directory() 留下的 ENOENT
        // 会让后面的 is_regular_file() 即使成功也被 `|| ec` 判成失败。
        ec.clear();
        if (std::filesystem::is_directory(full, ec) && !ec) {
            std::string_view dir_rel = rel;
            if (!dir_rel.empty() && dir_rel.back() == '/') {
                dir_rel.remove_suffix(1);
            }
            // 先看有没有 index.html
            std::filesystem::path index_file = full / index_;
            ec.clear();
            if (!index_.empty() && std::filesystem::is_regular_file(index_file, ec) && !ec) {
                serve_file(index_file, req, res);
                return;
            }
            if (dir_listing_) {
                std::string html;
                DirectoryListing dl(root_);
                if (dl.render(dir_rel, html)) {
                    // html() 自己会设 Content-Type
                    res.html(html);
                    return;
                }
            }
            res.fail(status::NOT_FOUND, "not found");
            return;
        }

        ec.clear();
        if (!std::filesystem::is_regular_file(full, ec) || ec) {
            res.fail(status::NOT_FOUND, "not found");
            return;
        }

        serve_file(full, req, res);
    }

    // 发送一个已确认存在的文件：Cache-Control + 预压缩协商 + res.file()
    void serve_file(const std::filesystem::path& full, const Req& req, Res& res) {
        if (!cache_control_.empty()) {
            res.header("Cache-Control", cache_control_);
        }
        if (precompressed_) {
            res.vary("Accept-Encoding");
            // 与 compress 一致：用零分配的 AcceptEncodingTable 解析。
            // 显式 q=0 拒绝优先于通配 "*"；缺省时才看通配。
            compress::AcceptEncodingTable ae =
                compress::parse_accept_encoding_fast(req.header("Accept-Encoding"));
            double wildcard = ae.quality_of("*");
            auto quality = [&](std::string_view tok) {
                double q = ae.quality_of(tok);
                return q >= 0.0 ? q : (wildcard > 0.0 ? wildcard : -1.0);
            };
            struct Var { const char* ext; const char* enc; double q; };
            // 按 q 降序、其次服务器偏好（br > gzip）选优先候选。
            Var vars[2] = {{".br", "br", quality("br")},
                           {".gz", "gzip", quality("gzip")}};
            if (vars[1].q > vars[0].q) std::swap(vars[0], vars[1]);
            for (const Var& v : vars) {
                if (v.q <= 0.0) continue;
                std::filesystem::path cand = full;
                cand += v.ext;
                std::error_code ec2;
                if (std::filesystem::is_regular_file(cand, ec2) && !ec2) {
                    if (!res.file(cand, std::nullopt, std::nullopt, v.enc,
                                  detail::mime_of(full))) return;
                    return;
                }
            }
        }
        // res.file() 内部处理 Range / ETag / 304 / 分块读取。
        // 返回 false = 没发出去（客户端已断开 / 响应已发送过），
        // 这时不能再发错误响应 —— 响应通道已经关了。
        if (!res.file(full)) return;
    }

private:
    std::string root_;
    std::string index_ = "index.html";
    std::string cache_control_ = "public, max-age=3600";
    bool dir_listing_ = false;  // 安全默认：不暴露目录结构，显式开启
    bool precompressed_ = true;
};

}  // namespace staticfiles
}  // namespace mws

#endif // MWS_MOD_STREAM
