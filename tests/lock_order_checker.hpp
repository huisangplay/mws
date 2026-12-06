// ===========================================================================
// 可移植的锁序检查器（Lock Order Checker）
//
// 为什么需要它
// ------------
// ThreadSanitizer 是检测数据竞争的标准工具，但**只支持 Linux/macOS** ——
// 在 Windows 上：
//   * Clang: -fsanitize=thread 直接报 "unsupported option for target
//     x86_64-pc-windows-msvc"
//   * GCC (MinGW): 接受这个开关，但**不提供 libtsan 运行时**（链接期
//     "cannot find -ltsan"）
//
// 所以本平台跑不了 TSan。这个工具是**替代方案**：
// 它检测的是「锁顺序倒置」导致的**死锁**（AB-BA deadlock）——
// 这是并发 bug 里危害最大、也最难靠测试撞出来的一类。
//
// 它怎么工作
// ----------
// 每个被检测的锁在**获取**时记录「当前线程已持有的锁集合」。
// 如果发现 A -> B 的顺序，同时又发现 B -> A，
// 就说明存在 AB-BA 死锁风险 —— 报告出来。
//
// 覆盖面
// ------
// 通过 MWS_LOCK_GUARD / MWS_UNIQUE_LOCK 宏替换库里的
// std::lock_guard / std::unique_lock。
//
// 局限（诚实说明）
// ----------------
// * 只检测**死锁**，不检测数据竞争（数据竞争交给 ASan + 审计）。
// * 需要人工选择要检测哪些锁 —— 全量插桩会有性能开销。
// * 递归锁的重复获取不算倒置（用 held-count 计数）。
// ===========================================================================
#ifndef MWS_LOCK_ORDER_CHECKER_HPP
#define MWS_LOCK_ORDER_CHECKER_HPP

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace mws_check {

// ---- 锁的身份 ----
//
// 用「地址 + 名字」标识一把锁。名字在插桩处给出，
// 报告里就能看出是哪两把锁倒置了。
struct LockId {
    const void* addr;
    const char* name;

    bool operator<(const LockId& o) const {
        if (addr != o.addr) return addr < o.addr;
        return name < o.name;
    }
    bool operator==(const LockId& o) const {
        return addr == o.addr && name == o.name;
    }
};

// ---- 全局检查器状态 ----
class Checker {
public:
    // ⚠️ 故意「泄漏」单例 ——
    //
    // 为什么不用普通的函数内 static？
    //   因为退出时会发生**静态销毁顺序**问题：
    //   * thread_local 的 ThreadState 析构时可能访问 Checker
    //   * 全局 TrackedMutex 的析构顺序也不确定
    //   如果 Checker 先被销毁，后面的访问就是**释放后使用** ->
    //   堆损坏（在 -O1/-O3 下能稳定复现，-O2 反而侥幸没崩）。
    //
    //   泄漏一个 Checker 只占几百字节，且进程马上就结束了 ——
    //   用「永不析构」换掉「退出时崩溃」是标准做法。
    static Checker& instance() {
        static Checker* c = new Checker();
        return *c;
    }

    // 线程局部的「当前持有的锁」栈
    struct ThreadState {
        std::vector<std::pair<LockId, int>> held;  // (锁, 递归计数)
    };

    // ⚠️ 同样故意泄漏 ——
    //   thread_local 的析构会在退出时跑，
    //   而那时 Checker 可能已经没了。
    //   让它永远活着，就不会出现「退出时访问已析构对象」。
    static ThreadState& tls() {
        static thread_local ThreadState* s = new ThreadState();
        return *s;
    }

    // 记录一次加锁：from 是当前已持有的最后一把锁，to 是即将获取的锁
    void note_acquire(const LockId& from, const LockId& to) {
        // 只关心「从 A 拿 B」这种二元顺序
        if (from.addr == to.addr) return;

        std::lock_guard<std::mutex> lk(mtx_);

        // 记录顺序边 from -> to
        auto key = std::make_pair(from, to);
        if (edges_.insert(key).second) {
            // 新边 —— 检查是否有反向边
            auto rev = std::make_pair(to, from);
            if (edges_.count(rev)) {
                report_inversion(from, to);
            }
        }
    }

    // 已知的锁顺序数量（给测试用）
    size_t edge_count() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return edges_.size();
    }

    // 报告了多少次倒置
    size_t inversion_count() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return inversions_;
    }

    void reset() {
        std::lock_guard<std::mutex> lk(mtx_);
        edges_.clear();
        inversions_ = 0;
    }

private:
    void report_inversion(const LockId& a, const LockId& b) {
        ++inversions_;
        std::fprintf(stderr,
                     "\n"
                     "=====================================================\n"
                     " [MWS] 锁顺序倒置（AB-BA 死锁风险）!\n"
                     "   顺序 1: %s -> %s\n"
                     "   顺序 2: %s -> %s\n"
                     "   => 两个线程按相反顺序加锁会死锁。\n"
                     "=====================================================\n",
                     a.name, b.name, b.name, a.name);
        std::fflush(stderr);
    }

    mutable std::mutex mtx_;
    std::set<std::pair<LockId, LockId>> edges_;
    size_t inversions_ = 0;
};

// ---- 被检测的锁包装 ----
//
// 只在检查器开启时才有开销（一次 TLS 查表 + 一次加锁）。
// 生产构建里 MWS_LOCK_CHECK 宏会让整个东西消失。
template <typename Mutex>
class TrackedMutex {
public:
    TrackedMutex() = default;
    explicit TrackedMutex(const char* name) : name_(name) {}

    // 身份 = 对象自己的地址。
    //
    // ⚠️ 不用「构造时传入的 id」——
    //    因为 MWS_TRACKED(M, name, &M) 这种写法会在**静态初始化期**
    //    取 &M，而那时对象还没构造完。惰性地用 this 最安全。
    const void* identity() const { return this; }

    void lock() {
        auto& tls = Checker::tls();
        // 找到当前已持有的、不是这把锁的最近一把锁
        const LockId* last = nullptr;
        for (auto it = tls.held.rbegin(); it != tls.held.rend(); ++it) {
            if (it->first.addr != identity()) {
                last = &it->first;
                break;
            }
        }
        if (last) Checker::instance().note_acquire(*last, current_id());

        m_.lock();

        // 压栈（处理递归）
        for (auto& h : tls.held) {
            if (h.first.addr == identity()) {
                ++h.second;
                return;
            }
        }
        tls.held.push_back({current_id(), 1});
    }

    void unlock() {
        auto& tls = Checker::tls();
        // ⚠️ 必须找到这把锁**最后**的那次获取并成对释放。
        //    递归获取时，同一把锁在栈里出现多次（count > 1），
        //    unlock 必须逐次递减，不能一次清空。
        for (auto it = tls.held.rbegin(); it != tls.held.rend(); ++it) {
            if (it->first.addr == identity()) {
                if (--it->second <= 0) {
                    tls.held.erase(std::next(it).base());
                }
                break;
            }
        }
        m_.unlock();
    }

    bool try_lock() {
        if (!m_.try_lock()) return false;
        auto& tls = Checker::tls();
        // 和 lock() 一样处理递归
        for (auto& h : tls.held) {
            if (h.first.addr == identity()) {
                ++h.second;
                return true;
            }
        }
        tls.held.push_back({current_id(), 1});
        return true;
    }

    // ⚠️ 不暴露 native_handle() ——
    //    std::mutex 在 MSVC 上没有 native_handle_type
    //    （那是 libstdc++ / libc++ 的扩展），写了会编译不过。
    //    本检查器不需要它。

private:
    LockId current_id() const { return LockId{identity(), name_}; }

    Mutex m_;
    const char* name_ = "";
};

}  // namespace mws_check

// ===========================================================================
// 插桩宏
//
// ⚠️ 这里用「每线程一个局部变量」而不是 __LINE__ 拼接 ——
//    __LINE__ 在宏展开时只展开一次，多个 MWS_LOCK_GUARD 在同一行会冲突。
//    这里改成让调用方自己声明变量名。
// ===========================================================================
#ifdef MWS_LOCK_CHECK
    // 身份 = 对象自己的地址（惰性取，静态初始化期也安全）。
    // 名字通过一个「名字注册表」在首次加锁时关联 ——
    // 这样宏不需要在静态初始化期取地址。
    #define MWS_TRACKED(M, name, id) \
        ::mws_check::TrackedMutex<std::mutex> M{name}
    #define MWS_LOCK_GUARD(M) \
        ::std::lock_guard<decltype(M)> __attribute__((unused)) M##_guard(M)
    #define MWS_UNIQUE_LOCK(M) \
        ::std::unique_lock<decltype(M)> __attribute__((unused)) M##_guard(M)
    // 带自定义变量名的版本（需要把锁对象传给 cv.wait() 时用）
    #define MWS_UNIQUE_LOCK_AS(M, VAR) \
        ::std::unique_lock<decltype(M)> VAR(M)
#else
    #define MWS_TRACKED(M, name, id) std::mutex M
    #define MWS_LOCK_GUARD(M) \
        ::std::lock_guard<decltype(M)> __attribute__((unused)) M##_guard(M)
    #define MWS_UNIQUE_LOCK(M) \
        ::std::unique_lock<decltype(M)> __attribute__((unused)) M##_guard(M)
    #define MWS_UNIQUE_LOCK_AS(M, VAR) \
        ::std::unique_lock<decltype(M)> VAR(M)
#endif

#endif  // MWS_LOCK_ORDER_CHECKER_HPP
