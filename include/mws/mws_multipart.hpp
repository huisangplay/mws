// ===========================================================================
// mws_multipart.hpp -- 服务端 multipart/form-data 解析 + 流式请求体
//
// 设计：
//   * 解析器是增量式的：喂多少解析多少，不需要等 body 收齐
//   * 文件部分可以边收边落盘（stream_to_file），内存占用恒定
//   * 字段部分小于阈值时缓冲成 string，超过阈值转成临时文件
//
// 只依赖标准库，自带边界解析（不依赖 uWS 的 MultipartParser），
// 以便精确控制流式落盘行为。
// ===========================================================================
#pragma once

#ifndef MWS_MOD_MULTIPART
#define MWS_MOD_MULTIPART

#include <algorithm>
#include <cctype>
#include <concepts>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mws_http.hpp"
#include "mws_str.hpp"

namespace mws {
namespace multipart {

// ===========================================================================
// MultipartPart -- 一个表单部件（字段或文件）
// ===========================================================================
class MultipartPart {
public:
    MultipartPart() = default;

    // ---- 元信息 ----

    // 表单字段名（Content-Disposition 里的 name=）
    [[nodiscard]] const std::string& name() const { return name_; }
    // 文件名（Content-Disposition 里的 filename=），字段部分为空
    [[nodiscard]] const std::string& filename() const { return filename_; }
    // Content-Type，缺省为 application/octet-stream
    [[nodiscard]] const std::string& content_type() const { return content_type_; }
    // 该部件的所有头（原始名字，小写）
    [[nodiscard]] const std::vector<std::pair<std::string, std::string>>& headers() const {
        return headers_;
    }

    // ---- 内容访问 ----

    // 完整内容（字段部分 / 小文件）
    [[nodiscard]] const std::string& content() const { return content_; }

    // 是否是文件（有 filename）
    [[nodiscard]] bool is_file() const { return !filename_.empty(); }
    // 内容是否已转存到临时文件
    //
    // 单一事实来源：只看 temp_path_ 是否为空。
    [[nodiscard]] bool spilled() const { return !temp_path_.empty(); }
    // 落盘后的临时文件路径（spilled() 为真时有效）
    [[nodiscard]] const std::string& temp_path() const { return temp_path_; }

    // 把内容追加到输出流（已落盘则从文件复制，否则从内存写）。
    // 返回 false 表示写失败。
    [[nodiscard]] bool write_to(std::ostream& os) const {
        if (spilled()) {
            std::ifstream in(temp_path_, std::ios::binary);
            if (!in) return false;
            char buf[64 * 1024];
            while (in.read(buf, sizeof(buf)) || in.gcount() > 0) {
                os.write(buf, in.gcount());
                if (!os) return false;
            }
            return true;
        }
        os.write(content_.data(), static_cast<std::streamsize>(content_.size()));
        return static_cast<bool>(os);
    }

    // =========================================================================
    // 流式落盘
    //
    //   part.stream_to_file("uploads/" + part.filename());
    //
    // 在部件结束前（on_part 的数据回调里）调用即可边收边写；
    // 返回 false 表示打开文件失败。
    //
    // [[nodiscard]]：打开失败时什么都没发生，忽略返回值 = 上传文件静默丢失。
    // =========================================================================
    [[nodiscard]] bool stream_to_file(std::string_view path) {
        if (!file_.is_open()) {
            file_.open(std::string(path), std::ios::binary | std::ios::trunc);
            if (!file_) return false;
        }
        return true;
    }

    // 当前部件已接收的字节数
    [[nodiscard]] size_t bytes_received() const { return bytes_; }

    // =========================================================================
    // 安全的文件名（防路径穿越）
    //
    //   part.stream_to_file("uploads/" + part.safe_filename());
    //
    // filename 来自客户端，完全不可信（"../../etc/passwd"、"/etc/shadow"），
    // 直接拼进存储路径就是路径穿越漏洞。
    //
    // 处理：去掉所有路径分隔符和目录标记、控制字符、Windows 保留字符
    // （<>:"/\|?*），空则用 fallback。返回值只含安全字符，可直接拼进路径。
    // =========================================================================
    [[nodiscard]] std::string safe_filename(std::string fallback = "upload") const {
        std::string out;
        out.reserve(filename_.size());
        // 按字节过滤：char 是 signed 的，高位字节要转成 unsigned 才能和边界比较。
        for (char ch : filename_) {
            const auto c = static_cast<unsigned char>(ch);
            // 路径分隔符和目录标记 —— 直接丢掉
            if (c == '/' || c == '\\') continue;
            // 控制字符
            if (c < 0x20 || c == 0x7f) continue;
            // Windows 保留字符
            if (c == '<' || c == '>' || c == ':' || c == '"' ||
                c == '|' || c == '?' || c == '*') continue;
            out += static_cast<char>(c);
        }

        // 去掉残留的 ".."（分隔符已去掉，但 ".." 不含分隔符，仍可能出现）
        size_t p = 0;
        while ((p = out.find("..", p)) != std::string::npos) {
            out.erase(p, 2);
        }

        // 去掉首尾空白和点
        while (!out.empty() && (out.front() == ' ' || out.front() == '\t' ||
                                out.front() == '.')) out.erase(0, 1);
        while (!out.empty() && (out.back() == ' ' || out.back() == '\t' ||
                                out.back() == '.')) out.pop_back();

        if (out.empty()) return fallback;
        return out;
    }

    // =========================================================================
    // 内部使用
    // =========================================================================
    void set_name(std::string v) { name_ = std::move(v); }
    void set_filename(std::string v) { filename_ = std::move(v); }
    void set_content_type(std::string v) { content_type_ = std::move(v); }
    void set_content(std::string v) { content_ = std::move(v); }
    void add_header(std::string k, std::string v) {
        headers_.emplace_back(std::move(k), std::move(v));
    }

    void append_content(std::string_view data) {
        content_.append(data);
        bytes_ += data.size();
    }

    // 把内存内容刷到流式目标（如果已经打开了流式文件）
    void flush_to_stream() {
        if (file_.is_open() && !content_.empty()) {
            file_.write(content_.data(), static_cast<std::streamsize>(content_.size()));
            if (!file_) {
                // 写盘失败（磁盘满 / 配额 / 权限 / 单文件大小上限）：
                // 必须上报，否则业务拿到一个 bytes_ 正确但内容残缺的文件。
                write_failed_ = true;
            }
            content_.clear();
        }
    }

    // 把内容写入流式文件（每次收到数据块时调用）
    void write_chunk(std::string_view data) {
        if (file_.is_open()) {
            file_.write(data.data(), static_cast<std::streamsize>(data.size()));
            if (!file_) {
                write_failed_ = true;
                return;
            }
            bytes_ += data.size();
            return;
        }
        append_content(data);
    }

    void finish() {
        if (file_.is_open()) {
            flush_to_stream();
            file_.close();
        }
    }

    // 落盘后释放内存
    void release_memory() { content_.clear(); content_.shrink_to_fit(); }

    void set_temp_path(std::string v) { temp_path_ = std::move(v); }

    // ---- 复制支持 ----
    //
    // 含 ofstream（不可拷贝），所以自定义拷贝构造：
    // 只拷贝元信息和内存内容，不拷贝流句柄。
    MultipartPart(const MultipartPart& o)
        : name_(o.name_), filename_(o.filename_),
          content_type_(o.content_type_), headers_(o.headers_),
          content_(o.content_), bytes_(o.bytes_),
          temp_path_(o.temp_path_), write_failed_(o.write_failed_) {}

    MultipartPart& operator=(const MultipartPart&) = delete;
    MultipartPart(MultipartPart&&) = default;
    MultipartPart& operator=(MultipartPart&&) = default;

private:
    std::string name_;
    std::string filename_;
    std::string content_type_ = "application/octet-stream";
    std::vector<std::pair<std::string, std::string>> headers_;
    std::string content_;
    size_t bytes_ = 0;
    std::ofstream file_;
    std::string temp_path_;
    // 流式写盘失败标记（磁盘满 / 配额 / 权限等）。
    // 由 flush_to_stream / write_chunk 置位，最后由 parser 检查并上报。
    bool write_failed_ = false;
public:
    // 写入是否失败过（供 parser 判定整个上传是否成功）
    [[nodiscard]] bool write_failed() const { return write_failed_; }
};

// ===========================================================================
// MultipartParser -- 增量式 multipart/form-data 解析器
//
//   mws::multipart::MultipartParser parser(boundary);
//   parser.on_part([](MultipartPart& part) {
//       if (part.is_file()) part.stream_to_file("uploads/" + part.filename());
//       return true;               // 返回 false 中止解析
//   });
//   parser.on_field([](MultipartPart& part) { /* ... */ });
//   parser.feed(chunk);
//   parser.finish();
//   parser.error();
// ===========================================================================
class MultipartParser {
public:
    using PartCallback = std::function<bool(MultipartPart&)>;

    explicit MultipartParser(std::string boundary)
        : boundary_(std::move(boundary)) {
        // 边界在报文里长这样：  --boundary\r\n
        dash_boundary_ = "--" + boundary_;
        crlf_marker_ = std::string("\r\n") + dash_boundary_;
        lf_marker_ = std::string("\n") + dash_boundary_;
    }

    // 每个新部件开始时调用（此时 part 只有头部信息，没有内容）
    MultipartParser& on_part(PartCallback cb) {
        on_part_ = std::move(cb);
        return *this;
    }

    // 部件内容结束时的回调（普通字段用这个就够了）
    MultipartParser& on_field(PartCallback cb) {
        on_field_ = std::move(cb);
        return *this;
    }
    MultipartParser& max_parts(size_t n) { max_parts_ = n; return *this; }
    MultipartParser& max_total_bytes(size_t n) { max_total_ = n; return *this; }

    // 解析错误信息（空 = 没错误）
    [[nodiscard]] const std::string& error() const { return error_; }

    [[nodiscard]] bool ok() const { return error_.empty(); }

    // 喂一块数据进来
    void feed(std::string_view data) {
        feed_impl(data.data(), data.size());
    }

    // 用 std::span<const char> 风格的范围重载：指针和长度打包成一个值，
    // 不会出现「指针对、长度错」。
    //
    // 但用模板 + 约束限制成「确实是连续范围」才参与重载决议：
    // 否则 std::string 既能转 string_view 又能转 span<const char>，产生歧义。
    template <std::ranges::contiguous_range R>
        requires std::convertible_to<std::ranges::range_value_t<R>, char>
    void feed(R&& r) {
        auto* p = std::ranges::data(r);
        auto n = std::ranges::size(r);
        feed_impl(p, n);
    }

    // 保留 (ptr, len) 形态的便利重载
    void feed(const char* data, size_t len) {
        feed_impl(data, len);
    }

private:
    void feed_impl(const char* data, size_t len) {
        if (!error_.empty()) return;
        if (max_total_ > 0 && received_ + len > max_total_) { set_error("multipart total size exceeds limit"); return; }
        buf_.append(data, len);
        received_ += len;
        process();
    }

public:

    // 结束解析（检查是否有未闭合的部件）。
    // 最后一个部件后面本应有 "--boundary--"，这里对未闭合的情况宽容处理。
    void finish() {
        if (!error_.empty()) return;
        if (in_part_) {
            close_part();
        }
    }

    // 解析出的部件数
    [[nodiscard]] size_t part_count() const { return part_count_; }

    // 已接收的字节数（用于大小限制检查）
    [[nodiscard]] size_t bytes_received() const { return received_; }

private:
    // ---- 解析状态机 ----
    enum State {
        kSeekBoundary,   // 找下一个 "--boundary"
        kBoundaryEnd,    // 已找到 "--boundary"，等后面的 CRLF
        kDone,           // 结束标记已处理
    };

    // 单个部件的头部大小上限（64 KB）。
    // 头部是一次性读入内存的（header_block 是 substr 出来的副本），
    // 不设上限的话客户端发一个几百 MB 的头部就能打爆内存。
    static constexpr size_t kMaxHeaderSize = 64 * 1024;

    // ---- 状态 ----
    std::string boundary_;
    std::string dash_boundary_;
    std::string crlf_marker_;
    std::string lf_marker_;
    std::string buf_;
    std::string error_;
    bool in_part_ = false;
    size_t part_count_ = 0;
    // 安全默认：有界部件数/总量（显式传 0 可恢复“不限制”）
    size_t max_parts_ = 100;
    size_t max_total_ = 8 * 1024 * 1024;
    size_t received_ = 0;
    State state_ = kSeekBoundary;
    PartCallback on_part_;
    PartCallback on_field_;
    std::unique_ptr<MultipartPart> cur_;

    void set_error(std::string msg) {
        if (error_.empty()) error_ = std::move(msg);
    }

    // 主处理循环
    void process() {
        while (true) {
            if (!in_part_) {
                if (!consume_boundary()) return;
            } else {
                if (!consume_part_data()) return;
            }
        }
    }

    // ---- 找边界 ----
    //
    // 报文结构：
    //   --boundary\r\n
    //   Content-Disposition: ...\r\n
    //   \r\n
    //   <数据>\r\n
    //   --boundary\r\n
    //   ...
    //   --boundary--\r\n
    //
    // 状态机：
    //   kSeekBoundary -- 找下一个 "--boundary"
    //   kBoundaryEnd  -- 已找到 "--boundary"，等它后面的 CRLF
    // （分开是因为数据可能分多次到达，这是两个独立事件）
    bool consume_boundary() {
        while (true) {
            if (state_ == kSeekBoundary) {
                size_t pos = buf_.find(dash_boundary_);
                if (pos == std::string::npos) {
                    // 没找到 —— 但末尾可能有「半个边界」。
                    // 保留最后 dash_boundary_.size()-1 个字节，其余丢掉
                    // （边界之前的内容对解析没用，不丢 buffer 会无限增长）。
                    if (buf_.size() >= dash_boundary_.size() - 1) {
                        buf_.erase(0, buf_.size() - (dash_boundary_.size() - 1));
                    }
                    return false;
                }
                // 丢掉边界之前的垃圾数据
                if (pos > 0) buf_.erase(0, pos);
                state_ = kBoundaryEnd;
                continue;
            }

            // kBoundaryEnd：buffer 开头就是 "--boundary"
            size_t after = dash_boundary_.size();
            if (buf_.size() < after + 2) {
                // 数据还不够（等 CRLF）—— 保持状态，等下次 feed
                return false;
            }
            // "--boundary--" 表示结束
            if (buf_[after] == '-' && buf_[after + 1] == '-') {
                buf_.clear();
                state_ = kDone;
                return false;
            }

            // 确定边界行的结尾（CRLF 或 LF）
            size_t line_end = 0;
            if (buf_[after] == '\r' && buf_[after + 1] == '\n') {
                line_end = after + 2;
            } else if (buf_[after] == '\n') {
                line_end = after + 1;
            } else {
                // 不是合法的边界后缀：必须消费掉这段假边界（至少 1 字节），
                // 否则会死循环（find 又在 pos=0 找到同一段 → 状态来回切）。
                // 畸形 multipart 是客户端可控的，这是远程 DoS 风险。
                buf_.erase(0, 1);
                state_ = kSeekBoundary;
                continue;
            }

            // ---- 找部件头的结束位置 ----
            //
            // 这里不消费任何东西：只有头部完整时才一次性消费
            // （边界行 + 头 + 空行），这样数据分多次到达时不会丢状态。
            size_t search_from = line_end;
            size_t hdr_end = buf_.find("\r\n\r\n", search_from);
            size_t sep = 4;
            if (hdr_end == std::string::npos) {
                // 也接受裸 LF
                hdr_end = buf_.find("\n\n", search_from);
                sep = 2;
                if (hdr_end == std::string::npos) {
                    // 头还没收全，等更多数据。
                    //
                    // 上限检查的是「待收头部的大小」，不是整个 buf_：
                    // buf_ 里还有边界行和前置垃圾，
                    // 用 buf_.size() 会把「合法的短头部 + 一大段前置数据」误判成过大。
                    size_t header_len = buf_.size() - search_from;
                    if (header_len > kMaxHeaderSize) {
                        set_error("multipart 头部过大");
                    }
                    return false;
                }
            }

            // 头部已完整 —— 同样要检查大小上限
            // （完整的大头部也要拦，否则限制形同虚设）
            if (hdr_end - search_from > kMaxHeaderSize) {
                set_error("multipart 头部过大");
                return false;
            }

            // 头部完整 —— 一次性消费：边界行 + 头 + 空行
            std::string header_block =
                buf_.substr(line_end, hdr_end - line_end);
            buf_.erase(0, hdr_end + sep);

            state_ = kSeekBoundary;
            if (!begin_part(header_block)) return false;
            return true;
        }
    }

    // ---- 部件头部 ----
    // header_block 是不含空行、不含边界行的原始头部文本。
    bool begin_part(std::string_view header_block) {
        cur_ = std::make_unique<MultipartPart>();
        parse_headers(*cur_, header_block);

        if (max_parts_ > 0 && part_count_ + 1 > max_parts_) { set_error("multipart part count exceeds limit"); return false; }
        in_part_ = true;
        ++part_count_;

        // 通知用户：这个部件开始了
        if (on_part_) {
            if (!on_part_(*cur_)) {
                set_error("multipart 解析被用户中止");
                return false;
            }
        }
        return true;
    }

    static void parse_headers(MultipartPart& part, std::string_view block) {
        size_t pos = 0;
        while (pos < block.size()) {
            size_t eol = block.find("\r\n", pos);
            if (eol == std::string_view::npos) eol = block.size();
            std::string_view line(block.data() + pos, eol - pos);
            pos = eol + 2;

            if (line.empty()) continue;

            size_t colon = line.find(':');
            if (colon == std::string_view::npos) continue;

            std::string key(detail::trim(line.substr(0, colon)));
            detail::lower_inplace(key);
            std::string val(detail::trim(line.substr(colon + 1)));

            part.add_header(key, val);

            if (key == "content-disposition") {  // key 已在上面统一转小写
                auto name = detail::header_param_value(val, "name");
                auto fname = detail::header_param_value(val, "filename");
                if (!name.empty() || !fname.empty()) {
                    part.set_name(name);
                    part.set_filename(fname);
                }
            } else if (key == "content-type") {  // key 已在上面统一转小写
                part.set_content_type(val);
            }
        }
    }

    // ---- 部件数据 ----
    bool consume_part_data() {
        // 找下一个边界："\r\n--boundary" 或 "\n--boundary"。
        //
        // marker 含前导行尾（上一个部件内容的结尾），但 "--boundary"
        // 本身要留在 buffer 里（由 consume_boundary() 处理）。
        // 所以这里只消耗到行尾：
        //   "alice\r\n--BOUND"  ->  消耗 "\r\n" ->  剩下 "--BOUND"
        //   "alice\n--BOUND"    ->  消耗 "\n"   ->  剩下 "--BOUND"
        //
        // 也接受裸 LF：consume_boundary() 和 parse_headers() 都接受，
        // 这里只找 CRLF 的话 LF-only 报文会找不到分隔符，
        // 后面所有内容被当成字段值，且缓冲区无限增长。
        //
        // 顺序很重要：先找 CRLF 版本，再找 LF 版本
        // （反过来会把 "\r\n" 误判成 "\n"，少消耗了 \r）。
        const std::string& crlf_marker = crlf_marker_;
        const std::string& lf_marker = lf_marker_;

        size_t pos = buf_.find(crlf_marker);
        size_t delim_len = 2;   // CRLF
        if (pos == std::string::npos) {
            pos = buf_.find(lf_marker);
            delim_len = 1;      // 裸 LF
        }

        if (pos == std::string::npos) {
            // 数据还没收完：只把确定不是边界前缀的字节交给用户。
            // 末尾可能是 "\r\n--BOU" 这样的半个边界，必须留着。
            //
            // 安全长度 = buf_.size() - (marker.size() - 1)，
            // 用 crlf_marker 的长度（比 lf_marker 长 1）能同时覆盖两种情况。
            size_t keep = crlf_marker.size() - 1;
            if (buf_.size() > keep) {
                std::string_view ready(buf_.data(), buf_.size() - keep);
                // ready 是 buf_ 的视图，写完立刻 erase
                cur_->write_chunk(ready);
                buf_.erase(0, buf_.size() - keep);
            }
            return false;
        }

        // 数据部分是 buf_[0, pos)
        std::string_view data(buf_.data(), pos);
        cur_->write_chunk(data);
        // 消耗数据 + 前导行尾（保留 "--boundary" 给 consume_boundary）
        buf_.erase(0, pos + delim_len);

        close_part();
        return true;
    }

    // 部件结束
    void close_part() {
        if (!cur_) { in_part_ = false; return; }

        cur_->finish();

        // 流式落盘失败（磁盘满 / 配额 / 权限）：整个上传判失败，
        // 不能让业务拿到 bytes_ 正确但内容残缺的文件。
        if (cur_->write_failed()) {
            set_error("multipart: 写入文件失败");
            cur_.reset();
            in_part_ = false;
            return;
        }

        // 文件部件：如果用户开了流式落盘，这里内容已经在文件里
        // 字段部件：走 on_field 回调
        if (on_field_) {
            on_field_(*cur_);
        }
        cur_.reset();
        in_part_ = false;
    }
};

// ===========================================================================
// 流式请求体（BodyStream）
//
//   srv.post("/ingest", [](const mws::Req& req, mws::Res& res) {
//       req.body_stream([](std::string_view chunk, bool last) {
//           return true;    // 返回 false 中止
//       });
//   });
//
// 与 multipart 的区别：body_stream 是原始字节流（不看 Content-Type），
// multipart 是结构化解析（自动拆出字段和文件）。
// ===========================================================================
class BodyStream {
public:
    // 回调签名：(chunk, is_last) -> 继续?
    using ChunkHandler = std::function<bool(std::string_view, bool)>;

    // 开始流式接收
    void on_data(ChunkHandler handler) {
        handler_ = std::move(handler);
        streaming_ = true;
    }

    // 收集全部 body 到内存（等价于传统行为）
    void collect(std::string& out) {
        handler_ = [&out](std::string_view chunk, bool) {
            out.append(chunk);
            return true;
        };
        streaming_ = true;
    }

    [[nodiscard]] bool streaming() const { return streaming_; }
    [[nodiscard]] bool has_handler() const { return static_cast<bool>(handler_); }

    // 已接收的字节数（用于大小限制检查）
    [[nodiscard]] size_t bytes_received() const { return received_; }

    // ---- 内部 ----
    bool feed(std::string_view data, bool is_last) {
        received_ += data.size();
        if (!handler_) return true;
        return handler_(data, is_last);
    }

private:
    ChunkHandler handler_;
    bool streaming_ = false;
    size_t received_ = 0;
};

}  // namespace multipart
}  // namespace mws

#endif // MWS_MOD_MULTIPART
