# ===========================================================================
# toolchain/clang-msvc-asan.cmake —— Clang(MSVC target) + ASan/UBSan
#
# 用途：在 Windows 上跑 ASan / UBSan（内存安全检查）。
#
# ---------------------------------------------------------------------------
# 为什么需要这个文件？
#
# 平台上有两个互斥的限制：
#
#   编译器         C++26 反射   ASan/UBSan 运行时
#   -------------  -----------  -------------------
#   GCC 16 MinGW   ✅ 有        ❌ 没有（无 libasan/libubsan）
#   Clang 23 MSVC  ❌ 没有      ✅ 有（clang_rt.asan_dynamic.dll）
#   Clang 23 MinGW ❌ 没有      ❌ 没有
#
# 也就是说：
#   * 要跑 ASan  -> 必须用 Clang + MSVC target
#   * 要跑反射   -> 必须用 GCC
#   两者不能兼得。
#
# 所以 ASan 构建**只覆盖不依赖反射的代码**。
# 依赖反射的测试（json_dom / json_reflect / property_fuzz 等）
# 在这个配置下编不过 —— 这是平台限制，不是库的缺陷。
#
# ---------------------------------------------------------------------------
# 另一个坑：zlib 的 zconf.h
#
#   vendor 里的 zconf.h 原本无条件 #define Z_HAVE_UNISTD_H，
#   于是 MSVC target 下 zlib.h 会 #include <unistd.h>（POSIX 头）-> 编译失败。
#   现在 zconf.h 改成按平台条件判断，MSVC target 下不再定义它。
#
# ---------------------------------------------------------------------------
# 用法：
#   cmake -S . -B build/asan2 \
#     -DCMAKE_TOOLCHAIN_FILE=toolchain/clang-msvc-asan.cmake \
#     -DCMAKE_BUILD_TYPE=RelWithDebInfo
# ===========================================================================

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

# ---- 编译器 ----
set(CMAKE_C_COMPILER   "C:/Users/Administrator/AppData/Local/Programs/LLVM/LLVM/bin/clang.exe")
set(CMAKE_CXX_COMPILER "C:/Users/Administrator/AppData/Local/Programs/LLVM/LLVM/bin/clang++.exe")

# ⚠️ 工具链文件会在 CMake 初始化时清空 CMAKE_MAKE_PROGRAM，
#    导致「找不到 Ninja」。这里显式指回 MinGW 自带的 ninja。
set(CMAKE_MAKE_PROGRAM "C:/Tool/CPP/mingw64/bin/ninja.exe" CACHE FILEPATH "" FORCE)

# ---- MSVC 运行库路径 ----
#
# ASan 运行时虽然自带，但仍然要链接 CRT（msvcrt.lib / ucrt.lib 等），
# 否则链接器报：
#     undefined symbol: ___chkstk_ms
#     undefined symbol: __declspec(dllimport) _snwprintf
#
# 路径里有空格（"Program Files"），所以要用引号包起来。
set(MWS_MSVC_ROOT "C:/Program Files/Microsoft Visual Studio/18/Insiders/VC/Tools/MSVC/14.52.37025")
set(MWS_WINSDK_ROOT "C:/Program Files (x86)/Windows Kits/10/Lib/10.0.26100.0")

set(MWS_MSVC_LIBDIRS
    "${MWS_MSVC_ROOT}/lib/x64"
    "${MWS_WINSDK_ROOT}/um/x64"
    "${MWS_WINSDK_ROOT}/ucrt/x64"
)

# ---- 链接选项 ----
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fsanitize=address,undefined")
foreach(_d ${MWS_MSVC_LIBDIRS})
    # /link: 传参给 lld-link，比 -L 更可靠（路径有空格也不怕）
    string(APPEND CMAKE_EXE_LINKER_FLAGS_INIT " -L\"${_d}\"")
endforeach()
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${CMAKE_EXE_LINKER_FLAGS_INIT}")

# ---- Sanitizer ----
set(CMAKE_C_FLAGS_INIT   "-fsanitize=address,undefined -fno-omit-frame-pointer")
set(CMAKE_CXX_FLAGS_INIT "-fsanitize=address,undefined -fno-omit-frame-pointer")

# ---- 让 UBSan 遇到问题直接报错而不是继续跑 ----
# （默认 UBSan 只打印一行警告，测试会「通过」—— 那就等于没检查）
set(CMAKE_CXX_FLAGS_INIT   "${CMAKE_CXX_FLAGS_INIT} -fno-sanitize-recover=undefined")
set(CMAKE_C_FLAGS_INIT   "${CMAKE_C_FLAGS_INIT} -fno-sanitize-recover=undefined")
