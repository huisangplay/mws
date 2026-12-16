// ===========================================================================
// mws_decompress.hpp —— 内容解码（Content-Encoding 解压）
//
// 用途：HTTP 客户端自动解压压缩响应，或任何按 Content-Encoding 解压字节流的地方。
//
// 支持：gzip / x-gzip、deflate（zlib 或裸流）、br（MWS_WITH_BROTLI）、
//       zstd（MWS_WITH_ZSTD）、identity（不处理）。
//
// 入口：
//   decode_body()  —— 一次性解压完整 body
//   Decoder        —— 流式增量解码器（chunked / SSE 场景）
//
// 单独成文件：zlib / brotli / zstd 的调用样板很长，且服务端和客户端都要用，
// 放在独立头里两边都能 include，不额外增加客户端头文件的编译开销。
// ===========================================================================
#pragma once

#ifndef MWS_MOD_DECOMPRESS
#define MWS_MOD_DECOMPRESS

#include "mws_http.hpp"
#include "mws_str.hpp"
// TLS 安全封装（MinGW 上 thread_local + 非平凡析构会崩，见 mws_tls.hpp）
#include "mws_tls.hpp"

#include <zlib.h>

#ifdef MWS_WITH_BROTLI
#include <brotli/decode.h>
#endif
#ifdef MWS_WITH_ZSTD
#include <zstd.h>
#endif

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mws {
namespace detail {

// ---------------------------------------------------------------------------
// 单编码解码
//
// 返回 false 表示这个编码不认识，或者数据解不开。
// ---------------------------------------------------------------------------
namespace codec {

// ---------------------------------------------------------------------------
// zlib 的 const 边界
//
// z_stream.next_in 是 Bytef*（非 const），但 inflate() 从不修改输入缓冲区。
// 这里把 const 丢弃封装成一个具名函数：转换只发生在一处，并说明为什么安全。
// 用 const_cast 而不是 reinterpret_cast，语义更准确（表达「确信不会写」）。
// ---------------------------------------------------------------------------
[[nodiscard]] inline Bytef* zlib_in(const char* data) noexcept {
    // zlib 只读输入缓冲区，丢 const 只是为了满足它历史遗留的签名。
    return const_cast<Bytef*>(reinterpret_cast<const Bytef*>(data));
}

// zlib 通用 inflate 循环。
//
// window_bits（zlib 文档）：
//   MAX_WBITS      -> 只接受 zlib 包装（RFC 1950）
//   16 + MAX_WBITS -> 只接受 gzip 包装（RFC 1952）
//   32 + MAX_WBITS -> 自动识别 gzip / zlib
// 没有「自动识别 zlib 和裸 deflate」的档位，裸 deflate（RFC 1951）要用 -MAX_WBITS。
[[nodiscard]] inline bool inflate_all(const char* data, size_t size, int window_bits,
                         std::string& out, size_t max_output = 0) {
    z_stream zs{};
    if (inflateInit2(&zs, window_bits) != Z_OK) return false;

    // avail_in 是 32 位的 uInt：直接 (uInt)size 在 > 4GB 时静默截断，
    // 只解出低 32 位却可能返回 Z_STREAM_END。所以分块喂，每块最多 1GB。
    constexpr size_t kChunk = size_t(1) << 30;

    zs.next_in = zlib_in(data);

    out.clear();
    // 容量估算不能溢出：size * 2 在 size > SIZE_MAX/2 时会绕回一个更小的值。
    out.reserve(size > (SIZE_MAX / 2) ? size : size * 2);

    char buf[16384];
    int ret = Z_OK;
    size_t fed = 0;
    do {
        zs.avail_in = static_cast<uInt>(
            (size - fed) < kChunk ? (size - fed) : kChunk);
        zs.next_in = zlib_in(data + fed);
        fed += zs.avail_in;

        do {
            zs.next_out = reinterpret_cast<Bytef*>(buf);
            zs.avail_out = sizeof(buf);
            ret = inflate(&zs, Z_NO_FLUSH);
            if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
                inflateEnd(&zs);
                return false;
            }
            out.append(buf, sizeof(buf) - zs.avail_out);
            // 解压炸弹防护：gzip 压缩比可达 1000:1，超过上限就停。
            if (max_output > 0 && out.size() > max_output) {
                inflateEnd(&zs);
                return false;
            }
            // Z_BUF_ERROR 且没有进展 -> 不会再有输出，退出。
            // 不检查的话，数据损坏时 inflate 返回错误而 avail_in 不变，会死循环。
        } while (ret != Z_STREAM_END && zs.avail_in > 0 && ret != Z_BUF_ERROR);

        // 本块喂完了但流还没结束 -> 继续喂下一块
        if (ret != Z_STREAM_END && fed < size) continue;
        break;
    } while (ret != Z_STREAM_END && ret != Z_BUF_ERROR);

    inflateEnd(&zs);
    // 只有 Z_STREAM_END 才是完整解压；中途断了说明数据被截断。
    return ret == Z_STREAM_END;
}

#ifdef MWS_WITH_BROTLI
[[nodiscard]] inline bool brotli_all(const char* data, size_t size, std::string& out,
                       size_t max_output = 0) {
    BrotliDecoderState* dec =
        BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
    if (!dec) return false;

    const uint8_t* next_in = reinterpret_cast<const uint8_t*>(data);
    size_t avail_in = size;
    out.clear();

    char buf[16384];
    while (true) {
        uint8_t* next_out = reinterpret_cast<uint8_t*>(buf);
        size_t avail_out = sizeof(buf);
        BrotliDecoderResult r = BrotliDecoderDecompressStream(
            dec, &avail_in, &next_in, &avail_out, &next_out, nullptr);
        out.append(buf, sizeof(buf) - avail_out);
        if (r == BROTLI_DECODER_RESULT_SUCCESS) break;
        if (r == BROTLI_DECODER_RESULT_ERROR) {
            BrotliDecoderDestroyInstance(dec);
            return false;
        }
        if (r == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) {
            // 解压炸弹防护：brotli 压缩比可达 1000:1。
            if (max_output > 0 && out.size() > max_output) {
                BrotliDecoderDestroyInstance(dec);
                return false;
            }
            continue;
        }
        // NEEDS_MORE_INPUT：输入用完了但流没结束 -> 数据被截断
        BrotliDecoderDestroyInstance(dec);
        return false;
    }
    BrotliDecoderDestroyInstance(dec);
    return true;
}
#endif

#ifdef MWS_WITH_ZSTD

namespace zstd_detail {

// 每线程的 ZSTD 解压上下文持有者。
// 存在的唯一理由：在线程退出时释放 ZSTD_DCtx（几 MB 工作区），
// 否则短命线程会一直漏内存。
struct ZstdDCtxHolder {
    ZSTD_DCtx* ctx = nullptr;

    ~ZstdDCtxHolder() {
        if (ctx) {
            ZSTD_freeDCtx(ctx);
            ctx = nullptr;
        }
    }

    ZstdDCtxHolder() = default;
    ZstdDCtxHolder(const ZstdDCtxHolder&) = delete;
    ZstdDCtxHolder& operator=(const ZstdDCtxHolder&) = delete;
};

}  // namespace zstd_detail

[[nodiscard]] inline bool zstd_all(const char* data, size_t size, std::string& out,
                     size_t max_output = 0) {
    // 复用线程本地的 ZSTD 解压上下文：ZSTD_createDStream() 每次都会新建
    // 一个几 MB 的上下文。用 mws::tls::ctx 而不是 thread_local 裸指针，
    // 保证线程退出时自动 ZSTD_freeDCtx。
    auto& ds = mws::tls::ctx<zstd_detail::ZstdDCtxHolder>();
    if (!ds.ctx) {
        ds.ctx = ZSTD_createDCtx();
        if (!ds.ctx) return false;
    }
    // reset_session_only：只重置会话状态，保留已分配的内存。
    if (ZSTD_isError(ZSTD_DCtx_reset(ds.ctx, ZSTD_reset_session_only))) {
        return false;
    }
    if (ZSTD_isError(ZSTD_initDStream(ds.ctx))) {
        return false;
    }

    const uint8_t* next_in = reinterpret_cast<const uint8_t*>(data);
    size_t avail_in = size;
    out.clear();

    char buf[16384];
    size_t last_ret = 1;
    while (avail_in > 0) {
        ZSTD_inBuffer in{next_in, avail_in, 0};
        ZSTD_outBuffer ob{buf, sizeof(buf), 0};
        size_t ret = ZSTD_decompressStream(ds.ctx, &ob, &in);
        if (ZSTD_isError(ret)) {
            // 不释放 ds：它是 thread_local 复用的上下文
            return false;
        }
        last_ret = ret;
        out.append(buf, ob.pos);
        next_in += in.pos;
        avail_in -= in.pos;
        // 解压炸弹防护：超过上限就停。
        if (max_output > 0 && out.size() > max_output) {
            return false;
        }
        // ret == 0 表示当前帧完整结束（多帧时还有 avail_in 会继续下一轮）
        if (ret == 0 && avail_in == 0) break;
        if (in.pos == 0 && ob.pos < sizeof(buf)) break;   // 没进展了
    }
    // 帧未结束（输入被截断）不能当成功 —— 否则半截 body 会被当作完整响应。
    return last_ret == 0;
}
#endif

// 按单个编码解码（不认识返回 false）。
[[nodiscard]] inline bool decode_one(std::string_view encoding, const char* data,
                       size_t size, std::string& out, size_t max_output = 0) {
    if (iequals(encoding, "gzip") || iequals(encoding, "x-gzip")) {
        // gzip 包装（RFC 1952）
        return inflate_all(data, size, 16 + MAX_WBITS, out, max_output);
    }
    if (iequals(encoding, "deflate")) {
        // deflate 有两种包装（RFC 9110 §8.4.1）：zlib（RFC 1950，主流）
        // 和裸 deflate（RFC 1951，老服务器）。先试 zlib，失败再试裸的。
        // window_bits 不同：zlib -> MAX_WBITS，裸 -> -MAX_WBITS。
        if (inflate_all(data, size, MAX_WBITS, out, max_output)) return true;
        return inflate_all(data, size, -MAX_WBITS, out, max_output);
    }
#ifdef MWS_WITH_BROTLI
    if (iequals(encoding, "br")) {
        return brotli_all(data, size, out, max_output);
    }
#endif
#ifdef MWS_WITH_ZSTD
    if (iequals(encoding, "zstd")) {
        return zstd_all(data, size, out, max_output);
    }
#endif
    return false;
}

}  // namespace codec

// ---------------------------------------------------------------------------
// decode_body —— 一次性解压整个 body
//
// encoding 是 Content-Encoding 头的内容，可以是列表（如 "gzip, br"）。
// 按 RFC 9110 §8.4 逆序解压（先解最内层）。
// 成功返回 true；失败返回 false（out 可能是半成品，调用方要丢弃）。
// max_output 是解压后的大小上限（0 = 不限），用于防解压炸弹。
// ---------------------------------------------------------------------------
[[nodiscard]] inline bool decode_body(const char* data, size_t size,
                        std::string_view encoding, std::string& out,
                        size_t max_output = 0) {
    ContentEncodings enc = parse_content_encoding(encoding);
    if (enc.is_identity()) {
        out.assign(data, size);
        return true;
    }
    if (enc.empty()) {
        out.assign(data, size);
        return true;
    }

    // 从内到外解：gzip, br  ->  先 br 再 gzip
    std::vector<std::string_view> order = enc.decode_order();

    std::string cur(data, size);
    std::string next;
    for (std::string_view coding : order) {
        if (!codec::decode_one(coding, cur.data(), cur.size(), next, max_output)) {
            return false;
        }
        cur.swap(next);
    }
    out.swap(cur);
    return true;
}

// ---------------------------------------------------------------------------
// Decoder —— 流式增量解码器
//
// 用于 chunked 响应 / SSE：数据一块块来，每块都要能增量解码。
//
// 用法：
//   Decoder dec("gzip");
//   std::string out;
//   dec.feed(chunk, out);   // out 是这一块解出来的内容
//
// 限制：gzip / deflate / br / zstd 支持增量；多层编码（"gzip, br"）
// 在流式下不支持（内层没解完就没法喂外层），此时 feed() 返回 false。
// ---------------------------------------------------------------------------
class Decoder {
public:
    // ---- 输出上限（防止解压炸弹）----
    //
    // 压缩格式的解压比可达上千倍，恶意服务器可用一个响应撑爆内存
    // （"zip bomb"）。默认 64MB，超过就停止解压并返回 false。
    static constexpr size_t kDefaultMaxOutput = 64u * 1024 * 1024;

    explicit Decoder(std::string_view encoding,
                     size_t max_output = kDefaultMaxOutput)
        : max_output_(max_output) {
        ContentEncodings enc = parse_content_encoding(encoding);
        if (enc.is_identity() || enc.empty()) {
            mode_ = Mode::passthrough;
            return;
        }
        if (enc.codings.size() > 1) {
            // 多层：流式下做不了
            mode_ = Mode::unsupported;
            return;
        }
        std::string_view c = enc.codings[0];
        if (iequals(c, "gzip") || iequals(c, "x-gzip")) {
            mode_ = Mode::gzip;
        } else if (iequals(c, "deflate")) {
            mode_ = Mode::deflate;
#ifdef MWS_WITH_BROTLI
        } else if (iequals(c, "br")) {
            mode_ = Mode::brotli;
#endif
#ifdef MWS_WITH_ZSTD
        } else if (iequals(c, "zstd")) {
            mode_ = Mode::zstd;
#endif
        } else {
            mode_ = Mode::unsupported;
        }
    }

    // 这个解码器能不能用
    [[nodiscard]] bool supported() const {
        return mode_ != Mode::unsupported;
    }

    // 是否原样透传（identity / 无编码）
    bool passthrough() const { return mode_ == Mode::passthrough; }

    // 喂一块数据，把解出来的内容追加到 out。
    //
    // 返回 false 表示解码失败（数据损坏 / 编码不支持）。
    [[nodiscard]] bool feed(const char* data, size_t size, std::string& out) {
        // 输出上限检查（解压之前）：已经超了就失败。
        // 比的是解码器自己的累计输出量，不是 out.size()（out 由调用方持有，
        // 可能每块都是新的空串，用它会让上限形同虚设）。
        if (max_output_ > 0 && total_out_ >= max_output_) return false;

        size_t before = out.size();
        bool ok = feed_inner(data, size, out, before);
        if (ok) total_out_ += (out.size() - before);
        return ok;
    }

    [[nodiscard]] bool feed(std::string_view data, std::string& out) {
        return feed(data.data(), data.size(), out);
    }

private:
    bool feed_inner(const char* data, size_t size, std::string& out,
                    size_t out_base) {
        switch (mode_) {
            case Mode::passthrough:
                out.append(data, size);
                return true;
            case Mode::unsupported:
                return false;
            case Mode::gzip:
            case Mode::deflate:
                return feed_zlib(data, size, out, out_base);
#ifdef MWS_WITH_BROTLI
            case Mode::brotli:
                return feed_brotli(data, size, out, out_base);
#endif
#ifdef MWS_WITH_ZSTD
            case Mode::zstd:
                return feed_zstd(data, size, out, out_base);
#endif
        }
        return false;
    }

    enum class Mode {
        passthrough,
        unsupported,
        gzip,
        deflate,
#ifdef MWS_WITH_BROTLI
        brotli,
#endif
#ifdef MWS_WITH_ZSTD
        zstd,
#endif
    };

    // ---- zlib 增量 ----
    // inflate 状态（zs）必须跨块保留，每次只喂新数据，不能重新 init。
    // window_bits：gzip -> 16 + MAX_WBITS，deflate -> MAX_WBITS（zlib 包装）。
    // 流式下没法「先试 zlib 再试裸的」（开始后不能换 window_bits），
    // 所以 deflate 流式只支持 zlib 包装（绝大多数服务器都是这个）。
    bool feed_zlib(const char* data, size_t size, std::string& out,
                   size_t out_base) {
        if (!zs_ready_) {
            int wb = (mode_ == Mode::gzip) ? (16 + MAX_WBITS) : MAX_WBITS;
            if (inflateInit2(&zs_, wb) != Z_OK) return false;
            zs_ready_ = true;
        }

        zs_.next_in = codec::zlib_in(data);
        // avail_in 是 32 位的 uInt，超大块要分段喂（否则会截断）。
        size_t remaining = size;
        const char* p = data;

        char buf[16384];
        while (remaining > 0) {
            const uInt chunk = (remaining > 0xFFFFFFFFu)
                                    ? 0xFFFFFFFFu
                                    : static_cast<uInt>(remaining);
            zs_.next_in = codec::zlib_in(p);
            zs_.avail_in = chunk;

            int ret = Z_OK;
            do {
                zs_.next_out = reinterpret_cast<Bytef*>(buf);
                zs_.avail_out = sizeof(buf);
                ret = inflate(&zs_, Z_NO_FLUSH);
                if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
                    return false;
                }
                out.append(buf, sizeof(buf) - zs_.avail_out);
                // 解压炸弹防护：用解码器自己的累计输出量判断，不能用 out.size()。
                if (max_output_ > 0 &&
                    total_out_ + (out.size() - out_base) > max_output_) {
                    return false;
                }
                // Z_BUF_ERROR 表示暂时没有更多输出，正常情况（等下一块）就该停；
                // 不加这个判断的话，数据损坏时 inflate 返回错误而 avail_in 不变 -> 死循环。
            } while (ret != Z_STREAM_END && zs_.avail_in > 0 &&
                     ret != Z_BUF_ERROR);

            if (ret == Z_STREAM_END) return true;

            // 这一块喂完了，接着喂下一块
            size_t consumed = chunk - zs_.avail_in;
            p += consumed;
            remaining -= consumed;
            if (consumed == 0 && ret == Z_BUF_ERROR) break;   // 没进展
        }
        return true;
    }

#ifdef MWS_WITH_BROTLI
    bool feed_brotli(const char* data, size_t size, std::string& out,
                     size_t out_base) {
        if (!brotli_dec_) {
            brotli_dec_ =
                BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
            if (!brotli_dec_) return false;
        }
        const uint8_t* next_in = reinterpret_cast<const uint8_t*>(data);
        size_t avail_in = size;
        char buf[16384];
        while (true) {
            uint8_t* next_out = reinterpret_cast<uint8_t*>(buf);
            size_t avail_out = sizeof(buf);
            BrotliDecoderResult r = BrotliDecoderDecompressStream(
                brotli_dec_, &avail_in, &next_in, &avail_out, &next_out, nullptr);
            out.append(buf, sizeof(buf) - avail_out);
            // 解压炸弹防护
            if (max_output_ > 0 &&
                total_out_ + (out.size() - out_base) > max_output_) {
                return false;
            }
            if (r == BROTLI_DECODER_RESULT_SUCCESS) return true;
            if (r == BROTLI_DECODER_RESULT_ERROR) return false;
            if (r == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) continue;
            // NEEDS_MORE_INPUT：正常 —— 等下一块
            return true;
        }
    }
#endif

#ifdef MWS_WITH_ZSTD
    bool feed_zstd(const char* data, size_t size, std::string& out,
                   size_t out_base) {
        if (!zstd_ds_) {
            zstd_ds_ = ZSTD_createDStream();
            if (!zstd_ds_) return false;
            if (ZSTD_isError(ZSTD_initDStream(zstd_ds_))) return false;
        }
        const uint8_t* next_in = reinterpret_cast<const uint8_t*>(data);
        size_t avail_in = size;
        char buf[16384];
        while (avail_in > 0) {
            ZSTD_inBuffer in{next_in, avail_in, 0};
            ZSTD_outBuffer ob{buf, sizeof(buf), 0};
            size_t ret = ZSTD_decompressStream(zstd_ds_, &ob, &in);
            if (ZSTD_isError(ret)) return false;
            out.append(buf, ob.pos);
            // 解压炸弹防护
            if (max_output_ > 0 &&
                total_out_ + (out.size() - out_base) > max_output_) {
                return false;
            }
            next_in += in.pos;
            avail_in -= in.pos;
            if (in.pos == 0 && ob.pos < sizeof(buf)) break;
        }
        return true;
    }
#endif

    Mode mode_ = Mode::unsupported;
    z_stream zs_{};
    bool zs_ready_ = false;
    size_t max_output_ = kDefaultMaxOutput;
    // 解码器自己的累计输出量。
    // 不能用 out.size() 判断上限：out 是调用方缓冲区，可能每块都是新的空串，
    // 也可能混入别的内容，只有解码器自己知道一共吐了多少字节。
    size_t total_out_ = 0;
#ifdef MWS_WITH_BROTLI
    BrotliDecoderState* brotli_dec_ = nullptr;
#endif
#ifdef MWS_WITH_ZSTD
    ZSTD_DStream* zstd_ds_ = nullptr;
#endif

public:
    ~Decoder() {
#ifdef MWS_WITH_BROTLI
        if (brotli_dec_) BrotliDecoderDestroyInstance(brotli_dec_);
#endif
#ifdef MWS_WITH_ZSTD
        if (zstd_ds_) ZSTD_freeDStream(zstd_ds_);
#endif
        if (zs_ready_) inflateEnd(&zs_);
    }

    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;
};

}  // namespace detail
}  // namespace mws

#endif // MWS_MOD_DECOMPRESS
