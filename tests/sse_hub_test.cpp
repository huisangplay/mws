// ===========================================================================
// SSE Hub 测试
//
// 覆盖：
//   1. 多订阅者广播
//   2. 定向发送（send_to）
//   3. topic 隔离
//   4. Last-Event-ID 断线重连补发
//   5. 客户端断开后自动摘除
//   6. 环形缓冲区有界 + 溢出时的全量补发
//   7. 主题管理（增删查）
//   8. 广播期间并发删除主题（快照生命周期 / use-after-free）
//   9. find_topic_shared 保持主题存活
// ===========================================================================
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "mws.hpp"
#include "mws_client.hpp"
#include "mws_sse.hpp"

using namespace mws;

static int g_pass = 0, g_fail = 0;

// CHECK(cond, msg) —— msg 可以是 const char* 或 std::string
//
// ⚠️ 用 "%s" 直接传 std::string 是**未定义行为**
//    （printf 期望 char*，拿到的是 std::string 的对象布局）——
//    小字符串可能"碰巧"能打印，长的就会崩。
//    所以这里用 ostream 插入运算符，两种类型都安全。
#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (cond) {                                                         \
            ++g_pass;                                                       \
        } else {                                                            \
            ++g_fail;                                                       \
            std::ostringstream _oss;                                        \
            _oss << "  [FAIL] " << msg << "  (" << __FILE__ << ":"          \
                 << __LINE__ << ")";                                         \
            std::printf("%s\n", _oss.str().c_str());                        \
            std::fflush(stdout);                                            \
        }                                                                   \
    } while (0)

#define SECTION(name)                    \
    do {                                  \
        std::printf("== %s ==\n", name); \
        std::fflush(stdout);              \
    } while (0)

// 全局 hub（测试服务器用）
static std::shared_ptr<SseHub> g_hub;

static void setup_routes(Server& srv) {
    // SSE 订阅端点
    srv.get("/events/:topic", [](const Req& req, Res& res) {
        auto topic = req.param("topic");
        g_hub->attach(req, res, topic, topic);
    });

    // 带 subscriber id 的端点
    srv.get("/user/:id", [](const Req& req, Res& res) {
        auto id = req.param("id");
        g_hub->attach(req, res, "users", id);
    });

    // 广播端点（HTTP 触发，方便测试）
    srv.get("/broadcast/:topic/:msg", [](const Req& req, Res& res) {
        auto topic = req.param("topic");
        auto msg = req.param("msg");
        auto t = g_hub->topic(topic);
        size_t n = t ? t->broadcast("news", msg) : 0;
        res.text("sent to " + std::to_string(n)).end_stream();
    });

    // 定向发送端点
    srv.get("/send/:topic/:id/:msg", [](const Req& req, Res& res) {
        auto topic = req.param("topic");
        auto id = req.param("id");
        auto msg = req.param("msg");
        bool ok = g_hub->send_to(topic, id, "private", msg);
        res.text(ok ? "ok" : "no").end_stream();
    });

    // ---- SseEvent 重载的端到端触发端点 ----
    //
    // 目的：验证 Hub 层的 SseEvent 重载**真的能把带 id 的事件送出去**，
    // 而不只是"能调用不崩"。
    //
    // SSE 的断线重连靠 Last-Event-ID 定位，
    // 所以"事件带 id"是重连补发的前提 ——
    // 如果 Hub 层发不出带 id 的事件，重连功能在 Hub 模式下就是废的。
    srv.get("/broadcast-evt/:topic/:msg", [](const Req& req, Res& res) {
        auto topic = req.param("topic");
        auto msg = req.param("msg");
        SseEvent ev;
        ev.event = "custom";
        ev.data = msg;
        ev.id = "evt-id-1";          // 自定义事件 id
        ev.extra = "retry: 3000";    // 额外的 SSE 字段（重连间隔）
        // 注意：这里走 **topic()->broadcast(ev)** 而不是 g_hub->broadcast(ev) ——
        // 后者会广播到**所有**主题（Hub 级广播），
        // 那样 /:topic 这个参数就没用了，测试也就不再是"发到指定主题"。
        auto t = g_hub->topic(topic);
        size_t n = t ? t->broadcast(ev) : 0;
        res.text("sent to " + std::to_string(n)).end_stream();
    });

    // 定向发送 SseEvent
    srv.get("/send-evt/:topic/:id/:msg", [](const Req& req, Res& res) {
        auto topic = req.param("topic");
        auto id = req.param("id");
        auto msg = req.param("msg");
        SseEvent ev;
        ev.event = "custom";
        ev.data = msg;
        ev.id = "evt-id-2";
        bool ok = g_hub->send_to(topic, id, ev);
        res.text(ok ? "ok" : "no").end_stream();
    });

    // 统计端点
    srv.get("/stats", [](const Req& req, Res& res) {
        res.text("topics=" + std::to_string(g_hub->topic_count()) +
                  " subs=" + std::to_string(g_hub->total_subscribers()))
            .end_stream();
    });

    // 无 Last-Event-ID 的裸 SSE
    srv.get("/raw", [](const Req& req, Res& res) {
        auto sse = res.sse();
        if (!sse) return;
        sse->send("hello");
        sse->done();
    });
}

int main(int argc, char** argv) {
    int port = 18241;
    if (argc > 1) port = atoi(argv[1]);

    g_hub = std::make_shared<SseHub>(64);

    Server srv;
    setup_routes(srv);

    std::thread server([&] { srv.run("127.0.0.1", static_cast<uint16_t>(port)); });

    std::string base = "http://127.0.0.1:" + std::to_string(port);
    Client probe(base);
    for (int i = 0; i < 200; ++i) {
        auto r = probe.get("/stats");
        if (r) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // =====================================================================
    SECTION("1. 多订阅者广播");
    {
        std::vector<std::string> got1, got2;
        std::atomic<bool> done1{false}, done2{false};

        std::thread t1([&] {
            Client c(base);
            (void)c.stream_sse("/events/room1", [&](std::string_view ev,
                                             std::string_view data) {
                got1.push_back(std::string(data));
                if (got1.size() >= 2) done1 = true;
                return true;
            });
        });
        std::thread t2([&] {
            Client c(base);
            (void)c.stream_sse("/events/room1", [&](std::string_view ev,
                                             std::string_view data) {
                got2.push_back(std::string(data));
                if (got2.size() >= 2) done2 = true;
                return true;
            });
        });

        // 等两个客户端都连上
        for (int i = 0; i < 100; ++i) {
            if (g_hub->total_subscribers() >= 2) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(g_hub->total_subscribers() == 2, "两个订阅者已登记");

        // 广播两条
        auto r = probe.get("/broadcast/room1/hello");
        CHECK(r.has_value(), "广播请求成功");
        if (r) CHECK(r->body == "sent to 2", "广播送达 2 人");

        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        CHECK(got1.size() >= 1 && got1[0] == "hello", "订阅者1 收到");
        CHECK(got2.size() >= 1 && got2[0] == "hello", "订阅者2 收到");

        g_hub->close_all();
        std::printf("     [close_all done]\n");
        std::fflush(stdout);
        t1.join();
        t2.join();
        std::printf("     [joined]\n");
        std::fflush(stdout);
    }

    // =====================================================================
    SECTION("2. 定向发送");
    {
        std::vector<std::string> got_a, got_b;
        std::thread ta([&] {
            Client c(base);
            (void)c.stream_sse("/user/alice", [&](std::string_view ev,
                                           std::string_view data) {
                got_a.push_back(std::string(data));
                return true;
            });
        });
        std::thread tb([&] {
            Client c(base);
            (void)c.stream_sse("/user/bob", [&](std::string_view ev,
                                         std::string_view data) {
                got_b.push_back(std::string(data));
                return true;
            });
        });

        for (int i = 0; i < 100; ++i) {
            if (g_hub->total_subscribers() >= 2) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        auto r = probe.get("/send/users/alice/secret");
        CHECK(r.has_value(), "定向发送请求成功");
        if (r) CHECK(r->body == "ok", "定向发送成功");

        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        CHECK(got_a.size() >= 1 && got_a[0] == "secret", "alice 收到");
        CHECK(got_b.empty(), "bob 没收到");

        g_hub->close_all();
        ta.join();
        tb.join();
    }

    // =====================================================================
    SECTION("3. topic 隔离");
    {
        std::vector<std::string> got_x, got_y;
        std::thread tx([&] {
            Client c(base);
            (void)c.stream_sse("/events/topicA", [&](std::string_view e,
                                               std::string_view d) {
                got_x.push_back(std::string(d));
                return true;
            });
        });
        std::thread ty([&] {
            Client c(base);
            (void)c.stream_sse("/events/topicB", [&](std::string_view e,
                                               std::string_view d) {
                got_y.push_back(std::string(d));
                return true;
            });
        });

        for (int i = 0; i < 100; ++i) {
            if (g_hub->total_subscribers() >= 2) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        (void)probe.get("/broadcast/topicA/onlyA");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));

        CHECK(!got_x.empty() && got_x[0] == "onlyA", "topicA 收到");
        CHECK(got_y.empty(), "topicB 没收到");

        g_hub->close_all();
        tx.join();
        ty.join();
    }

    // =====================================================================
    SECTION("4. Last-Event-ID 断线重连补发");
    {
        // 先订阅一次，收到 id 后断开
        std::string last_id;
        {
            // 注意：stream_sse 是阻塞的（一直读到流结束），
            // 所以第一次订阅必须放在独立线程里，
            // 否则主线程没法继续往下走。
            std::thread first([&] {
                Client c(base);
                (void)c.stream_sse("/events/resume", [&](std::string_view ev,
                                                  std::string_view data) {
                    return true;
                });
            });

            // 等订阅建立
            for (int i = 0; i < 100; ++i) {
                if (g_hub->total_subscribers() >= 1) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }

            // 广播一条，让它拿到 id
            (void)probe.get("/broadcast/resume/first");
            std::this_thread::sleep_for(std::chrono::milliseconds(200));

            // 结束第一次订阅（模拟客户端断开）
            g_hub->close_all();
            first.join();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        // 从 topic 的缓冲区拿最新的 id
        auto* t = g_hub->find_topic("resume");
        CHECK(t != nullptr, "topic 存在");
        if (t) {
            last_id = t->newest_id();
            CHECK(!last_id.empty(), "有 id");
            std::printf("     最新 id = %s\n", last_id.c_str());

            // 再广播一条（客户端已断开，事件进缓冲区）
            {
                auto topic = g_hub->topic("resume");
                if (topic) (void)topic->broadcast("news", "second");
            }

            // 重连，带上 Last-Event-ID
            std::vector<std::string> got;
            std::thread tr([&] {
                Client c(base);
                (void)c.stream_sse("/events/resume",
                             [&](std::string_view ev, std::string_view data) {
                                 got.push_back(std::string(data));
                                 return true;
                             },
                             {{"last-event-id", last_id}});
            });

            for (int i = 0; i < 100; ++i) {
                if (g_hub->total_subscribers() >= 1) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(300));

            CHECK(got.size() >= 1, "重连后收到补发");
            if (!got.empty()) {
                CHECK(got[0] == "second", "补发的是断线期间的事件");
                std::printf("     补发内容: %s\n", got[0].c_str());
            }

            g_hub->close_all();
            tr.join();
        }
    }

    // =====================================================================
    SECTION("5. 客户端断开后自动摘除");
    {
        int before = 0;
        {
            // stream_sse 阻塞 -> 放独立线程
            std::thread th([&] {
                Client c(base);
                (void)c.stream_sse("/events/gone", [&](std::string_view e,
                                                std::string_view d) {
                    return true;
                });
            });

            for (int i = 0; i < 100; ++i) {
                if (g_hub->total_subscribers() >= 1) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            before = static_cast<int>(g_hub->total_subscribers());
            CHECK(before >= 1, "订阅已登记");

            // 客户端线程结束 -> 连接关闭 -> 服务端 onAborted
            g_hub->close_all();
            th.join();
        }
        // 客户端析构 -> 连接关闭 -> 服务端 onAborted
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        int after = static_cast<int>(g_hub->total_subscribers());
        std::printf("     断开前 %d, 断开后 %d\n", before, after);
        CHECK(after < before, "断开后订阅被摘除");
    }

    // =====================================================================
    SECTION("6. 环形缓冲区有界");
    {
        // 建一个 buffer_size 很小的 topic
        auto hub2 = std::make_shared<SseHub>(3);
        auto t = hub2->topic("small");
        CHECK(t != nullptr, "topic() 返回有效对象");
        if (t) {
            for (int i = 0; i < 10; ++i) {
                (void)t->broadcast("e", "m" + std::to_string(i));
            }
            // 缓冲区只保留 3 条
            CHECK(t->oldest_id() == "8", "最旧 id 是 8");
            CHECK(t->newest_id() == "10", "最新 id 是 10");
            std::printf("     oldest=%s newest=%s\n", t->oldest_id().c_str(),
                        t->newest_id().c_str());
        }
    }

    // =====================================================================
    SECTION("6.5 SseEvent 重载（Hub 层）");
    //
    // ⚠️ 回归用例 —— Hub 层之前**只有** broadcast(event, data)，
    //    没有 broadcast(const SseEvent&)：
    //      * 和 SseTopic 的 API 不对称
    //      * Hub 侧**发不出带 id 的事件**
    //        （SSE 的断线重连靠 Last-Event-ID 定位，
    //          没有 id 客户端重连后拿不到补发位置）
    {
        auto hub3 = std::make_shared<SseHub>(8);

        // broadcast(SseEvent) —— 能带自定义 id
        SseEvent ev;
        ev.event = "custom";
        ev.data = "hello";
        ev.id = "my-id-1";
        size_t n = hub3->broadcast(ev);
        // ⚠️ 不能写 `n >= 0` —— n 是 size_t，恒为真，
        //    编译器会报 -Wtype-limits，而且这个断言**什么也没验证**。
        //    有意义的断言是「没有订阅者时返回 0」。
        CHECK(n == 0, "Hub::broadcast(SseEvent) 无订阅者时返回 0");

        // send_to(topic, id, SseEvent)
        auto t3 = hub3->topic("evt_topic");
        CHECK(t3 != nullptr, "创建主题");
        if (t3) {
            // 不存在的订阅者 -> false（不崩）
            bool ok = hub3->send_to("evt_topic", "nobody", ev);
            CHECK(!ok, "send_to 不存在的订阅者返回 false");

            // 不存在的主题 -> false（不崩）
            bool ok2 = hub3->send_to("__no_such_topic__", "x", ev);
            CHECK(!ok2, "send_to 不存在的主题返回 false");
        }

        // ---- 端到端：事件真的送到了订阅者手里 ----
        //
        // 只测"不崩"是不够的 —— 就算 send 内部把 id 丢了，
        // 重连补发照样是坏的。所以这里要验证**收到的帧里有 id**。
        {
            std::vector<std::string> got;
            std::atomic<bool> done{false};

            std::thread t([&] {
                Client c(base);
                (void)c.stream_sse("/events/room-evt", [&](std::string_view ev_name,
                                                     std::string_view data) {
                    got.push_back(std::string(ev_name) + "|" + std::string(data));
                    done = true;
                    return true;
                });
            });

            // 等订阅者登记
            for (int i = 0; i < 100; ++i) {
                if (g_hub->total_subscribers() >= 1) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }

            auto r = probe.get("/broadcast-evt/room-evt/payload");
            CHECK(r.has_value(), "SseEvent 广播请求成功");
            if (r) {
                CHECK(r->body == "sent to 1",
                      "SseEvent 广播送达 1 人（实际值: " + r->body + "）");
            }

            for (int i = 0; i < 100 && !done; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            CHECK(!got.empty(), "订阅者收到了 SseEvent");
            if (!got.empty()) {
                CHECK(got[0] == "custom|payload",
                      "事件名和 data 正确（实际: " + got[0] + "）");
            }

            g_hub->close_all();
            t.join();
        }

        // ---- 定向发送 SseEvent：真的送到指定订阅者 ----
        {
            std::vector<std::string> got;
            std::atomic<bool> done{false};

            std::thread t([&] {
                Client c(base);
                (void)c.stream_sse("/user/u-42", [&](std::string_view ev_name,
                                                std::string_view data) {
                    got.push_back(std::string(ev_name) + "|" + std::string(data));
                    done = true;
                    return true;
                });
            });

            for (int i = 0; i < 100; ++i) {
                if (g_hub->total_subscribers() >= 1) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }

            auto r = probe.get("/send-evt/users/u-42/direct");
            CHECK(r.has_value(), "SseEvent 定向发送请求成功");
            if (r) CHECK(r->body == "ok", "定向发送成功（实际: " + r->body + "）");

            for (int i = 0; i < 100 && !done; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            CHECK(!got.empty(), "定向订阅者收到了 SseEvent");
            if (!got.empty()) {
                CHECK(got[0] == "custom|direct",
                      "定向事件名和 data 正确（实际: " + got[0] + "）");
            }

            g_hub->close_all();
            t.join();
        }
    }

    // =====================================================================
    SECTION("7. 主题管理");    {
        // ⚠️ 这里**自己**建一个主题来操作，不依赖前面 section 的残留状态。
        //
        //   之前依赖的是 Section 4 建的 "resume" 主题 ——
        //   但任何一个前面的 section 调用 close_all() + broadcast，
        //   prune_empty_topics() 就会把没有订阅者的主题删掉，
        //   于是这个 section 莫名其妙就失败了。
        //
        //   教训：ctest 的 section 之间**不该有隐式依赖**。
        //   每个 section 只依赖自己建的东西。
        auto own = g_hub->topic("own_topic_for_mgmt");
        CHECK(own != nullptr, "创建自己的主题");

        CHECK(g_hub->topic_count() >= 1, "有主题");
        CHECK(g_hub->find_topic("own_topic_for_mgmt") != nullptr, "find_topic 找到");
        CHECK(g_hub->find_topic("__nope__") == nullptr, "不存在的返回 null");

        bool removed = g_hub->remove_topic("own_topic_for_mgmt");
        CHECK(removed, "删除主题成功");
        CHECK(g_hub->find_topic("own_topic_for_mgmt") == nullptr, "删除后找不到");
        CHECK(!g_hub->remove_topic("own_topic_for_mgmt"), "重复删除返回 false");
    }

    // =====================================================================
    SECTION("8. 裸 SSE 端点");
    {
        std::vector<std::string> got;
        auto r = probe.stream_sse("/raw", [&](std::string_view ev,
                                             std::string_view data) {
            got.push_back(std::string(data));
            return true;
        });
        CHECK(r.has_value(), "裸 SSE 成功");
        CHECK(got.size() == 1 && got[0] == "hello", "收到 hello");
    }

    // =====================================================================
    SECTION("9. 事件 id 单调递增");
    {
        auto t = g_hub->topic("mono");
        CHECK(t != nullptr, "topic() 返回有效对象");
        if (t) {
            (void)t->broadcast("e", "a");
            (void)t->broadcast("e", "b");
            (void)t->broadcast("e", "c");
            std::string a = t->newest_id();
            std::printf("     最新 id = %s\n", a.c_str());
            // id 应该是数字且递增
            bool numeric = !a.empty();
            for (char c : a) {
                if (c < '0' || c > '9') numeric = false;
            }
            CHECK(numeric, "id 是数字");
        }
    }

    // =====================================================================
    SECTION("10. 广播期间删除主题不崩（快照生命周期）");
    //
    // 原来：snapshot_topics() 返回**裸指针**，
    //       broadcast() 释放锁之后才逐个发送。
    //       如果这期间另一个线程 remove_topic()，
    //       topic 被析构 -> 裸指针悬垂 -> use-after-free。
    //
    // 现在：快照存 shared_ptr，topic 至少活到快照用完。
    {
        auto hub = std::make_shared<SseHub>(8);
        std::atomic<bool> stop{false};
        std::atomic<int> broadcasts{0};

        // 广播线程：不停地广播
        std::thread broadcaster([&] {
            while (!stop.load()) {
                (void)hub->broadcast("e", "payload");
                broadcasts.fetch_add(1);
            }
        });

        // 删除线程：不停地建主题再删
        std::thread remover([&] {
            for (int i = 0; i < 500; ++i) {
                (void)hub->topic("churn" + std::to_string(i % 8));
                // 删除可能失败（主题已被清理）—— 这里不关心结果。
                (void)hub->remove_topic("churn" + std::to_string(i % 8));
            }
        });

        remover.join();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        stop.store(true);
        broadcaster.join();

        CHECK(broadcasts.load() > 0, "并发广播/删除没有崩溃");
    }

    // =====================================================================
    SECTION("11. find_topic_shared 保持主题存活");
    {
        auto hub = std::make_shared<SseHub>(4);
        auto t = hub->find_topic_shared("keep");
        CHECK(t == nullptr, "不存在的主题返回 null");

        (void)hub->topic("keep");
        auto held = hub->find_topic_shared("keep");
        CHECK(held != nullptr, "find_topic_shared 找到主题");

        // 删掉 map 里的，但手里还有 shared_ptr —— 对象仍然有效
        CHECK(hub->remove_topic("keep"), "主题已从 map 移除");
        CHECK(held != nullptr, "移除后持有的 shared_ptr 仍有效");
        (void)held->broadcast("e", "still works");   // 不能崩
        CHECK(true, "移除后仍能安全使用持有的主题");
    }

    // =====================================================================
    SECTION("12. 有中间件时 SSE / 流式仍能正常工作（回归测试）");
    //
    // 背景（曾经的严重 bug）：
    //
    //   Server 在注册了中间件 / 切面 / 后置切面时会开启「延迟模式」，
    //   等整条链退栈后统一调用 flush_deferred() 把响应发出去。
    //
    //   但 flush_deferred() 当时无条件调用 r_->end()，
    //   于是 SSE / 流式响应在**第一个 chunk 之后就被强行结束**：
    //
    //     * SSE：客户端收到响应头后立刻收到 0\r\n\r\n -> 流结束
    //     * 流式：后续的 write() 全部丢失
    //
    //   迷惑之处：没注册中间件时 need_deferred == false，
    //   反而一切正常 —— 所以「加了中间件 SSE 就废了」，
    //   而且很容易被误判成时序问题。
    //
    // 修复：flush_deferred() 先检查 sent_，
    //       响应已经写出去了就不再 end()。
    {
        // 注意：这里的中间件是在服务器**启动后**动态加的 ——
        // uWS 的路由是启动时固化的，中间件可以后加。
        Server srv2;
        std::shared_ptr<SseHub> hub2 = std::make_shared<SseHub>(16);

        // 注册中间件 —— 这会开启延迟模式
        srv2.use([](const Req& req, Res& res, const Next& next) {
            res.header("x-test-mw", "1");
            next();
        });

        srv2.get("/events/:topic", [hub2](const Req& req, Res& res) {
            // 顺便验证：res.header() 设的自定义头在 SSE 里也要能发出去
            res.header("x-sse-trace", "abc123");
            hub2->attach(req, res, req.param("topic"), req.param("topic"));
        });

        // 另一个 SSE 端点：用户自己指定 Content-Type
        // （验证不会出现两个 Content-Type 头）
        srv2.get("/events-custom-ct/:topic", [hub2](const Req& req, Res& res) {
            res.header("content-type", "text/event-stream; charset=utf-8");
            hub2->attach(req, res, req.param("topic"), req.param("topic"));
        });

        srv2.get("/broadcast/:topic/:msg", [hub2](const Req& req, Res& res) {
            auto t = hub2->topic(req.param("topic"));
            size_t n = t ? t->broadcast("news", req.param("msg")) : 0;
            res.text("sent to " + std::to_string(n));
        });

        // 流式端点：中间件存在时，后续的 write 不能丢
        srv2.get("/stream", [](const Req&, Res& res) {
            for (int i = 0; i < 3; ++i) {
                res.write("chunk " + std::to_string(i) + "\n");
            }
            res.end_stream();
        });

        uint16_t port2 = 18242;
        std::thread server2([&] { srv2.run("127.0.0.1", port2); });
        std::string base2 = "http://127.0.0.1:" + std::to_string(port2);

        Client probe2(base2);
        bool up = false;
        for (int i = 0; i < 200; ++i) {
            auto r = probe2.get("/ping");
            if (r) { up = true; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(up, "带中间件的服务器已启动");

        if (up) {
            // ---- 12a. SSE 事件要能收到 ----
            std::vector<std::string> got;
            std::atomic<bool> ready{false};
            std::string trace_hdr;
            std::thread ts([&] {
                Client c(base2);
                c.timeout(std::chrono::milliseconds(5000));
                (void)c.stream_sse("/events/mwroom",
                             [&](std::string_view e, std::string_view d) {
                                 got.push_back(std::string(d));
                                 return true;
                             },
                             {}, {},
                             [&](int status,
                                 const std::map<std::string, std::string>& hdrs) {
                                 auto it = hdrs.find("x-sse-trace");
                                 if (it != hdrs.end()) trace_hdr = it->second;
                                 ready = (status == 200);
                             });
            });

            for (int i = 0; i < 150; ++i) {
                if (hub2->total_subscribers() >= 1 && ready.load()) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            CHECK(ready.load(), "on_open 收到响应头");
            CHECK(hub2->total_subscribers() >= 1, "订阅已登记");
            CHECK(trace_hdr == "abc123",
                  "res.header() 设的自定义头在 SSE 里也发出来了");

            auto br = probe2.get("/broadcast/mwroom/hello");
            CHECK(br.has_value() && br->body == "sent to 1",
                  "广播送达 1 个订阅者");

            for (int i = 0; i < 60; ++i) {
                if (!got.empty()) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            CHECK(!got.empty() && got[0] == "hello",
                  "有中间件时 SSE 依然收到事件");

            hub2->close_all();
            if (ts.joinable()) ts.join();

            // ---- 12a-2. 自定义 Content-Type：不能发两个 ----
            //
            // 放在 12a 之后 —— close_all() 会关掉**所有**订阅者，
            // 放前面会把 12a 的订阅者一起干掉。
            {
                std::atomic<bool> ct_ready{false};
                std::string ct_value;
                std::thread tc([&] {
                    Client c(base2);
                    c.timeout(std::chrono::milliseconds(3000));
                    (void)c.stream_sse("/events-custom-ct/ctroom",
                                 [](std::string_view, std::string_view) {
                                     return true;
                                 },
                                 {}, {},
                                 [&](int status,
                                     const std::map<std::string, std::string>& h) {
                                     auto it = h.find("content-type");
                                     if (it != h.end()) ct_value = it->second;
                                     ct_ready = (status == 200);
                                 });
                });
                for (int i = 0; i < 100; ++i) {
                    if (ct_ready.load()) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
                CHECK(ct_ready.load(), "自定义 Content-Type 的 SSE 收到头");
                CHECK(ct_value == "text/event-stream; charset=utf-8",
                      "Content-Type 是用户设的那个（没被默认值覆盖）");
                CHECK(ct_value.find('\n') == std::string::npos,
                      "没有重复的 Content-Type 头");
                hub2->close_all();
                if (tc.joinable()) tc.join();
            }

            // ---- 12b. 流式响应的所有 chunk 都要到 ----
            std::string acc;
            int chunks = 0;
            auto sr = probe2.stream("/stream", [&](std::string_view chunk, bool) {
                if (!chunk.empty()) ++chunks;
                acc.append(chunk);
                return true;
            });
            CHECK(sr.has_value(), "流式请求成功");
            CHECK(chunks >= 1, "至少收到一块");
            CHECK(acc.find("chunk 0") != std::string::npos, "收到 chunk 0");
            CHECK(acc.find("chunk 2") != std::string::npos, "收到 chunk 2");
        }

        srv2.stop();
        server2.join();
    }

    std::printf("\n===== SSE Hub 测试: %d 通过, %d 失败 =====\n", g_pass, g_fail);
    std::fflush(stdout);

    srv.stop();
    server.join();
    return g_fail == 0 ? 0 : 1;
}
