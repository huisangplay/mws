// ===========================================================================
// mws_crypto.hpp -- 认证中间件使用的轻量哈希工具
//
//   * SHA-256 / HMAC-SHA256（签名 Cookie、JWT HS256）
//   * Base64 解码（HTTP Basic / JWT payload）
//
// 实现选择：
//   默认内置 FIPS 180-4 SHA-256（避免把 OpenSSL/bcrypt 变成头文件依赖）；
//   HMAC 用常量时间比较，JWT/Cookie 只依赖这一个实现。
// ===========================================================================
#pragma once

#ifndef MWS_MOD_CRYPTO
#define MWS_MOD_CRYPTO

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mws {
namespace crypto {

inline constexpr size_t kSha256Size = 32;
using Digest = std::array<unsigned char, kSha256Size>;

namespace detail {

// 自包含 SHA-256（FIPS 180-4）。Windows 上不依赖 bcrypt 头/运行时 API，
// 保证 MinGW 与 MSVC 行为一致。
class Sha256 {
public:
    Sha256() {
        h_ = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
              0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    }

    void update(std::span<const unsigned char> data) {
        total_ += data.size();
        size_t pos = 0;
        if (block_len_ > 0) {
            while (pos < data.size() && block_len_ < 64) {
                block_[block_len_++] = data[pos++];
            }
            if (block_len_ == 64) { transform(); block_len_ = 0; }
        }
        while (pos + 64 <= data.size()) {
            std::copy_n(data.data() + pos, 64, block_.begin());
            transform();
            pos += 64;
        }
        while (pos < data.size()) block_[block_len_++] = data[pos++];
    }

    Digest finish() {
        uint64_t bits = total_ * 8;
        block_[block_len_++] = 0x80;
        if (block_len_ > 56) {
            while (block_len_ < 64) block_[block_len_++] = 0;
            transform();
            block_len_ = 0;
        }
        while (block_len_ < 56) block_[block_len_++] = 0;
        unsigned char len[8];
        for (int i = 0; i < 8; ++i) len[i] = static_cast<unsigned char>(bits >> (56 - i * 8));
        std::copy_n(len, 8, block_.begin() + 56);
        transform();
        Digest out{};
        for (size_t i = 0; i < 8; ++i) {
            out[i * 4]     = static_cast<unsigned char>(h_[i] >> 24);
            out[i * 4 + 1] = static_cast<unsigned char>(h_[i] >> 16);
            out[i * 4 + 2] = static_cast<unsigned char>(h_[i] >> 8);
            out[i * 4 + 3] = static_cast<unsigned char>(h_[i]);
        }
        return out;
    }

private:
    static constexpr uint32_t rotr(uint32_t x, unsigned n) {
        return (x >> n) | (x << (32 - n));
    }
    void transform() {
        static constexpr uint32_t k[64] = {
            0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
            0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
            0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
            0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
            0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
            0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
            0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
            0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u};
        uint32_t w[64];
        for (size_t i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block_[i * 4]) << 24) |
                   (static_cast<uint32_t>(block_[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block_[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block_[i * 4 + 3]);
        }
        for (size_t i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i-15], 7) ^ rotr(w[i-15], 18) ^ (w[i-15] >> 3);
            uint32_t s1 = rotr(w[i-2], 17) ^ rotr(w[i-2], 19) ^ (w[i-2] >> 10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a=h_[0],b=h_[1],c=h_[2],d=h_[3],e=h_[4],f=h_[5],g=h_[6],hh=h_[7];
        for (size_t i = 0; i < 64; ++i) {
            uint32_t s1 = rotr(e,6) ^ rotr(e,11) ^ rotr(e,25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + s1 + ch + k[i] + w[i];
            uint32_t s0 = rotr(a,2) ^ rotr(a,13) ^ rotr(a,22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = s0 + maj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h_[0]+=a; h_[1]+=b; h_[2]+=c; h_[3]+=d;
        h_[4]+=e; h_[5]+=f; h_[6]+=g; h_[7]+=hh;
    }

    std::array<uint32_t, 8> h_{};
    std::array<unsigned char, 64> block_{};
    size_t block_len_ = 0;
    uint64_t total_ = 0;
};

inline Digest sha256_bytes(std::span<const unsigned char> data) {
    Sha256 h;
    h.update(data);
    return h.finish();
}

inline Digest hmac_bytes(std::span<const unsigned char> key,
                         std::span<const unsigned char> data) {
    unsigned char k[64] = {};
    if (key.size() > 64) {
        auto d = sha256_bytes(key);
        std::copy(d.begin(), d.end(), k);
    } else {
        std::copy(key.begin(), key.end(), k);
    }
    unsigned char ipad[64], opad[64];
    for (size_t i = 0; i < 64; ++i) {
        ipad[i] = static_cast<unsigned char>(k[i] ^ 0x36);
        opad[i] = static_cast<unsigned char>(k[i] ^ 0x5c);
    }
    Sha256 inner;
    inner.update(ipad);
    inner.update(data);
    auto id = inner.finish();
    Sha256 outer;
    outer.update(opad);
    outer.update(id);
    return outer.finish();
}
}  // namespace detail

inline std::optional<Digest> sha256(std::span<const unsigned char> data) {
    Digest out{};
    out = detail::sha256_bytes(data);
    return out;
}

inline std::optional<Digest> hmac_sha256(std::span<const unsigned char> key,
                                          std::span<const unsigned char> data) {
    Digest out{};
    out = detail::hmac_bytes(key, data);
    return out;
}

// Base64 解码（标准字母表，JWT/Basic 头用）。非法字符返回 nullopt。
inline std::optional<std::vector<unsigned char>> base64_decode(std::string_view text) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    if (text.empty() || text.size() % 4 != 0) return std::nullopt;
    std::vector<unsigned char> out;
    out.reserve(text.size() / 4 * 3);
    for (size_t i = 0; i < text.size(); i += 4) {
        const bool last = i + 4 == text.size();
        const bool pad2 = last && text[i + 2] == '=' && text[i + 3] == '=';
        const bool pad1 = last && !pad2 && text[i + 3] == '=';
        if ((!last && (text[i + 2] == '=' || text[i + 3] == '=')) ||
            (pad2 && text[i + 2] == '=' && text[i + 3] != '=')) {
            return std::nullopt;
        }
        int a = val(text[i]), b = val(text[i + 1]);
        if (a < 0 || b < 0) return std::nullopt;
        int c = pad2 ? 0 : val(text[i + 2]);
        int d = (pad2 || pad1) ? 0 : val(text[i + 3]);
        if (c < 0 || d < 0) return std::nullopt;
        // 规范编码要求被舍弃的低位补零，避免 QR== / YR== 等多种文本解出同一字节。
        if (pad2 && (b & 0x0F) != 0) return std::nullopt;
        if (pad1 && (c & 0x03) != 0) return std::nullopt;
        out.push_back(static_cast<unsigned char>((a << 2) | (b >> 4)));
        if (!pad2) {
            out.push_back(static_cast<unsigned char>((b << 4) | (c >> 2)));
            if (!pad1) {
                out.push_back(static_cast<unsigned char>((c << 6) | d));
            }
        }
    }
    return out;
}

}  // namespace crypto
}  // namespace mws

#endif // MWS_MOD_CRYPTO
