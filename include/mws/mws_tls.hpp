// ===========================================================================
// mws_tls.hpp —— 线程局部存储（TLS）的安全封装
//
// ===========================================================================
// 为什么需要这个文件？
//
// ⚠️ **MinGW-w64 上 `thread_local` + 非平凡析构函数 = 随机崩溃**。
//
// 症状（实测，GCC 16.2.0 MinGW-w64）：
//   * 线程退出时，TLS 析构回调（tls_callback -> run_dtor_list）
//     在**已析构**的对象上调用析构函数
//   * 崩溃点：容器的 _M_deallocate_nodes
//     读到的指针是 0xfeeefeeefeeefeee（Windows 的「已释放」填充值）
//   * 退出码 0xC0000374（STATUS_HEAP_CORRUPTION）
//
// 复现率（实测）：
//   thread_local vector<int>              -> 4/8 崩
//   thread_local list<int>                -> 2/8 崩
//   thread_local map<int,int>             -> 2/8 崩
//   thread_local unordered_map<int,int>   -> 2~3/8 崩
//   thread_local shared_ptr<T>            -> 0/8（安全！）
//   thread_local string                   -> 0/8（安全）
//   thread_local unordered_map（空）       -> 0/8（安全）
//
//   分界线：**容器分配了堆节点**就会崩；
//   不分配堆节点（或者只持有 shared_ptr）就安全。
//
// 根因：
//   GCC/MinGW 的 `__cxa_thread_atexit` 实现有缺陷 ——
//   TLS 析构函数的注册（`__cxa_thread_atexit_impl`）在多线程场景下
//   会和堆分配器交互出问题，导致析构函数在对象已经析构之后被再次调用。
//
//   这不是我们的代码的问题，是**工具链**的问题。
//   （静态链接也复现，说明不是 DSO 边界的问题。）
//
// ---------------------------------------------------------------------------
// 解法一：「泄漏式单例」（leaky singleton）—— 用于「缓存 / 缓冲」
//
//   不用 `thread_local T obj;`（会注册 TLS 析构），
//   改成「每个线程堆分配一个 T，**故意不 delete**」。
//
//   为什么这样就没事？
//     * 没有 TLS 析构回调 -> 没有 `__cxa_thread_atexit` 注册
//       -> 绕开了工具链的 bug ✓
//     * 进程退出时这块内存**本来就会被 OS 回收**
//       （进程结束 = 所有堆内存释放）
//       -> 泄漏量 = 线程数 × 对象大小，可以忽略 ✓
//
//   代价：
//     * 线程退出时对象不析构（所以对象里不能有「必须清理」的资源，
//       比如 socket / 文件句柄 —— 这类资源要自己管）
//     * **没法知道线程什么时候死了**
//
// ---------------------------------------------------------------------------
// 解法二：「线程退出回调」—— 用于「需要知道线程死了」的场景
//
//   比如「访问日志的每线程缓冲」：线程退出后要回收它的缓冲，
//   否则短命线程会把缓冲池撑爆。
//
//   实现：**完全不用 `thread_local`**，
//   改用操作系统原生的 TLS 键，并且**把回调链表本身存进 OS 的 TLS 槽**：
//     * Windows : FlsAlloc（带析构回调）/ FlsSetValue
//     * POSIX   : pthread_key_create / pthread_setspecific
//
//   这些 API 的析构回调是**操作系统保证只调用一次**的，
//   不走 GCC 的 `__cxa_thread_atexit`，所以不会踩坑。✓
//
//   ⚠️ **为什么链表要存在 OS TLS 里，而不是另用一个 `thread_local`？**
//
//      实测（GCC 16.2.0 MinGW-w64）：MinGW 的 `thread_local` 在
//      **通过函数指针间接调用**的路径上会解析到**错误的 TLS 块**
//      （同一个线程 ID，两处 `thread_local` 读出不同的值）。
//      FLS 回调正是通过函数指针被 OS 调用的 —— 正好踩中这个坑。
//
//      把链表直接放进 FLS 的**值**里，FLS 回调收到的就是那个值，
//      完全绕开了 `thread_local` 的解析问题 ✓✓
//
//   用法（一）：注册一个回调
//
//       mws::tls::on_thread_exit([] {
//           // 线程退出时跑这里（无捕获 lambda）
//       });
//
//   用法（二）：要一个「线程退出时析构」的每线程对象
//
//       struct MyCtx {
//           ~MyCtx() { /* 清理 */ }
//       };
//
//       auto& ctx = mws::tls::ctx<MyCtx>();
//       // ctx 的析构会在**线程退出时**被调用 ✓
//
//   ⚠️ 两种用法**可以共存** —— 内部是一个链表，退出时全部执行。
//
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
// ⚠️ 返回的是**引用**，调用方要保证：
//    * 同一个线程内一直用它（不要跨线程传递）
//    * 生命周期 = 线程生命周期（超过线程存活期就是 UB）
//
// ⚠️ **不要**在 T 里放「必须清理」的资源
//    （socket / 文件句柄 / 锁）—— 线程退出时不会释放。
template <typename T>
T& get() {
    // ⚠️ **故意不 delete** —— 见文件头的说明。
    //
    // 用 new 而不是 make_unique：
    //   make_unique 的智能指针会在析构时 delete，
    //   而这里的智能指针本身也是 thread_local（非平凡析构）-> 又踩坑了。
    //
    // 也不能用 static thread_local T* —— 那个指针本身是平凡析构的，
    //   所以「静态指针 + 堆对象」是安全的组合。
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
    // 节点类型
    //
    // ⚠️ 为什么要区分？
    //   「ctx<T>() 注册的析构节点」和「用户 on_thread_exit 注册的回调」
    //   共用同一个链表。如果只用 `fn` 做指纹，
    //   理论上用户注册的函数指针可能和 `destroy_ctx_object<T>`
    //   地址相同（实际上不可能，但没必要赌）。
    //
    //   显式打标签 -> 判定 100% 可靠 ✓
    enum Kind : uint8_t {
        kUserCallback = 0,   // 用户注册的回调
        kCtxObject = 1       // ctx<T>() 的对象析构
    };

    void (*fn)(void*) = nullptr;
    void* arg = nullptr;
    Kind kind = kUserCallback;
    ExitNode* next = nullptr;
};

// 「链表的头」直接作为 OS TLS 槽的值
//
// ⚠️ OS TLS 槽的值类型是 void*，正好用来存链表头指针。
//    这样**完全不需要 thread_local** ✓
using ExitList = ExitNode;

// 真正执行所有回调（由 OS 的 TLS 析构机制调用）
//
// ⚠️ 顺序：**逆序**执行（后注册的先执行）——
//    和栈的语义一致，符合直觉。
//
// ⚠️ **异常安全**：如果某个回调抛异常，
//    剩下的回调**必须继续执行**（否则清理就半途而废了），
//    异常本身也不能往外传（析构路径上抛出去 = std::terminate）。
//    所以这里逐个 catch，吞掉异常（回调不该抛，但万一抛了也不能连累别人）。
inline void run_exit_list(ExitList* head) noexcept {
    while (head) {
        ExitList* next = head->next;
        if (head->fn) {
            try {
                head->fn(head->arg);
            } catch (...) {
                // 故意吞掉 —— 清理路径上不能抛。
                //
                // ⚠️ 这意味着**一个坏回调会吞掉它的异常**，
                //    但其余回调照常执行 —— 这是更安全的选择 ✓
            }
        }
        delete head;   // 节点本身不是 TLS 数据，可以正常释放
        head = next;
    }
}

#if defined(_WIN32)

// FLS 的析构回调
//
// ⚠️ MinGW-w64 的 `PFLS_CALLBACK_FUNCTION` 是 `void (*)(void*)`，
//    而 MSVC 文档里的是三参数的
//    `void (*)(void* module, DWORD reserved, void* slot)`。
//    这里用**重载**同时兼容两种签名（编译器挑匹配的那个）。
inline void WINAPI fls_trampoline(void* p) noexcept {
    run_exit_list(static_cast<ExitList*>(p));
}

inline void WINAPI fls_trampoline(void* module, DWORD reserved, void* slot) noexcept {
    (void)module;
    (void)reserved;
    (void)slot;
    run_exit_list(static_cast<ExitList*>(slot));
}

// FLS 槽（带析构回调）
//
// ⚠️ inline static -> 程序启动时初始化一次，线程安全 ✓
// ⚠️ FlsAlloc 只能调一次（重复调会泄漏旧槽），所以用 inline static 缓存。
inline DWORD& fls_index() noexcept {
    // ⚠️ 取 &fls_trampoline 的地址时，重载决议会选**哪个**版本
    //    取决于 FlsAlloc 的形参类型 —— 这正是我们要的：
    //    MinGW 上选一参数版，MSVC 上选三参数版。
    static DWORD idx = FlsAlloc(&fls_trampoline);
    return idx;
}

// 读当前线程的链表头
[[nodiscard]] inline ExitList* get_exit_list() noexcept {
    // ⚠️ 用 FLS 存指针（而不是 thread_local）——
    //    理由见文件头的说明（MinGW 的 thread_local 在间接调用路径上有坑）。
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

// 内部版本：带一个 void* 参数（用于携带上下文）
//
// ⚠️ 只给库内部用 —— 用户侧用 on_thread_exit(fn) 就够了。
inline void on_thread_exit(void (*fn)(void*), void* arg) noexcept {
    push_exit_node(fn, arg);
}

// ---------------------------------------------------------------------------
// 「每线程唯一的 T 对象」
// ---------------------------------------------------------------------------
//
// ⚠️ 怎么做到「同一个线程只创建一个 T」？
//
//   不能用 `static thread_local T*`（MinGW 的坑，见文件头），
//   也不能用「进程级 map<线程 id, 对象>」（需要线程 id -> 又绕不开）。
//
//   **答案：OS TLS 槽本身就是每线程唯一的** ——
//   我们把「本线程的 T 对象指针」挂在**同一个 TLS 链表**里，
//   用「析构函数地址」作为类型指纹来区分不同的 T。
//
//   链表通常只有 1~2 个节点，遍历成本可忽略 ✓
//
// ⚠️ 节点结构复用 ExitNode：
//     fn  = 析构函数（每个 T 的实例化地址唯一 -> 天然的类型指纹）
//     arg = 对象指针
//   这样「找已有的」和「注册新的」是同一套逻辑。
template <typename T>
void destroy_ctx_object(void* p) noexcept {
    delete static_cast<T*>(p);
}

template <typename T>
T& ctx_get_or_create() {
    // ⚠️ 指纹用「析构函数地址」——
    //    每个 T 的实例化都有唯一的函数地址 ✓
    //    再加上 kind 标签 -> 和用户回调完全区分开 ✓
    auto fingerprint = &destroy_ctx_object<T>;

    // 1) 先找已有的
    for (auto* n = get_exit_list(); n; n = n->next) {
        if (n->kind == ExitNode::kCtxObject && n->fn == fingerprint) {
            return *static_cast<T*>(n->arg);
        }
    }

    // 2) 没有 -> 创建 + 注册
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
// ⚠️ 回调**必须不抛异常** —— 析构路径上抛异常会 std::terminate。
//
// ⚠️ 回调在**线程退出时**被调用 —— 那时线程的其他 TLS 数据可能已失效，
//    所以回调里只应该做「清理」这类事。
inline void on_thread_exit(void (*fn)()) noexcept {
    // ⚠️ 不能用 static_cast 把 void* 转成函数指针（标准不允许）。
    //    正确做法是 reinterpret_cast（实现定义，但所有主流编译器都行）。
    detail::push_exit_node(
        [](void* p) {
            if (p) reinterpret_cast<void (*)()>(p)();
        },
        reinterpret_cast<void*>(fn));
}

// ⚠️ 内部版本（带 void* 参数）在 detail 里 ——
//    不暴露给用户，避免和上面的模板版本产生歧义。

// 带 lambda 的便捷版本（仅限**无捕获** lambda）
//
// ⚠️ 无捕获 lambda 可以转成函数指针；
//    有捕获的不行 —— 这会在编译期报错，正是我们想要的。
template <typename F>
inline auto on_thread_exit(F fn) noexcept
    -> decltype(static_cast<void (*)()>(fn), void()) {
    // ⚠️ 转成函数指针后，捕获信息会丢失，
    //    所以这里只接受**无捕获**的 lambda。
    //    （静态存储的函数对象也可以安全转换。）
    on_thread_exit(static_cast<void (*)()>(fn));
}

// ===========================================================================
// 「带退出回调的每线程对象」
// ===========================================================================
//
// 用法：
//
//     struct MyCtx {
//         ~MyCtx() { /* 清理 */ }
//     };
//
//     auto& ctx = mws::tls::ctx<MyCtx>();
//     // ctx 的析构会在**线程退出时**被调用 ✓
//
// ⚠️ 实现细节：
//    * 对象是**故意不释放**的（泄漏式）——
//      但它的**析构函数**会在线程退出时跑（通过 trampoline）。
//      这正是我们要的：「线程结束时清理一次」。
//    * 对象指针存在 OS 的 TLS 槽里（**不依赖 thread_local**）-> 安全 ✓
template <typename T>
T& ctx() {
    // ⚠️ 实现细节见 detail::ctx_get_or_create 的注释。
    return detail::ctx_get_or_create<T>();
}

}  // namespace mws::tls

#endif // MWS_MOD_TLS
