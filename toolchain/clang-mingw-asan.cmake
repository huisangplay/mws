# ===========================================================================
# toolchain/clang-mingw-asan.cmake —— Clang + MinGW + ASan/UBSan
#
# 用途：在 Windows 上跑 ASan / UBSan。
#
# 为什么不用 GCC？
#   这个 MinGW GCC 16.2.0 **没有** libasan / libubsan
#   （实测链接时报 "cannot find -lasan"）。
#
# 为什么不用 Clang 默认的 MSVC 目标？
#   Clang 23 在 x86_64-pc-windows-msvc 下能跑 ASan（运行时是
#   clang_rt.asan_dynamic-x86_64.dll），但 zlib 的 zconf.h 要
#   <unistd.h> —— 那是 POSIX 头，MSVC 目标下没有。
#
# 所以这里用「Clang + MinGW 目标 + 显式库路径」。
#
# 用法：
#   cmake -S . -B build/asan2 \
#     -DCMAKE_TOOLCHAIN_FILE=toolchain/clang-mingw-asan.cmake \
#     -DCMAKE_BUILD_TYPE=RelWithDebInfo
# ===========================================================================

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

set(MWS_MINGW_ROOT "C:/Tool/CPP/mingw64" CACHE PATH "MinGW 根目录")

set(CMAKE_C_COMPILER   "C:/Users/Administrator/AppData/Local/Programs/LLVM/LLVM/bin/clang.exe")
set(CMAKE_CXX_COMPILER "C:/Users/Administrator/AppData/Local/Programs/LLVM/LLVM/bin/clang++.exe")

# ⚠️ 工具链文件会在 CMake 初始化时**清空** CMAKE_MAKE_PROGRAM，
#    导致「找不到 Ninja」。这里显式指回 MinGW 自带的 ninja。
set(CMAKE_MAKE_PROGRAM "C:/Tool/CPP/mingw64/bin/ninja.exe" CACHE FILEPATH "" FORCE)

set(MWS_MINGW_TARGET "x86_64-w64-windows-gnu")

# ---- 编译选项 ----
set(CMAKE_C_FLAGS_INIT   "--target=${MWS_MINGW_TARGET} --sysroot=${MWS_MINGW_ROOT}")
set(CMAKE_CXX_FLAGS_INIT "--target=${MWS_MINGW_TARGET} --sysroot=${MWS_MINGW_ROOT}")

# ---- 链接选项 ----
#
# lld 需要显式告诉它 MinGW 的库在哪 ——
# 否则报 "unable to find library -loldnames"。
#
# 这几个目录来自 `g++ -print-search-dirs` 的 libraries 段。
set(MWS_MINGW_LIBDIRS
    "${MWS_MINGW_ROOT}/lib/gcc/x86_64-w64-mingw32/16.2.0"
    "${MWS_MINGW_ROOT}/x86_64-w64-mingw32/lib"
    "${MWS_MINGW_ROOT}/lib"
)

set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld")
foreach(_d ${MWS_MINGW_LIBDIRS})
    string(APPEND CMAKE_EXE_LINKER_FLAGS_INIT " -L${_d}")
endforeach()

# ---- 头文件搜索路径 ----
#
# 关键：让 clang 用 MinGW 的系统头，而不是 MSVC 的。
# 这是 zlib 能找到 <unistd.h> 的原因。
set(CMAKE_C_FLAGS_INIT   "${CMAKE_C_FLAGS_INIT} -isystem ${MWS_MINGW_ROOT}/x86_64-w64-mingw32/include -isystem ${MWS_MINGW_ROOT}/include")
set(CMAKE_CXX_FLAGS_INIT "${CMAKE_CXX_FLAGS_INIT} -isystem ${MWS_MINGW_ROOT}/x86_64-w64-mingw32/include -isystem ${MWS_MINGW_ROOT}/include")

# ---- Sanitizer ----
#
# ASan 用**动态**运行时（clang_rt.asan_dynamic-x86_64.dll）——
# MinGW 目标下静态 ASan 运行时没有提供。
set(CMAKE_C_FLAGS_INIT   "${CMAKE_C_FLAGS_INIT} -fsanitize=address,undefined -fno-omit-frame-pointer")
set(CMAKE_CXX_FLAGS_INIT "${CMAKE_CXX_FLAGS_INIT} -fsanitize=address,undefined -fno-omit-frame-pointer")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${CMAKE_EXE_LINKER_FLAGS_INIT} -fsanitize=address,undefined")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${CMAKE_SHARED_LINKER_FLAGS_INIT} -fsanitize=address,undefined")
