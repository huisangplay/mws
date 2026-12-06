#!/usr/bin/env python3
# ===========================================================================
# 构建时插桩：把库里的 std::lock_guard<std::mutex> / std::unique_lock<std::mutex>
#              换成「可被锁序检查器追踪」的形式。
#
# 为什么用「构建时副本」而不是直接改库源码
# ----------------------------------------
# 插桩是**测试专用**的，不应该污染发布出去的库。
# 这个脚本在 build/ 下生成一份带插桩的副本，
# 编译测试时用 -I 指向它，库本身保持干净。
#
# 用法
# ----
#   python tools/instrument_locks.py
#   # 生成 build/instrumented/include/mws/*.hpp
# ===========================================================================
import os
import re
import sys
import shutil

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "include")
DST = os.path.join(ROOT, "build", "instrumented", "include")

# ---- 插桩替换规则 ----
#
# std::lock_guard<std::mutex> lk(m);           ->  mws_ilock(mws_tracked_mutex(m), "file:line")
# std::unique_lock<std::mutex> lk(m);           ->  mws_iunique(mws_tracked_mutex(m), "file:line")
#
# 用「函数」而不是「类型」来包装，源码改动最小。
RULES = [
    (
        re.compile(r"std::lock_guard<std::mutex>\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(\s*([^;]+?)\s*\)\s*;"),
        r"mws_ilock(\2, __FILE__ ":" r'__LINE__' r");",
    ),
    (
        re.compile(r"std::unique_lock<std::mutex>\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(\s*([^;]+?)\s*\)\s*;"),
        r"mws_iunique(\2, __FILE__ ":" r'__LINE__' r");",
    ),
]

# 头文件里要插入的插桩支持代码
PROLOGUE = r"""
// ===========================================================================
// [构建时插桩] 锁序检查支持 —— 由 tools/instrument_locks.py 自动生成
// ===========================================================================
#ifndef MWS_INSTRUMENT_LOCKS_HPP
#define MWS_INSTRUMENT_LOCKS_HPP
#include <mutex>
#include <string>
#include "mws_lock_probe.hpp"

namespace mws_instr {
// 把一把 std::mutex 包装成「可追踪」的锁。
//
// ⚠️ 不能直接改原对象的类型（std::mutex& 是到处传递的），
//    所以用一个「按地址登记」的全局表：
//    同一个 std::mutex 地址 -> 同一个 TrackedMutex。
inline mws_probe::TrackedLock& tracked(std::mutex& m) {
    return mws_probe::tracked_for(m);
}
}  // namespace mws_instr

#define mws_tracked_mutex(m) (mws_instr::tracked(m))
#define mws_ilock(m, loc) \
    std::lock_guard<mws_probe::TrackedLock> mws_ilock_##__LINE__(m)
#define mws_iunique(m, loc) \
    std::unique_lock<mws_probe::TrackedLock> mws_iunique_##__LINE__(m)
#endif  // MWS_INSTRUMENT_LOCKS_HPP
"""


def main():
    if os.path.isdir(DST):
        shutil.rmtree(DST)
    os.makedirs(DST, exist_ok=True)

    total = 0
    files = 0
    for dirpath, _dirnames, filenames in os.walk(SRC):
        for fn in filenames:
            if not fn.endswith((".hpp", ".h")):
                continue
            src_path = os.path.join(dirpath, fn)
            rel = os.path.relpath(src_path, SRC)
            dst_path = os.path.join(DST, rel)
            os.makedirs(os.path.dirname(dst_path), exist_ok=True)

            with open(src_path, "r", encoding="utf-8") as f:
                text = f.read()

            # 在第一个 #include 之前插入插桩头
            inc_pos = text.find("#include")
            if inc_pos == -1:
                out = text
            else:
                out = text[:inc_pos] + PROLOGUE + "\n" + text[inc_pos:]

            n = 0
            for pat, repl in RULES:
                out, cnt = pat.subn(repl, out)
                n += cnt

            with open(dst_path, "w", encoding="utf-8") as f:
                f.write(out)

            if n:
                files += 1
                total += n
                print(f"  {rel}: {n} 处")

    print(f"\n插桩完成：{files} 个文件，共 {total} 处")
    print(f"输出目录：{DST}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
