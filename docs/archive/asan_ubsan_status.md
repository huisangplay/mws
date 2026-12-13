# ===========================================================================
# docs/asan_ubsan_status.md —— ASan / UBSan 在本平台的可用性
#
# 结论（2026-12-07 实测）：
#
#   **Windows + 本项目的第三方预编译库（MinGW 构建）**
#   -> 只能跑「纯头文件部分」的 ASan/UBSan，
#      链接第三方静态库的那部分**跑不了**。
#
# ---------------------------------------------------------------------------
# 一、为什么编译器能力是互斥的
#
#   编译器          C++26 反射    ASan/UBSan 运行时
#   --------------  -----------  ------------------------------
#   GCC 16 MinGW    ✅ 有 (-freflection)  ❌ 无（缺 libasan / libubsan）
#   Clang 23 MSVC   ❌ 无             ✅ 有（clang_rt.asan_dynamic.dll）
#   Clang 23 MinGW  ❌ 无             ❌ 无（该 target 没提供运行时）
#
#   -> 要 ASan 必须 Clang+MSVC；要反射必须 GCC。两者不能兼得。
#
# ---------------------------------------------------------------------------
# 二、为什么 Clang+MSVC 也只能跑一部分
#
#   MSVC target 有两个额外障碍：
#
#   1. **第三方静态库是 MinGW 构建的**
#
#      vendor/lib/libuv.a、libuSockets.a、libzlibstatic.a、libbrotli*.a、
#      libzstd.a 全都是用 MinGW GCC 编译的，
#      里面引用的是 **MinGW CRT 的符号**（比如 `___chkstk_ms`、`_snwprintf`）。
#
#      MSVC CRT 里对应的是 `__chkstk`、`_snwprintf` —— 名字不一样。
#      于是链接时报：
#          lld-link: error: undefined symbol: ___chkstk_ms
#          lld-link: error: undefined symbol: __declspec(dllimport) _snwprintf
#
#      **两个 CRT 不兼容**，这不是加个 -L 就能解决的 ——
#      MinGW 编译的目标文件和 MSVC CRT 根本不能混链。
#
#      -> 凡是链接第三方静态库的测试，在 ASan 配置下都编不过。
#
#   2. **C++26 反射不可用**
#
#      Clang 23 不支持 `-freflection`，也不定义 `__cpp_impl_reflection`，
#      所以 `MWS_HAS_CPP26_REFLECTION = 0`。
#      聚合类型（没有 ADL 钩子的 struct）就完全没法序列化，
#      编译时报：
#          error: static assertion failed:
#              'mws: 该类型无法序列化为 JSON'
#
# ---------------------------------------------------------------------------
# 三、实际能跑什么
#
#   ASan/UBSan 配置（build/asan2）能跑的是：
#     * **纯头文件**的模块 —— JSON、Time、URL、Base64、Config、
#       Result/ApiError、路由、校验、Logger、SSE、限流 …
#     * 不链接第三方静态库的测试
#
#   跑不了的是：
#     * 依赖 C++26 反射的测试（aggregate 序列化）
#     * 链接第三方静态库的测试（HTTP/WS 端到端、SSE 网络路径）
#
# ---------------------------------------------------------------------------
# 四、怎么跑
#
#   # 构建 ASan 配置
#   powershell -ExecutionPolicy Bypass -File tools/build_asan.ps1
#
#   # 逐个构建 + 运行（编不出来的自动跳过）
#   powershell -ExecutionPolicy Bypass -File tools/run_asan.ps1
#
#   两个脚本都会打印「通过 / 失败 / 跳过(需反射)」的汇总。
#
# ---------------------------------------------------------------------------
# 五、那内存安全怎么保证？
#
#   ASan 覆盖不到的部分，用**另外三种手段**补：
#
#   1. **锁序检查器**（tools/mws_lock_probe.hpp + tests/lock_order_test.cpp）
#      —— 构建期插桩，检测 AB-BA 锁序倒置（死锁的根因）。
#      不依赖任何 sanitizer，跨平台可用。
#
#   2. **属性/模糊测试**（tests/property_fuzz_test.cpp）
#      —— 10 万+ 随机用例，验证 JSON / URL / 时间 / Base64 的不变量。
#
#   3. **高并发压力测试**（tests/concurrency_stress_test.cpp）
#      —— 多线程反复跑共享组件，抓数据竞争导致的不稳定行为。
#
#   加上 UBSan 能覆盖的那部分（纯头文件模块），
#   实际上**风险最高的路径**（锁序、JSON 解析、URL 编解码）都有独立验证。
#
# ---------------------------------------------------------------------------
# 六、如果将来要真正全覆盖
#
#   按代价从低到高：
#
#   1. **在 Linux CI 上跑 ASan**（最实际）
#      —— 用 GCC + libasan，同一份源码，第三方库用 Linux 版本重编。
#      这是最省事的路，不需要动 Windows 工具链。
#
#   2. **用 MSVC 重新编译第三方库**
#      —— 需要 libuv / uSockets / zlib / brotli / zstd 的 MSVC 版本。
#      uSockets 和 uWebSockets 支持 MSVC，但 zlib/brotli/zstd 要自己编，
#      而且 C++26 反射仍然缺失（Clang 不支持，MSVC 2022 也不支持）。
#
#   3. **等 Clang 支持 C++26 反射**
#      —— Clang 的 `-fexperimental-...` 还在推进中，
#      有了之后 Clang+MSVC 就能同时有反射和 ASan，
#      再配合「第三方库也用 clang+MSVC 编译」就能全覆盖。
# ===========================================================================
