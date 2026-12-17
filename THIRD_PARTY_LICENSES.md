# 第三方组件与许可证

本项目（`mws`）自身采用 **MIT** 许可证，见 [`LICENSE`](LICENSE)。

但仓库里的 `vendor/` 目录包含**预编译的第三方静态库**，
再分发这些二进制文件时，必须同时满足下面各组件的许可证要求。

---

## vendor/ 目录包含的第三方组件

| 组件 | 用途 | 许可证 | 官方仓库 |
|---|---|---|---|
| **uWebSockets** | 事件驱动 HTTP/WS 服务器内核 | **Apache-2.0** | https://github.com/uNetworking/uWebSockets |
| **uSockets** | 底层 socket 库（uWS 依赖） | **Apache-2.0** | https://github.com/uNetworking/uSockets |
| **libuv** | 跨平台事件循环 | MIT | https://github.com/libuv/libuv |
| **zlib** | gzip/deflate 压缩 | zlib License | https://github.com/madler/zlib |
| **Brotli** | br 压缩 | MIT | https://github.com/google/brotli |
| **Zstandard** | zstd 压缩 | BSD-3-Clause | https://github.com/facebook/zstd |
| **zlib-ng** | zlib-ng 压缩 | zlib License | https://github.com/zlib-ng/zlib-ng |
| **libcurl** | HTTP 客户端 | curl License (MIT-like) | https://github.com/curl/curl |
| **toml++** | TOML 配置解析 | MIT | https://github.com/marzer/tomlplusplus |

### 版本（以 `vendor/include/` 里的头文件为准）

| 组件 | 版本 | 依据 |
|---|---|---|
| uWebSockets | v20.81.0 | `tools/build_vendor.ps1` |
| uSockets | v0.8.8 | `tools/build_vendor.ps1` |
| libuv | **1.51.0** | `UV_VERSION_MAJOR/MINOR/PATCH` |
| zlib | **1.3.1** | `ZLIB_VERSION` |
| Brotli | 1.1.0 | `tools/build_vendor.ps1` |
| Zstandard | **1.5.7** | `ZSTD_VERSION_MAJOR/MINOR/RELEASE` |
| zlib-ng | **2.3.3** | `tools/build_vendor.ps1` |
| libcurl | **8.24.0** | `tools/build_vendor.ps1` |
| toml++ | **3.5.1** | `tools/build_vendor.ps1` |

> 完整的头文件在 `vendor/include/`，预编译静态库在 `vendor/lib/`。

---

## 各组件许可证要求

### Apache-2.0（uWebSockets / uSockets）

⚠️ **这是本项目再分发时最需要注意的一条。**

Apache-2.0 要求：

1. 保留版权声明和许可声明全文
2. 标注**哪些部分做了修改**（如果有）
3. 保留 `NOTICE` 文件（如果上游提供了）
4. **专利授权条款** —— Apache-2.0 明确包含专利授权，
   这是它与 MIT/BSD 最大的区别

> 注意：uWebSockets 的头文件里确实写着 "Licensed under the Apache License, Version 2.0"。

### MIT（libuv / Brotli）

MIT 许可证要求：分发时**必须**包含版权声明和许可声明全文。

各组件的版权声明原文位于其官方仓库根目录的 `LICENSE` 文件中。

### zlib License

zlib 许可证允许自由使用、分发和修改，
**要求**：修改过的版本不能声称是 zlib 原版；
分发时不得移除版权声明。

### BSD-3-Clause（Zstandard）

BSD-3-Clause 要求分发时保留版权声明、许可声明和免责声明，
且不得使用原作者或贡献者的名义为产品背书。

---

## 遵守方式

在分发本项目（包括以二进制形式分发 `libmws.a`）时：

1. **保留本文件**（`THIRD_PARTY_LICENSES.md`）
2. **保留 `LICENSE`**（本项目自身的 MIT 许可）
3. 保留各第三方组件的版权声明 —— 建议从其官方仓库获取对应版本的
   `LICENSE` / `NOTICE` 文件，与 `vendor/lib/` 中的二进制放在同一分发包中
4. **如果修改过 uWebSockets / uSockets 的源码**，
   按 Apache-2.0 第 4(b) 条标注修改内容

---

## 关于 `vendor/` 为什么直接提交二进制

`vendor/` 里的 `.a` 文件是**用 MinGW GCC 16 在 Windows 上预编译**的
（脚本见 `tools/build_vendor.ps1`）。

这样做是为了**离线构建** —— 克隆仓库后不需要联网、不需要重新编译
第三方库，就能直接 `cmake -B build && cmake --build build`。

代价是：

- 这些二进制**只在 x86_64 Windows（MinGW）下可用**
- 其他平台需要自行用 `tools/build_vendor.ps1` 重新构建

如果你只需要源码、想在 Linux/macOS 上构建，
可以删除 `vendor/lib/` 下的 `.a` 文件后按脚本重建。
