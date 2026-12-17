#pragma once

#ifndef MWS_MOD_STATIC_BRIDGE
#define MWS_MOD_STATIC_BRIDGE

// ===========================================================================
// mws_static_bridge.hpp -- 隐藏后端 C ABI
//
// libcurl / toml++ 的实现全部留在 libmws.a；公开头文件只暴露这些 C 函数，
// 不引入第三方头文件，避免发布版单头文件膨胀。
// ===========================================================================

#include <cstddef>
#include <cstdint>

extern "C" {

// ---- HTTP（libcurl 后端）----

typedef int (*mws_http_header_cb)(void* userdata, const char* data, size_t len);
typedef size_t (*mws_http_write_cb)(void* userdata, const char* data, size_t len);
typedef void (*mws_http_socket_cb)(void* userdata, uintptr_t fd);

struct mws_http_header {
    const char* name;
    const char* value;
};

struct mws_http_request {
    const char* method;
    const char* url;
    const char* body;
    size_t body_len;
    const struct mws_http_header* headers;
    size_t header_count;
    long timeout_ms;
    long connect_timeout_ms;
    // 读空闲超时（毫秒，0=禁用）。流式请求用它替代总超时。
    // 注意：不能放在 timeout_ms 后面带默认初始化器 —— C ABI 布局必须稳定。
    long idle_timeout_ms;
    const char* proxy;
    const char* unix_socket;
    // 非空时交给 libcurl 自动协商并解码（gzip / br / zstd 等）。
    // 空值时 accept-encoding 头按普通请求头原样发送，不做自动解码。
    const char* accept_encoding;
    int keep_alive;
    void* userdata;
    mutable int server_closed;
    mws_http_header_cb on_header;
    mws_http_write_cb on_write;
    mws_http_socket_cb on_socket;
};

struct mws_http_result {
    long status;
    int ok;
    char error[256];
};

struct mws_http_session;

struct mws_http_session* mws_http_session_create(void);
void mws_http_session_destroy(struct mws_http_session* session);

int mws_http_perform(struct mws_http_session* session,
                     const struct mws_http_request* request,
                     struct mws_http_result* result);

void mws_http_stats(const struct mws_http_session* session,
                    int* idle, int* created, int* reused, int* closed);

// ---- TOML（toml++ 后端）----

struct mws_toml_pair {
    const char* key;
    const char* value;
};

// 成功返回 1，失败返回 0；失败时 *error 需要调用 mws_toml_error_free 释放。
int mws_toml_flatten(const char* data, size_t len,
                     struct mws_toml_pair** pairs, int* count,
                     char** error);

void mws_toml_pairs_free(struct mws_toml_pair* pairs, int count);
void mws_toml_error_free(char* error);

}  // extern "C"

#endif  // MWS_MOD_STATIC_BRIDGE
