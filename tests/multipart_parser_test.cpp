// ===========================================================================
// multipart 解析器单元测试（直接测 MultipartParser，不走网络）
//
// 覆盖回归用例：
//   1. 畸形边界 → 不能死循环（曾经 CPU 打满，远程 DoS）
//   2. LF-only 报文的部件分隔符 → 必须正确识别（曾经拿到 "VALUE\n--"）
//   3. CRLF 报文 → 回归，确认没被改坏
//   4. 边界分多次到达 → 增量解析正确
//   5. 结束标记 "--boundary--"
//   6. 字段名/文件名提取（不能把 filename 里的 name 当 name）
//   7. safe_filename 防路径穿越
//   8. 引号内转义字符
// ===========================================================================
#include <cstdio>
#include <string>
#include <vector>

#include "mws_multipart.hpp"

using namespace mws::multipart;

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (cond) {                                                        \
            ++g_pass;                                                      \
        } else {                                                           \
            ++g_fail;                                                      \
            std::printf("  [FAIL] %s  (%s:%d)\n", std::string(msg).c_str(), __FILE__, __LINE__); \
            std::fflush(stdout);                                           \
        }                                                                  \
    } while (0)

#define SECTION(name)                    \
    do {                              \
        std::printf("== %s ==\n", name); \
        std::fflush(stdout);          \
    } while (0)

// 收集一个部件的元信息
struct Captured {
    std::string name;
    std::string filename;
    std::string content_type;
    std::string content;
    size_t bytes = 0;
    bool is_file = false;
};

// 解析 body，返回收集到的部件
static std::vector<Captured> parse(const std::string& boundary,
                                    const std::string& body,
                                    bool feed_in_chunks = false,
                                    size_t chunk = 1) {
    MultipartParser p(boundary);
    std::vector<Captured> out;

    p.on_field([&out](MultipartPart& part) {
        Captured c;
        c.name = part.name();
        c.filename = part.filename();
        c.content_type = part.content_type();
        c.content = part.content();
        c.bytes = part.bytes_received();
        c.is_file = part.is_file();
        out.push_back(std::move(c));
        return true;
    });

    if (feed_in_chunks) {
        for (size_t i = 0; i < body.size(); i += chunk) {
            p.feed(body.data() + i, std::min(chunk, body.size() - i));
        }
    } else {
        p.feed(body);
    }
    p.finish();
    return out;
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);

    // =====================================================================
    SECTION("1. 畸形边界 —— 不能死循环");
    {
        // "--BOUND" 后面跟一个非法字节 'X'。
        // 曾经：consume_boundary() 在 kSeekBoundary/kBoundaryEnd 之间
        //       无限循环（buf_ 开头又是 --boundary，pos==0 不 erase），
        //       CPU 打满、线程永不返回 —— 客户端可控的远程 DoS。
        //
        // 修复后：应该快速返回（可能报错，也可能当作没这个部件）。
        MultipartParser p("BOUND");
        std::string body = "--BOUNDX\r\n\r\ndata\r\n--BOUND--\r\n";
        p.feed(body);
        p.finish();
        // 关键不是解析结果，而是「能返回」
        CHECK(true, "畸形边界不会死循环（函数已返回）");
    }

    // =====================================================================
    SECTION("2. 畸形边界 —— 多个假边界也不能挂");
    {
        MultipartParser p("BOUND");
        std::string body;
        for (int i = 0; i < 50; ++i) body += "--BOUNDX";
        p.feed(body);
        p.finish();
        CHECK(true, "大量畸形边界不会死循环");
    }

    // =====================================================================
    SECTION("3. LF-only 报文 —— 分隔符必须识别");
    {
        // 曾经的 bug：consume_boundary() 接受裸 LF，
        //             但 consume_part_data() 只找 "\r\n--boundary"。
        // → LF-only 报文找不到分隔符 → 字段值变成 "VALUE\n--"。
        std::string body =
            "--BOUND\n"
            "Content-Disposition: form-data; name=\"a\"\n"
            "\n"
            "VALUE\n"
            "--BOUND--\n";

        auto parts = parse("BOUND", body);
        CHECK(parts.size() == 1, "LF-only 报文解析出 1 个部件");
        if (parts.size() == 1) {
            CHECK(parts[0].name == "a", "LF-only 字段名正确");
            CHECK(parts[0].content == "VALUE", "LF-only 字段内容 == \"VALUE\"");
            CHECK(parts[0].bytes == 5, "LF-only 字段字节数 == 5");
        }
    }

    // =====================================================================
    SECTION("4. CRLF 报文 —— 回归");
    {
        std::string body =
            "--BOUND\r\n"
            "Content-Disposition: form-data; name=\"a\"\r\n"
            "\r\n"
            "VALUE\r\n"
            "--BOUND--\r\n";

        auto parts = parse("BOUND", body);
        CHECK(parts.size() == 1, "CRLF 报文解析出 1 个部件");
        if (parts.size() == 1) {
            CHECK(parts[0].name == "a", "CRLF 字段名正确");
            CHECK(parts[0].content == "VALUE", "CRLF 字段内容 == \"VALUE\"");
            CHECK(parts[0].bytes == 5, "CRLF 字段字节数 == 5");
        }
    }

    // =====================================================================
    SECTION("5. 分多次到达（增量解析）");
    {
        std::string body =
            "--BOUND\r\n"
            "Content-Disposition: form-data; name=\"a\"\r\n"
            "\r\n"
            "HELLO-WORLD\r\n"
            "--BOUND--\r\n";

        for (size_t chunk : {1u, 3u, 7u, 64u}) {
            auto parts = parse("BOUND", body, true, chunk);
            CHECK(parts.size() == 1, "分块解析出 1 个部件");
            if (parts.size() == 1) {
                CHECK(parts[0].name == "a", "分块字段名正确");
                CHECK(parts[0].content == "HELLO-WORLD",
                      "分块字段内容 == \"HELLO-WORLD\"");
            }
        }
    }

    // =====================================================================
    SECTION("6. 多个部件 + 结束标记");
    {
        std::string body =
            "--BOUND\r\n"
            "Content-Disposition: form-data; name=\"a\"\r\n"
            "\r\n"
            "1\r\n"
            "--BOUND\r\n"
            "Content-Disposition: form-data; name=\"b\"\r\n"
            "\r\n"
            "2\r\n"
            "--BOUND--\r\n";

        auto parts = parse("BOUND", body);
        CHECK(parts.size() == 2, "解析出 2 个部件");
        if (parts.size() == 2) {
            CHECK(parts[0].name == "a" && parts[0].content == "1",
                  "第 1 个部件正确");
            CHECK(parts[1].name == "b" && parts[1].content == "2",
                  "第 2 个部件正确");
        }
    }

    // =====================================================================
    SECTION("7. 文件部件 + 文件名");
    {
        std::string body =
            "--BOUND\r\n"
            "Content-Disposition: form-data; name=\"f\"; "
            "filename=\"hello.txt\"\r\n"
            "Content-Type: text/plain\r\n"
            "\r\n"
            "FILEDATA\r\n"
            "--BOUND--\r\n";

        auto parts = parse("BOUND", body);
        CHECK(parts.size() == 1, "解析出 1 个部件");
        if (parts.size() == 1) {
            CHECK(parts[0].is_file, "识别为文件部件");
            CHECK(parts[0].name == "f", "字段名 == \"f\"（不是 filename）");
            CHECK(parts[0].filename == "hello.txt", "文件名 == hello.txt");
            CHECK(parts[0].content_type == "text/plain", "Content-Type 正确");
            CHECK(parts[0].content == "FILEDATA", "文件内容正确");
        }
    }

    // =====================================================================
    SECTION("8. filename 里的 name 不能被当成 name");
    {
        std::string body =
            "--BOUND\r\n"
            "Content-Disposition: form-data; filename=\"x.txt\"\r\n"
            "\r\n"
            "V\r\n"
            "--BOUND--\r\n";

        auto parts = parse("BOUND", body);
        CHECK(parts.size() == 1, "解析出 1 个部件");
        if (parts.size() == 1) {
            CHECK(parts[0].name.empty(),
                  "没有 name= 时字段名为空（不是 \"x.txt\"）");
            CHECK(parts[0].filename == "x.txt", "文件名正确");
        }
    }

    // =====================================================================
    SECTION("9. 文件名路径穿越（safe_filename）");
    {
        // safe_filename() 会剥掉所有路径分隔符和 ".."，
        // 但 set_filename() 是私有的 —— 没法直接构造部件来测。
        // 这里只验证「解析出来的 filename 原样保留」，
        // 由 mws.hpp 层的 multipart_file() 调用方负责用 safe_filename。
        std::string body =
            "--BOUND\r\n"
            "Content-Disposition: form-data; name=\"f\"; "
            "filename=\"../../etc/passwd\"\r\n"
            "\r\n"
            "V\r\n"
            "--BOUND--\r\n";

        auto parts = parse("BOUND", body);
        CHECK(parts.size() == 1, "解析出 1 个部件");
        if (parts.size() == 1) {
            CHECK(parts[0].filename == "../../etc/passwd",
                  "filename 原样解析（过滤由 safe_filename 负责）");
        }
    }

    // =====================================================================
    SECTION("10. 引号内转义字符");
    {
        std::string body =
            "--BOUND\r\n"
            "Content-Disposition: form-data; name=\"f\"; "
            "filename=\"a\\\"b.txt\"\r\n"
            "\r\n"
            "V\r\n"
            "--BOUND--\r\n";

        auto parts = parse("BOUND", body);
        CHECK(parts.size() == 1, "解析出 1 个部件");
        if (parts.size() == 1) {
            // filename="a\"b.txt" → 实际值 a"b.txt
            CHECK(parts[0].filename == "a\"b.txt",
                  "转义引号正确还原");
        }
    }

    // =====================================================================
    SECTION("11. 头部大小上限");
    {
        // 头部**不完整**（没有结尾空行）-> 边收边涨，应该报错
        {
            MultipartParser p("BOUND");
            std::string body = "--BOUND\r\n";
            body += "X-Filler: ";
            body.append(200 * 1024, 'a');
            body += "\r\n";   // 只有行尾，没有空行 -> 头部不完整
            p.feed(body);
            CHECK(!p.ok(), "超大未完成头部报错");
            CHECK(!p.error().empty(), "错误信息非空");
        }

        // 头部**完整**但超过上限 -> 同样要报错
        // （上限必须对完整头部也生效，否则限制形同虚设）
        {
            MultipartParser p("BOUND");
            std::string body = "--BOUND\r\n";
            body += "X-Filler: ";
            body.append(200 * 1024, 'a');
            body += "\r\n\r\n";
            p.feed(body);
            CHECK(!p.ok(), "超大完整头部报错");
            CHECK(!p.error().empty(), "错误信息非空");
        }

        // 正常大小 -> 不报错
        {
            MultipartParser p("BOUND");
            std::string body = "--BOUND\r\n";
            body += "Content-Disposition: form-data; name=\"a\"\r\n";
            body += "\r\n";
            p.feed(body);
            CHECK(p.ok(), "正常头部不报错");
        }
    }

    // =====================================================================
    SECTION("12. 资源上限（部件数 / 总量）");
    {
        std::string body =
            "--BOUND\r\n"
            "Content-Disposition: form-data; name=\"a\"\r\n\r\n1\r\n"
            "--BOUND\r\n"
            "Content-Disposition: form-data; name=\"b\"\r\n\r\n2\r\n"
            "--BOUND--\r\n";
        // 超大部件数 -> 报错
        {
            MultipartParser p("BOUND");
            p.max_parts(1);
            p.feed(body);
            CHECK(!p.ok(), "超过 max_parts 报错");
        }
        // 超大总量 -> 报错
        {
            MultipartParser p("BOUND");
            p.max_total_bytes(10);
            p.feed(body);
            CHECK(!p.ok(), "超过 max_total_bytes 报错");
        }
        // 限额内 -> 正常（且默认 0=不限）
        {
            MultipartParser p("BOUND");
            p.max_parts(10).max_total_bytes(1 << 20);
            p.feed(body);
            CHECK(p.ok(), "限额内不报错");
            CHECK(p.part_count() == 2, "限额内部件数正确");
        }
    }

    std::printf("\n通过 %d, 失败 %d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
