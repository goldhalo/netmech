// ============================================================================
//  test_runtime_sched.cpp —— Runtime 通用投递 / 定时 / 线程启动钩子
//
//  覆盖：
//    * post() 在目标 io 线程执行，io_index 按线程数取模；
//    * 启动钩子为每条 io 线程恰好调用一次、异常不影响线程；
//    * after() 一次性、every() 周期、回调落点正确；
//    * cancel()（含回调内自取消）与句柄释放语义；
//    * shutdown 后 post/after 拒绝、未触发定时器不再执行。
// ============================================================================
#include <netmech/net.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "test_framework.hpp"
#include "test_support.hpp"

using namespace netmech;
using namespace netmech_test;
using namespace std::chrono_literals;

namespace {

Runtime::Options options_with_threads(std::size_t n)
{
    Runtime::Options opts;
    opts.io_threads = n;
    return opts;
}

} // namespace

// ---------------------------------------------------------------------------
// 1. 线程启动钩子 + post 到指定线程
// ---------------------------------------------------------------------------
NETMECH_TEST(runtime_post_runs_on_target_io_thread)
{
    std::array<std::thread::id, 2> thread_ids{};
    std::array<int, 2> starts{0, 0};
    std::atomic<int> start_total{0};
    std::thread::id main_id = std::this_thread::get_id();

    Runtime::Options opts = options_with_threads(2);
    opts.on_thread_start = [&](std::size_t index) {
        thread_ids[index] = std::this_thread::get_id();
        ++starts[index];
        start_total.fetch_add(1, std::memory_order_release);
    };

    auto rt = Runtime::create(opts);
    REQUIRE(rt != nullptr);
    REQUIRE(wait_for([&] { return start_total.load(std::memory_order_acquire) == 2; },
                     3000ms));
    CHECK_EQ(starts[0], 1);
    CHECK_EQ(starts[1], 1);

    std::array<std::atomic<bool>, 2> ran{};
    std::array<std::atomic<bool>, 2> on_expected_thread{};
    std::array<std::atomic<bool>, 2> on_io_thread{};
    ran[0].store(false);
    ran[1].store(false);
    on_expected_thread[0].store(false);
    on_expected_thread[1].store(false);
    on_io_thread[0].store(false);
    on_io_thread[1].store(false);

    const auto run_on = [&](std::size_t index) {
        return rt->post(index, [&, index] {
            ran[index].store(true, std::memory_order_release);
            on_expected_thread[index].store(
                std::this_thread::get_id() == thread_ids[index],
                std::memory_order_release);
            on_io_thread[index].store(rt->is_io_thread(), std::memory_order_release);
        });
    };
    CHECK(run_on(0));
    CHECK(run_on(1));

    REQUIRE(wait_for([&] {
        return ran[0].load(std::memory_order_acquire) &&
               ran[1].load(std::memory_order_acquire);
    }, 3000ms));
    CHECK(on_expected_thread[0].load());
    CHECK(on_expected_thread[1].load());
    CHECK(on_io_thread[0].load());
    CHECK(on_io_thread[1].load());
    CHECK(!rt->is_io_thread());
    CHECK(std::this_thread::get_id() == main_id);

    // io_index 取模：索引 5 落到线程 1。
    std::atomic<bool> modulo_ok{false};
    CHECK(rt->post(5, [&] {
        modulo_ok.store(std::this_thread::get_id() == thread_ids[1],
                        std::memory_order_release);
    }));
    REQUIRE(wait_for([&] { return modulo_ok.load(std::memory_order_acquire); }, 3000ms));
    CHECK(modulo_ok.load());

    // 任务异常不得拖垮 io 线程。
    std::atomic<bool> after_throw{false};
    CHECK(rt->post(0, [] { throw std::runtime_error("boom"); }));
    CHECK(rt->post(0, [&] { after_throw.store(true, std::memory_order_release); }));
    REQUIRE(wait_for([&] { return after_throw.load(std::memory_order_acquire); }, 3000ms));

    rt->shutdown();
    CHECK(!rt->running());
    CHECK(!rt->post(0, [] {}));
}

// ---------------------------------------------------------------------------
// 2. 启动钩子抛异常：线程仍能运行
// ---------------------------------------------------------------------------
NETMECH_TEST(runtime_thread_start_hook_exception_is_contained)
{
    std::atomic<int> starts{0};
    Runtime::Options opts = options_with_threads(1);
    opts.on_thread_start = [&](std::size_t) {
        starts.fetch_add(1, std::memory_order_release);
        throw std::runtime_error("bad hook");
    };
    auto rt = Runtime::create(opts);
    REQUIRE(rt != nullptr);
    REQUIRE(wait_for([&] { return starts.load(std::memory_order_acquire) == 1; }, 3000ms));

    std::atomic<bool> posted{false};
    CHECK(rt->post(0, [&] { posted.store(true, std::memory_order_release); }));
    REQUIRE(wait_for([&] { return posted.load(std::memory_order_acquire); }, 3000ms));
    rt->shutdown();
}

// ---------------------------------------------------------------------------
// 3. after：一次性 + 取消 + 释放句柄不取消 + shutdown 后不再触发
// ---------------------------------------------------------------------------
NETMECH_TEST(runtime_after_fires_once_and_cancel_is_async_best_effort)
{
    auto rt = Runtime::create(options_with_threads(1));
    REQUIRE(rt != nullptr);

    std::atomic<int> fired{0};
    std::atomic<bool> on_io{false};

    auto t = rt->after(0, 30ms, [&] {
        on_io.store(rt->is_io_thread(), std::memory_order_release);
        fired.fetch_add(1, std::memory_order_release);
    });
    CHECK(t.running());
    REQUIRE(wait_for([&] { return fired.load(std::memory_order_acquire) == 1; }, 3000ms));
    CHECK(!t.running());               // 一次性定时器触发后即非活动
    CHECK(on_io.load());
    std::this_thread::sleep_for(80ms);
    CHECK_EQ(fired.load(), 1);

    // 取消后不再回调。
    std::atomic<int> cancelled_fired{0};
    auto cancelled = rt->after(0, 120ms, [&] {
        cancelled_fired.fetch_add(1, std::memory_order_release);
    });
    CHECK(cancelled.running());
    cancelled.cancel();
    cancelled.cancel();                // 幂等
    CHECK(!cancelled.running());
    std::this_thread::sleep_for(150ms);
    CHECK_EQ(cancelled_fired.load(), 0);

    // 释放句柄不取消定时器（句柄只是令牌）。
    std::atomic<int> dropped_fired{0};
    {
        auto dropped = rt->after(0, 30ms, [&] {
            dropped_fired.fetch_add(1, std::memory_order_release);
        });
        CHECK(dropped.running());
    }
    REQUIRE(wait_for([&] { return dropped_fired.load(std::memory_order_acquire) == 1; },
                     3000ms));

    // 参数非法返回无效句柄。
    CHECK(!rt->after(0, 0ms, [] {}).running());
    CHECK(!rt->after(0, 10ms, {}).running());

    // shutdown 后：已受理未触发的定时器不再回调；新定时请求返回无效句柄。
    std::atomic<int> after_shutdown_fired{0};
    auto pending = rt->after(0, 60ms, [&] {
        after_shutdown_fired.fetch_add(1, std::memory_order_release);
    });
    CHECK(pending.running());
    rt->shutdown();
    CHECK(!pending.running());
    CHECK(!rt->after(0, 10ms, [] {}).running());
    std::this_thread::sleep_for(150ms);
    CHECK_EQ(after_shutdown_fired.load(), 0);
    pending.cancel();                  // shutdown 后 cancel 仍安全
}

// ---------------------------------------------------------------------------
// 4. every：周期触发，回调内自取消后不再续拍
// ---------------------------------------------------------------------------
NETMECH_TEST(runtime_every_repeats_until_cancelled)
{
    auto rt = Runtime::create(options_with_threads(2));
    REQUIRE(rt != nullptr);

    std::atomic<int> ticks{0};
    std::atomic<bool> on_io{false};
    std::atomic<bool> armed{false};
    RuntimeTimer periodic;

    periodic = rt->every(1, 20ms, [&] {
        // armed 的 release/acquire 保证主线程对 periodic 的赋值先于这里的读取。
        if (!armed.load(std::memory_order_acquire)) {
            return;
        }
        on_io.store(rt->is_io_thread(), std::memory_order_release);
        const int n = ticks.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (n >= 3) {
            periodic.cancel();
        }
    });
    CHECK(periodic.running());
    armed.store(true, std::memory_order_release);

    REQUIRE(wait_for([&] { return ticks.load(std::memory_order_acquire) >= 3; }, 3000ms));
    CHECK(!periodic.running());
    std::this_thread::sleep_for(120ms);
    CHECK_EQ(ticks.load(), 3);
    CHECK(on_io.load());

    rt->shutdown();
}
