// ===========================================================================
// 锁序探针 —— 带 RAII 的锁包装
//
// 关键设计
// --------
// 插桩把：
//     std::lock_guard<std::mutex> lk(mtx);
// 换成：
//     mws_probe::Guard<std::mutex> lk(mtx);
//
// `Guard` 内部持有**真的 std::mutex 引用**，
// 所以：
//   * 锁的类型没变（对 std::condition_variable 等等照样能用）
//   * 加锁/解锁的时机完全正确
//   * 锁顺序记录在「真的拿到锁之后」做 —— 不会和业务锁形成环
//
// ⚠️ 但是 unique_lock<Guard> 不能直接喂给 std::condition_variable::wait
//    （那个接口要求 unique_lock<std::mutex>）。
//    所以对 unique_lock 的插桩采用「保持原类型 + 前后插桩语句」的方式。
// ===========================================================================
#ifndef MWS_LOCK_PROBE_HPP
#define MWS_LOCK_PROBE_HPP

#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace mws_probe {

// ---- 锁的身份 ----
struct LockId {
    const void* addr;
    std::string name;

    bool operator<(const LockId& o) const {
        if (addr != o.addr) return addr < o.addr;
        return name < o.name;
    }
};

// ---- 检查器 ----
class Probe {
public:
    static Probe& instance() {
        // ⚠️ 故意泄漏 —— 避免退出时的静态销毁顺序问题
        //    （thread_local / 全局 mutex 的析构顺序不确定，
        //      崩在退出阶段比泄漏几百字节糟糕得多）。
        static Probe* p = new Probe();
        return *p;
    }

    struct ThreadState {
        std::vector<std::pair<const void*, int>> held;
    };

    static ThreadState& tls() {
        static thread_local ThreadState* s = new ThreadState();
        return *s;
    }

    // ---- 记录一次加锁（调用方**已经**拿到了业务锁）----
    void note_locked(const void* addr) {
        auto& tls = Probe::tls();

        for (auto& h : tls.held) {
            if (h.first == addr) {
                ++h.second;
                return;  // 递归获取，不产生新的顺序边
            }
        }

        const void* last = nullptr;
        for (auto it = tls.held.rbegin(); it != tls.held.rend(); ++it) {
            if (it->first != addr) {
                last = it->first;
                break;
            }
        }

        tls.held.push_back({addr, 1});

        if (!last) return;  // 只持有一把锁 -> 没有「顺序」可言

        {
            // ⚠️ 探针自己的锁是**叶子锁** ——
            //    业务代码永远不会持有它，所以不会成环。
            std::lock_guard<std::mutex> lk(mtx_);
            LockId a{last, name_of_locked(last)};
            LockId b{addr, name_of_locked(addr)};
            if (edges_.insert({a, b}).second) {
                if (edges_.count({b, a})) {
                    ++inversions_;
                    std::fprintf(stderr,
                                 "\n=====================================================\n"
                                 " [MWS] 锁顺序倒置（AB-BA 死锁风险）!\n"
                                 "   顺序 1: %s -> %s\n"
                                 "   顺序 2: %s -> %s\n"
                                 "=====================================================\n",
                                 a.name.c_str(), b.name.c_str(),
                                 b.name.c_str(), a.name.c_str());
                    std::fflush(stderr);
                }
            }
        }
    }

    // ---- 记录一次解锁（调用方**即将**释放业务锁）----
    void note_unlocked(const void* addr) {
        auto& tls = Probe::tls();
        for (auto it = tls.held.rbegin(); it != tls.held.rend(); ++it) {
            if (it->first == addr) {
                if (--it->second <= 0) {
                    tls.held.erase(std::next(it).base());
                }
                break;
            }
        }
    }

    size_t edge_count() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return edges_.size();
    }

    // 列出所有已知的锁顺序边（诊断用）
    std::vector<std::pair<std::string, std::string>> edges() const {
        std::lock_guard<std::mutex> lk(mtx_);
        std::vector<std::pair<std::string, std::string>> out;
        out.reserve(edges_.size());
        for (const auto& e : edges_) {
            out.emplace_back(e.first.name, e.second.name);
        }
        return out;
    }

    size_t inversion_count() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return inversions_;
    }

    void reset() {
        std::lock_guard<std::mutex> lk(mtx_);
        edges_.clear();
        inversions_ = 0;
    }

    void set_name(const void* addr, const std::string& n) {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = names_.find(addr);
        if (it == names_.end()) {
            names_[addr] = n;
        } else if (it->second == "mutex@?" && !n.empty()) {
            it->second = n;
        }
    }

    std::string name_of_locked(const void* addr) const {
        auto it = names_.find(addr);
        std::string base = (it == names_.end()) ? "mutex@?" : it->second;
        // ⚠️ 名字可能重名 ——
        //    比如不同对象的成员都叫 `mtx_`。
        //    报告里加上地址后缀，避免「看名字以为是同一把锁」的误解。
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%p", addr);
        return base + "@" + buf;
    }

private:
    mutable std::mutex mtx_;
    std::set<std::pair<LockId, LockId>> edges_;
    std::map<const void*, std::string> names_;
    size_t inversions_ = 0;
};

// ---- RAII 锁包装 ----
//
// 用于替换 std::lock_guard<std::mutex>。
// 内部持有**真的 mutex 引用** —— 所以被保护的数据访问完全不变。
template <typename Mutex>
class Guard {
public:
    explicit Guard(Mutex& m) : m_(m) {
        m_.lock();
        Probe::instance().note_locked(&m_);
    }
    ~Guard() {
        Probe::instance().note_unlocked(&m_);
        m_.unlock();
    }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;

private:
    Mutex& m_;
};

// ---- 辅助函数 ----

// 给锁起个名字（便于报告里看懂是哪把锁）
inline void name_lock(const void* addr, const char* name) {
    Probe::instance().set_name(addr, name ? name : "mutex@?");
}

// 记录「刚刚拿到锁 addr」
inline void note_lock(const void* addr) {
    Probe::instance().note_locked(addr);
}

// 记录「即将释放锁 addr」
inline void note_unlock(const void* addr) {
    Probe::instance().note_unlocked(addr);
}

// ---- unique_lock 的追踪器 ----
//
// unique_lock 的生命周期不总是「构造 -> 析构」：
//   * 可能 lock() / unlock() 多次（手动控制）
//   * 可能 move
// 所以这里**不**在构造/析构时记录，
// 而是提供一个「和 unique_lock 配对使用」的轻量包装。
//
// 实际做法：unique_lock 保持原类型（std::unique_lock<std::mutex>），
// 插桩成：
//     std::unique_lock<std::mutex> lk(m);
//     ::mws_probe::UniqueTracker lk_tracker(&m);
// 构造时记录「已持有」，析构时记录「即将释放」。
//
// ⚠️ 局限：如果代码手动 lk.unlock() / lk.lock()，
//    追踪器的计数会失配（比实际多持有一层）。
//    这会让报告出现**假倒置**。
//    库里的 unique_lock 用法都是「一次性持有到作用域结束」，
//    所以实际不会触发这个局限。
class UniqueTracker {
public:
    explicit UniqueTracker(const std::mutex* m) : m_(m) {
        Probe::instance().note_locked(m_);
    }
    ~UniqueTracker() {
        Probe::instance().note_unlocked(m_);
    }
    UniqueTracker(const UniqueTracker&) = delete;
    UniqueTracker& operator=(const UniqueTracker&) = delete;

private:
    const std::mutex* m_;
};

}  // namespace mws_probe

#endif  // MWS_LOCK_PROBE_HPP
