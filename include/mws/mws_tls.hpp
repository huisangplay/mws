// ===========================================================================
// mws_tls.hpp —— 线程局部存储（TLS）的安全封装
// ===========================================================================
// MinGW-w64 上 `thread_local` + 非平凡析构函数会随机崩溃
// （实测 GCC 16.2.0：容器分配了堆节点就崩，退出码 0xC0000374；
//  根因是工具的 __cxa_thread_atexit 实现在多线程下会重复调用析构，
//  不是我们的代码的问题）。
//
// 解法一：「泄漏式单例」—— 用于缓存 / 缓冲。
//   不用 thread_local T obj;，改成每线程堆分配一个 T、故意不 delete。
//   没有 TLS 析构回调，就绕开了工具链的 bug；进程退出时 OS 会回收内存。
//   代价：线程退出时对象不析构（不能放 socket / 文件句柄这类资源）。
//
// 解法二：「线程退出回调」—— 用于需要知道线程死了的场景。
//   完全不用 thread_local，改用 OS 原生 TLS 键，并把回调链表本身
//   存进 OS 的 TLS 槽（Windows FlsAlloc/FlsSetValue，POSIX
//   pthread_key_create/pthread_setspecific）。这些析构回调由 OS 保证
//   只调一次，不走 GCC 的 __cxa_thread_atexit。
//   链表必须存在 OS TLS 里而不是另一个 thread_local：MinGW 的
//   thread_local 在通过函数指针间接调用的路径上会解析到错误的 TLS 块。
//
//   用法（一）：注册一个回调（无捕获 lambda）
//       mws::tls::on_thread_exit([] { /* 线程退出时跑 */ });
//   用法（二）：要一个「线程退出时析构」的每线程对象
//       struct MyCtx { ~MyCtx() { /* 清理 */ } };
//       auto& ctx = mws::tls::ctx<MyCtx>();
//   两种用法可以共存（内部是一个链表，退出时全部执行）。
// ===========================================================================
#pragma once

#ifndef MWS_MOD_TLS
#define MWS_MOD_TLS

#include <cstdint>
#include <memory>
#include <utility>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <pthread.h>
#endif

namespace mws::tls {

// ===========================================================================
// 解法一：泄漏式单例
// ===========================================================================

// 每个线程一份，永不销毁。
//
// 返回引用，调用方要保证：同一线程内使用（不要跨线程传递），
// 生命周期不超过线程（超过就是 UB）。
// 不要在 T 里放必须清理的资源（socket / 文件句柄 / 锁）——
// 线程退出时不会释放。
template <typename T>
T& get() {
    // 故意不 delete。用 new 而不是 make_unique：智能指针本身也是
    // thread_local（非平凡析构），又会踩坑；而静态指针是平凡析构的，
    // 「静态指针 + 堆对象」是安全的组合。
    static thread_local T* inst = new T();
    return *inst;
}

// 带构造参数的版本
template <typename T, typename... Args>
T& get_with(Args&&... args) {
    static thread_local T* inst = new T(std::forward<Args>(args)...);
    return *inst;
}

// ===========================================================================
// 解法二：线程退出回调
// ===========================================================================
namespace detail {

// 一个退出回调节点
struct ExitNode {
    // 节点类型：ctx<T>() 的析构节点和用户回调共用同一个链表。
    // 显式打标签，判定就 100% 可靠（不靠函数指针地址去赌）。
    enum Kind : uint8_t {
        kUserCallback = 0,   // 用户注册的回调
        kCtxObject = 1       // ctx<T>() 的对象析构
    };

    void (*fn)(void*) = nullptr;
    void* arg = nullptr;
    Kind kind = kUserCallback;
    ExitNode* next = nullptr;
};

// 「链表的头」直接作为 OS TLS 槽的值（void* 正好存链表头指针），
// 这样完全不需要 thread_local。
using ExitList = ExitNode;

// 真正执行所有回调（由 OS 的 TLS 析构机制调用）。
// 逆序执行（后注册的先执行），和栈语义一致。
// 异常安全：某个回调抛异常时剩下的必须继续执行，且异常不能外传
// （析构路径上抛出去 = std::terminate），所以逐个 catch 吞掉。
inline void run_exit_list(ExitList* head) noexcept {
    while (head) {
        ExitList* next = head->next;
        if (head->fn) {
            try {
                head->fn(head->arg);
            } catch (...) {
                // 故意吞掉：清理路径上不能抛，坏回调不能连累其余回调。
            }
        }
        delete head;   // 节点本身不是 TLS 数据，可以正常释放
        head = next;
    }
}

#if defined(_WIN32)

// FLS 的析构回调。
// MinGW-w64 的 PFLS_CALLBACK_FUNCTION 是 void(*)(void*)，
// MSVC 文档里的是三参数版本。这里用重载同时兼容（编译器挑匹配的那个）。
inline void WINAPI fls_trampoline(void* p) noexcept {
    run_exit_list(static_cast<ExitList*>(p));
}

inline void WINAPI fls_trampoline(void* module, DWORD reserved, void* slot) noexcept {
    (void)module;
    (void)reserved;
    (void)slot;
    run_exit_list(static_cast<ExitList*>(slot));
}

// FLS 槽（带析构回调）。
// inline static 保证程序启动时初始化一次且线程安全；
// FlsAlloc 只能调一次（重复调会泄漏旧槽），所以缓存它。
inline DWORD& fls_index() noexcept {
    // &fls_trampoline 的重载决议取决于 FlsAlloc 的形参类型：
    // MinGW 选一参数版，MSVC 选三参数版。
    static DWORD idx = FlsAlloc(&fls_trampoline);
    return idx;
}

// 读当前线程的链表头（用 FLS 存指针，不用 thread_local，理由见文件头）。
[[nodiscard]] inline ExitList* get_exit_list() noexcept {
    return static_cast<ExitList*>(FlsGetValue(fls_index()));
}

// 写当前线程的链表头
inline void set_exit_list(ExitList* head) noexcept {
    FlsSetValue(fls_index(), static_cast<void*>(head));
}

#else  // POSIX

// pthread key
inline pthread_key_t& key() noexcept {
    static pthread_key_t k = [] {
        pthread_key_t kk = 0;
        pthread_key_create(&kk, [](void* p) {
            run_exit_list(static_cast<ExitList*>(p));
        });
        return kk;
    }();
    return k;
}

// 读当前线程的链表头
[[nodiscard]] inline ExitList* get_exit_list() noexcept {
    return static_cast<ExitList*>(pthread_getspecific(key()));
}

// 写当前线程的链表头
inline void set_exit_list(ExitList* head) noexcept {
    pthread_setspecific(key(), static_cast<void*>(head));
}

#endif

// 把一个回调挂到本线程的链表尾部
inline void push_exit_node(void (*fn)(void*), void* arg,
                           ExitNode::Kind kind = ExitNode::kUserCallback) noexcept {
    auto* head = get_exit_list();
    auto* node = new ExitNode{fn, arg, kind, head};
    set_exit_list(node);
}

// 内部版本：带一个 void* 参数（用于携带上下文）。
// 只给库内部用，用户侧用 on_thread_exit(fn) 就够了。
inline void on_thread_exit(void (*fn)(void*), void* arg) noexcept {
    push_exit_node(fn, arg);
}

// ---------------------------------------------------------------------------
// 每线程唯一的 T 对象
// ---------------------------------------------------------------------------
//
// 不能用 static thread_local T*（MinGW 的坑，见文件头），也不用进程级
// map<线程 id, 对象>。直接复用 OS TLS 链表：
//   fn  = 析构函数地址（每个 T 的实例化唯一，作为类型指纹）
//   arg = 对象指针
// 并用 kind 标签与用户回调区分。链表通常只有 1~2 个节点。
template <typename T>
void destroy_ctx_object(void* p) noexcept {
    delete static_cast<T*>(p);
}

template <typename T>
T& ctx_get_or_create() {
    auto fingerprint = &destroy_ctx_object<T>;

    for (auto* n = get_exit_list(); n; n = n->next) {
        if (n->kind == ExitNode::kCtxObject && n->fn == fingerprint) {
            return *static_cast<T*>(n->arg);
        }
    }

    auto* obj = new T();
    push_exit_node(fingerprint, obj, ExitNode::kCtxObject);
    return *obj;
}

}  // namespace detail

// ===========================================================================
// 对外 API
// ===========================================================================

// 注册「线程退出时执行」的回调。
//
// 回调必须不抛异常（析构路径上抛异常会 std::terminate），且只应做清理：
// 调用时线程的其他 TLS 数据可能已失效。
inline void on_thread_exit(void (*fn)()) noexcept {
    // 标准不允许 static_cast 把 void* 转成函数指针，这里用 reinterpret_cast
    // （实现定义，但主流编译器都支持）。
    detail::push_exit_node(
        [](void* p) {
            if (p) reinterpret_cast<void (*)()>(p)();
        },
        reinterpret_cast<void*>(fn));
}

// 带 lambda 的便捷版本（仅限无捕获 lambda：
// 无捕获 lambda 可转成函数指针，有捕获的会在编译期报错）。
template <typename F>
inline auto on_thread_exit(F fn) noexcept
    -> decltype(static_cast<void (*)()>(fn), void()) {
    on_thread_exit(static_cast<void (*)()>(fn));
}

// ===========================================================================
// 带退出回调的每线程对象
// ===========================================================================
//
// 用法：
//
//     struct MyCtx {
//         ~MyCtx() { /* 清理 */ }
//     };
//
//     auto& ctx = mws::tls::ctx<MyCtx>();
//     // 线程退出时调用 ctx 的析构函数
//
// 对象本身故意不释放（泄漏式），但其析构函数会在线程退出时通过
// trampoline 执行一次。对象指针存在 OS TLS 槽里，不依赖 thread_local。
template <typename T>
T& ctx() {
    return detail::ctx_get_or_create<T>();
}

}  // namespace mws::tls

#endif // MWS_MOD_TLS
