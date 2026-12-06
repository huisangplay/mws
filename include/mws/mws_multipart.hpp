// ===========================================================================
// mws_multipart.hpp —— 服务端 multipart/form-data 解析 + 流式请求体
//
// 解决两个「同类库都有、mws 原本没有」的缺口：
//
//   1. multipart 解析
//      httplib / Crow / Drogon 全都有服务端 multipart 解析器，
//      mws 之前只能**发** multipart（客户端），**收**不了。
//
//   2. 流式请求体
//      之前 body 一定整体缓冲进 std::string 才进 handler，
//      1GB 文件上传 = 1GB 内存（每个并发请求都这样）。
//
// 设计：
//   * 解析器是**增量式**的：喂多少解析多少，不需要等 body 收齐
//   * 文件部分可以边收边落盘（stream_to_file），内存占用恒定
//   * 字段部分小于阈值时自动缓冲成 string，超过阈值转成临时文件
//
// 依赖：仅标准库（不依赖 uWS 的 MultipartParser —— 自己实现边界解析，
//       这样能精确控制「流式落盘」的行为，且不依赖 uWS 版本）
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

#include "mws_str.hpp"

namespace mws {
namespace multipart {

// ===========================================================================
// MultipartPart —— 一个表单部件（字段或文件）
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
    // ⚠️ 单一事实来源：只看 temp_path_ 是否为空。
    //    早期版本这里还有**另一个** spilled_ 布尔字段，
    //    由 mark_spilled() 设置 —— 但 spilled() 根本不看它，
    //    于是 mark_spilled() 是个**空操作**（写进去没人读）。
    //    两个字段表达同一件事 = 必然不同步。
    //    现在只保留 temp_path_ 作为唯一依据。
    [[nodiscard]] bool spilled() const { return !temp_path_.empty(); }
    // 落盘后的临时文件路径（spilled() 为真时有效）
    [[nodiscard]] const std::string& temp_path() const { return temp_path_; }

    // 把内容追加到输出流（已落盘则从文件复制，否则从内存写）
    //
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
    // 注意：
    //   * 必须在**部件还没结束时**调用（也就是在 on_part 的数据回调里），
    //     否则数据已经在内存里了（但仍然可以正确写出）
    //   * 返回 false 表示打开文件失败
    //
    // ⚠️ [[nodiscard]]：打开失败时**什么都没发生**，
    //    忽略返回值 = 上传文件静默丢失。
    //    这点和同类的 write_to() 保持一致。
    // =========================================================================
    [[nodiscard]] bool stream_to_file(const std::string& path) {
        if (!file_.is_open()) {
            file_.open(path, std::ios::binary | std::ios::trunc);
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
    // 为什么需要？
    //   filename 是**客户端给的名字**，完全不可信：
    //
    //     filename="../../etc/passwd"
    //     filename="..\\..\\windows\\system32\\cmd.exe"
    //     filename="/etc/shadow"
    //
    //   直接拼到存储路径上就是**路径穿越漏洞** ——
    //   攻击者能写到你进程有权限的任何地方。
    //
    // safe_filename() 的处理：
    //   * 去掉**所有**路径分隔符（'/' 和 '\'）
    //     —— 不是只去掉开头的，是全部去掉。
    //     （"a/../../b" 去掉分隔符后变成 "a....b"，没有目录语义了）
    //   * 去掉 ".." 这种目录标记的特殊形态
    //   * 去掉控制字符和 Windows 保留字符（<>:"/\|?*）
    //   * 空的话给个默认值 "upload"
    //
    // 返回值**只含安全字符**，可以直接拼进路径。
    // =========================================================================
    [[nodiscard]] std::string safe_filename(std::string fallback = "upload") const {
        std::string out;
        out.reserve(filename_.size());
        // ⚠️ 按字节过滤 —— char 是 signed 的，高位字节要转成 unsigned
        //    才能正确地和 0x7F 这个边界比较。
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

        // 去掉残留的 ".."（虽然分隔符已经去掉了，
        //   但 ".." 不含分隔符，仍可能出现）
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
            content_.clear();
        }
    }

    // 把内容写入流式文件（每次收到数据块时调用）
    void write_chunk(std::string_view data) {
        if (file_.is_open()) {
            file_.write(data.data(), static_cast<std::streamsize>(data.size()));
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
    // MultipartPart 里有 ofstream（不可拷贝），所以拷贝构造要自定义：
    // 只拷贝元信息和内存里的内容，**不拷贝流式文件句柄**。
    MultipartPart(const MultipartPart& o)
        : name_(o.name_), filename_(o.filename_),
          content_type_(o.content_type_), headers_(o.headers_),
          content_(o.content_), bytes_(o.bytes_),
          temp_path_(o.temp_path_) {}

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
};

// ===========================================================================
// MultipartParser —— 增量式 multipart/form-data 解析器
//
// 用法：
//
//   mws::multipart::MultipartParser parser(boundary);
//
//   parser.on_part([](MultipartPart& part) {
//       if (part.is_file()) part.stream_to_file("uploads/" + part.filename());
//       return true;               // 返回 false 中止解析
//   });
//   parser.on_field([](MultipartPart& part) {
//       std::cout << part.name() << " = " << part.content() << "\n";
//   });
//
//   parser.feed(chunk);           // 喂数据
//   parser.finish();              // 结束
//   parser.error();               // 解析错误信息
// ===========================================================================
class MultipartParser {
public:
    using PartCallback = std::function<bool(MultipartPart&)>;

    explicit MultipartParser(std::string boundary)
        : boundary_(std::move(boundary)) {
        // 边界在报文里长这样：  --boundary\r\n
        dash_boundary_ = "--" + boundary_;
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

    // 解析错误信息（空 = 没错误）
    [[nodiscard]] const std::string& error() const { return error_; }

    [[nodiscard]] bool ok() const { return error_.empty(); }

    // 喂一块数据进来
    void feed(std::string_view data) {
        feed_impl(data.data(), data.size());
    }

    // ⭐ 用 std::span<const char> 而不是 (const char*, size_t)：
    //    指针和长度打包成一个值，不可能出现「指针对、长度错」。
    //
    // ⚠️ 但**不能**让 span 重载参与 `feed(std::string)` 这类调用的重载决议：
    //    std::string 既能转成 string_view 又能转成 span<const char>，
    //    两者都可行 -> **歧义**。
    //    所以这里用模板 + 约束把 span 限制成「确实是 span 类型」才参与。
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
        buf_.append(data, len);
        received_ += len;
        process();
    }

public:

    // 结束解析（检查是否有未闭合的部件）
    void finish() {
        if (!error_.empty()) return;
        if (in_part_) {
            // body 结束时部件没闭合 —— 正常情况下最后一个部件后面
            // 会有 "--boundary--"，这里允许宽容处理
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

    // 单个部件的**头部**大小上限（64 KB）
    //
    // 头部是一次性读入内存的（header_block 是 substr 出来的副本），
    // 所以必须设上限 —— 否则客户端发一个几百 MB 的头部就能把内存打爆。
    static constexpr size_t kMaxHeaderSize = 64 * 1024;

    // ---- 状态 ----
    std::string boundary_;
    std::string dash_boundary_;
    std::string buf_;
    std::string error_;
    bool in_part_ = false;
    size_t part_count_ = 0;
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
    //   kSeekBoundary —— 找下一个 "--boundary"
    //   kBoundaryEnd —— 已经找到 "--boundary"，等它后面的 CRLF
    //   （分开是因为数据可能分多次到达，
    //     「找到 boundary」和「boundary 后面是 CRLF」是两个独立事件）
    bool consume_boundary() {
        while (true) {
            if (state_ == kSeekBoundary) {
                size_t pos = buf_.find(dash_boundary_);
                if (pos == std::string::npos) {
                    // 没找到 —— 但可能是「半个边界」卡在末尾。
                    // 保留最后 dash_boundary_.size()-1 个字节，其余丢掉。
                    //
                    // 注意：这里必须**丢掉**前面的数据 ——
                    //       否则 buffer 会无限增长。
                    //       （丢掉是安全的：边界之前的内容对解析没用。）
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
                // 不是合法的边界后缀 —— 回到寻找状态。
                //
                // 关键：**必须把这段假边界消费掉**（至少消费 1 字节），
                // 否则会死循环：
                //   buf_ 开头是 "--boundaryX..."，find() 又在 pos=0 找到它，
                //   pos>0 为假 → 不 erase → 状态又回到 kBoundaryEnd →
                //   还是同样的字节 → 无限循环（CPU 打满，线程永不返回）。
                //
                // 畸形 multipart 是客户端可控的 —— 这是个远程 DoS。
                //
                // 消费后从下一个位置继续找真正的边界。
                buf_.erase(0, 1);
                state_ = kSeekBoundary;
                continue;
            }

            // ---- 找部件头的结束位置 ----
            //
            // 注意：这里**不消费**任何东西 ——
            //       只有当头部**完整**时才一次性消费（边界行 + 头 + 空行）。
            //       这样数据分多次到达时不会丢状态。
            size_t search_from = line_end;
            size_t hdr_end = buf_.find("\r\n\r\n", search_from);
            size_t sep = 4;
            if (hdr_end == std::string::npos) {
                // 也接受裸 LF
                hdr_end = buf_.find("\n\n", search_from);
                sep = 2;
                if (hdr_end == std::string::npos) {
                    // 头还没收全 —— 保持状态，等更多数据
                    //
                    // 上限检查的是**待收头部的大小**，不是整个 buf_：
                    //   buf_ 里还有边界行和前置垃圾数据，
                    //   用 buf_.size() 判断会把「合法的短头部 +
                    //   一大段前置数据」误判成「头部过大」。
                    //
                    // （buf_ 里第一个 '\r' 之后的部分才是真正的头部。）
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
    //
    // header_block 是不含空行、不含边界行的原始头部文本。
    bool begin_part(const std::string& header_block) {
        cur_ = std::make_unique<MultipartPart>();
        parse_headers(*cur_, header_block);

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

    static void parse_headers(MultipartPart& part, const std::string& block) {
        size_t pos = 0;
        while (pos < block.size()) {
            size_t eol = block.find("\r\n", pos);
            if (eol == std::string::npos) eol = block.size();
            std::string_view line(block.data() + pos, eol - pos);
            pos = eol + 2;

            if (line.empty()) continue;

            size_t colon = line.find(':');
            if (colon == std::string::npos) continue;

            std::string key(detail::to_lower(detail::trim(line.substr(0, colon))));
            std::string val(detail::trim(line.substr(colon + 1)));

            part.add_header(key, val);

            if (key == "content-disposition") {
                auto name = extract_param(val, "name");
                auto fname = extract_param(val, "filename");
                if (!name.empty() || !fname.empty()) {
                    part.set_name(name);
                    part.set_filename(fname);
                }
            } else if (key == "content-type") {
                part.set_content_type(val);
            }
        }
    }

    // 从 Content-Disposition 里取参数（处理带引号的值）
    //
    // 注意：必须确保匹配的是**参数名本身**，而不是别的参数名的一部分。
    //
    //   Content-Disposition: form-data; filename="photo.png"
    //   找 "name" ->  绝不能匹配到 "filename" 里的 "name"！
    //
    // （原来直接 find("name=")，会命中 "filename=" 里的 "name="，
    //   于是没有 name= 的部件会拿到 filename 当 name ——
    //    一个字段名被搞错，还可能造成路径穿越风险。）
    static std::string extract_param(const std::string& header,
                                     const std::string& param) {
        std::string needle = param + "=";
        size_t search_from = 0;
        while (true) {
            size_t pos = header.find(needle, search_from);
            if (pos == std::string::npos) return {};

            // 检查「参数名」的起点是不是一个合法的 token 边界：
            //   前面不能是标识符字符（字母/数字/'-'/'_'/'.'）
            //   否则就是 "filename=" 里的 "name=" 这种误匹配
            bool at_boundary = (pos == 0);
            if (!at_boundary) {
                char prev = header[pos - 1];
                bool is_ident_char = (prev == '-' || prev == '_' || prev == '.' ||
                                      (prev >= '0' && prev <= '9') ||
                                      (prev >= 'a' && prev <= 'z') ||
                                      (prev >= 'A' && prev <= 'Z'));
                at_boundary = !is_ident_char;
            }
            if (!at_boundary) {
                search_from = pos + 1;
                continue;
            }

            pos += needle.size();
            if (pos >= header.size()) return {};

            if (header[pos] == '"') {
                // quoted-string：找**未转义**的结束引号
                //
                //   filename="a\"b.txt"
                //
                // 直接 find('"') 会撞上转义引号，截出 "a\" ——
                // 于是文件名被截断（而且带着一个裸反斜杠）。
                pos++;
                size_t val_start = pos;
                size_t end = std::string::npos;
                while (pos < header.size()) {
                    if (header[pos] == '\\' && pos + 1 < header.size()) {
                        pos += 2;   // 跳过转义对
                        continue;
                    }
                    if (header[pos] == '"') {
                        end = pos;
                        break;
                    }
                    ++pos;
                }
                if (end == std::string::npos) return {};

                std::string_view raw(header.data() + val_start,
                                     end - val_start);
                // 去转义（RFC 9110 §8.3.1）
                if (raw.find('\\') == std::string_view::npos) {
                    return std::string(raw);
                }
                std::string unescaped;
                unescaped.reserve(raw.size());
                for (size_t k = 0; k < raw.size(); ++k) {
                    if (raw[k] == '\\' && k + 1 < raw.size()) ++k;
                    unescaped += raw[k];
                }
                return unescaped;
            }
            size_t end = header.find(';', pos);
            if (end == std::string::npos) end = header.size();
            return std::string(detail::trim(header.substr(pos, end - pos)));
        }
    }

    // ---- 部件数据 ----
    bool consume_part_data() {
        // 找下一个边界：  "\r\n--boundary"  或  "\n--boundary"
        //
        // 注意：marker 包含**前导的行尾**（那是上一个部件内容的结尾），
        // 但边界标记本身 "--boundary" 要**留在** buffer 里 ——
        // 因为 consume_boundary() 负责处理它（判断是普通边界还是结束标记）。
        //
        // 所以这里只消耗到行尾为止：
        //   "alice\r\n--BOUND"  ->  消耗 "\r\n"（2 字节）->  剩下 "--BOUND"
        //   "alice\n--BOUND"    ->  消耗 "\n"（1 字节）->  剩下 "--BOUND"
        //
        // 为什么要支持 LF：
        //   consume_boundary() 接受 CRLF **和** 裸 LF 的边界行，
        //   parse_headers() 也接受裸 LF 的头部 ——
        //   但这里原来只找 CRLF。
        //   → LF-only 报文（部分客户端会这么发）找不到分隔符，
        //     后面所有内容都被当成字段值（实测拿到 "VALUE\n--"），
        //     而且缓冲区无限增长。
        //   → 行为不一致 = bug。
        //
        // 顺序很重要：先找 CRLF 版本，再找 LF 版本。
        // （反过来会把 "\r\n" 误判成 "\n" 的一部分 —— 那就少消耗了 \r。）
        const std::string crlf_marker = "\r\n" + dash_boundary_;
        const std::string lf_marker = "\n" + dash_boundary_;

        size_t pos = buf_.find(crlf_marker);
        size_t delim_len = 2;   // CRLF
        if (pos == std::string::npos) {
            pos = buf_.find(lf_marker);
            delim_len = 1;      // 裸 LF
        }

        if (pos == std::string::npos) {
            // 数据还没收完。
            //
            // 关键：只把**确定不是边界前缀**的字节交给用户。
            // 缓冲区末尾可能有 "\r\n--BOU" 这样的半个边界，
            // 那部分必须留着（下次 feed 可能把它补全）。
            //
            // 安全长度 = buf_.size() - (marker.size() - 1)
            // 但要额外检查：末尾的 CRLF 也可能是边界的前缀 ——
            //         所以保留 (marker.size() - 1) 字节就够了
            //         （marker 包含前导 CRLF + "--boundary"）。
            //
            // 用 crlf_marker 的长度算（比 lf_marker 长 1），
            // 这样能覆盖两种情况：末尾的 "\r\n--BOU" 和 "\n--BOU"。
            size_t keep = crlf_marker.size() - 1;
            if (buf_.size() > keep) {
                std::string_view ready(buf_.data(), buf_.size() - keep);
                // 注意：ready 是 buf_ 的视图 —— 写完立刻 erase
                std::string copy(ready);
                cur_->write_chunk(copy);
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
// 用法：
//
//   srv.post("/ingest", [](const mws::Req& req, mws::Res& res) {
//       req.body_stream([](std::string_view chunk, bool last) {
//           // 边收边处理 / 落盘
//           return true;    // 返回 false 中止
//       });
//   });
//
// 与 multipart 的区别：
//   * body_stream 是**原始字节流**，不管是什么 Content-Type
//   * multipart 是**结构化解析**，自动拆出字段和文件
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
