// ===========================================================================
// M5 功能测试：URL 编解码 / 重定向 / 表单 / 压缩 / 限流 / 健康检查
// ===========================================================================
#include "mws.hpp"
#include "mws_compress.hpp"
#include "mws_middleware.hpp"

#include <cstdio>
#include <map>
#include <string>

int main() {
    mws::Server srv;

    // ---- 压缩中间件 ----
    // 只允许 gzip（保持和原测试语义一致）
    mws::compress::compress_all(srv, {.min_size = 100,
                                      .allowed = {mws::compress::Encoding::gzip},
                                      .level = 6});

    // ---- 限流：令牌桶 1000 个/秒，突发 1000（测试用宽松配置）----
    auto limiter = std::make_shared<mws::mw::ratelimit::TokenBucket>(1000, 1000);
    mws::mw::rate_limit_by_ip(srv, limiter);

    // ---- 健康检查 ----
    auto health = std::make_shared<mws::mw::HealthState>();
    mws::mw::health_check(srv, health);

    // ---- URL 编解码 ----
    srv.get("/url/encode", [](const mws::Req&, mws::Res& res) {
        res.text(mws::url::encode("hello world/中文?&="));
    });
    srv.get("/url/decode", [](const mws::Req&, mws::Res& res) {
        res.text(mws::url::decode("%E4%B8%AD%E6%96%87%20ok", false));
    });
    srv.get("/url/query", [](const mws::Req& req, mws::Res& res) {
        res.text(std::string("raw=") + std::string(req.query("name")) +
                 " all=" + std::to_string(req.query_params().size()));
    });
    srv.get("/url/path", [](const mws::Req& req, mws::Res& res) {
        res.text(std::string(req.path_decoded()));
    });

    // ---- 重定向 ----
    srv.get("/redirect", [](const mws::Req&, mws::Res& res) {
        res.redirect("/target");
    });
    srv.get("/redirect/301", [](const mws::Req&, mws::Res& res) {
        res.redirect("/target", 301);
    });
    srv.get("/target", [](const mws::Req&, mws::Res& res) {
        res.text("target reached");
    });

    // ---- 表单：urlencoded ----
    srv.post("/form/urlencoded", [](const mws::Req& req, mws::Res& res,
                                     std::string body) {
        auto fields = mws::mw::FormParser::parse_urlencoded(body);
        std::map<std::string, std::string> out(fields.begin(), fields.end());
        res.json(out);
    });

    // ---- 表单：multipart ----
    srv.post("/form/multipart", [](const mws::Req& req, mws::Res& res,
                                   std::string body) {
        std::string ct(req.content_type());
        auto parts = mws::mw::FormParser::parse_multipart(body, ct);

        std::map<std::string, std::string> out;
        out["__ct"] = ct;
        out["__body_len"] = std::to_string(body.size());
        for (auto& p : parts) {
            out[p.name] = p.is_file ? ("file:" + p.filename + " (" +
                                       std::to_string(p.value.size()) + "B)")
                                    : p.value;
        }
        res.json(out);
    });

    // ---- 压缩测试 ----
    srv.get("/big", [](const mws::Req&, mws::Res& res) {
        std::string big;
        for (int i = 0; i < 200; ++i) {
            big += "The quick brown fox jumps over the lazy dog. ";
        }
        res.json(std::map<std::string, std::string>{{"data", big}});
    });
    srv.get("/small", [](const mws::Req&, mws::Res& res) {
        res.text("tiny");
    });

    // ---- 限流测试 ----
    srv.get("/limited", [](const mws::Req&, mws::Res& res) {
        res.text("ok");
    });

    srv.run("127.0.0.1", 38089);
    return 0;
}
