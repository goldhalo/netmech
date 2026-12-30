// ============================================================================
//  test_conn_write_close_race.cpp —— write 与 close 并发时的“受理 ⇒ 恰好一次回调”
//
//  背景：无 quota_mutex 的实验版本用 write_admitting 原子门收口 close/enqueue
//  竞态。若没有这道门，生产者可能在 do_close 摘完 inbox 之后才入队，导致
//  write() 已返回 true 但 on_write 永不回调（配额也永久占着）。
//
//  用例：多轮反复建立连接，每轮 4 个写线程持续 write()，另一线程在观测到
//  已有若干笔受理后立即 close()；结束后断言：
//    * 实际回调次数 == write() 返回 true 的次数；
//    * on_close 恰好一次；
//    * 关闭后继续 write() 全部返回 false，不产生回调。
// ============================================================================
#include <netmech/net.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include "test_framework.hpp"
#include "test_support.hpp"

using namespace netmech;
using namespace netmech_test;

namespace {

using namespace std::chrono_literals;

class RaceClient : public ConnHandler
{
public:
    bool on_open(std::shared_ptr<Conn> c) override
    {
        ep = std::move(c);
        opened.store(true, std::memory_order_release);
        return true;
    }

    void on_read(std::error_code, Buf, std::size_t) override {}

    void on_write(std::error_code ec, ConstBuf, std::size_t) override
    {
        callbacks.fetch_add(1, std::memory_order_relaxed);
        if (ec)
            errors.fetch_add(1, std::memory_order_relaxed);
    }

    void on_close() override
    {
        closes.fetch_add(1, std::memory_order_relaxed);
        ep.reset();
    }

    std::atomic<bool>    opened{false};
    std::atomic<int>     callbacks{0};
    std::atomic<int>     errors{0};
    std::atomic<int>     closes{0};
    std::shared_ptr<Conn> ep;
};

class RaceClientLink : public Linkable
{
public:
    std::shared_ptr<ConnHandler> on_linkup(Conn&) override
    {
        auto h = std::make_shared<RaceClient>();
        last.set(h);
        return h;
    }

    SyncSlot<RaceClient> last;
};

class SinkHandler : public ConnHandler
{
public:
    bool on_open(std::shared_ptr<Conn> c) override
    {
        ep = std::move(c);
        return start_read();
    }

    void on_read(std::error_code ec, Buf, std::size_t) override
    {
        if (!ec)
            (void)start_read();
    }

    void on_write(std::error_code, ConstBuf, std::size_t) override {}

    void on_close() override { ep.reset(); }

private:
    bool start_read()
    {
        return ep && ep->read({nullptr, rx.data(), rx.size()});
    }

    std::shared_ptr<Conn>  ep;
    std::array<std::uint8_t, 4096> rx{};
};

class SinkLink : public Linkable
{
public:
    std::shared_ptr<ConnHandler> on_accept(Conn&) override
    {
        return std::make_shared<SinkHandler>();
    }
};

} // namespace

NETMECH_TEST(write_close_race_accepted_writes_all_callback)
{
    auto mech = Mechanism::create();
    REQUIRE(mech != nullptr);

    auto srv = std::make_shared<SinkLink>();
    const Address listen_addr{"127.0.0.1", 0};
    REQUIRE(!mech->listen(listen_addr, srv, 4096));
    const auto bound = mech->local_address_of(listen_addr);
    REQUIRE(bound.has_value());

    constexpr int kRounds = 100;
    constexpr int kWriters = 4;
    long total_accepted = 0;

    for (int round = 0; round < kRounds; ++round)
    {
        auto cli = std::make_shared<RaceClientLink>();
        REQUIRE(!mech->connect(*bound, cli, 3000));
        REQUIRE(wait_for([&] { return cli->last.ready(); }, 3000ms));

        auto h = cli->last.get();
        REQUIRE(h != nullptr);
        REQUIRE(wait_for([&] { return h->opened.load(std::memory_order_acquire); }, 3000ms));

        std::shared_ptr<Conn> ep = h->ep;
        REQUIRE(ep != nullptr);

        std::atomic<int> accepted{0};
        std::atomic<int> rejected{0};
        std::atomic<bool> stop{false};

        std::vector<std::thread> writers;
        writers.reserve(kWriters);
        for (int w = 0; w < kWriters; ++w)
        {
            writers.emplace_back([&] {
                while (!stop.load(std::memory_order_acquire))
                {
                    auto owner = std::make_shared<std::array<std::uint8_t, 16>>();
                    owner->fill(static_cast<std::uint8_t>(round & 0xff));
                    if (ep->write({owner, owner->data(), owner->size()}))
                        accepted.fetch_add(1, std::memory_order_relaxed);
                    else
                        rejected.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }

        // 等写入流已经建立（有若干笔被受理）再关闭，使 close 与后续 write
        // 必然并发；不是“先关后写”的退化路径。
        std::thread closer([&] {
            auto deadline = std::chrono::steady_clock::now() + 3s;
            while (accepted.load(std::memory_order_relaxed) < 32 &&
                   std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::yield();
            }
            ep->close();
            stop.store(true, std::memory_order_release);
        });

        closer.join();
        for (auto& t : writers)
            t.join();

        const bool drained = wait_for(
            [&] {
                return h->callbacks.load(std::memory_order_relaxed) >=
                           accepted.load(std::memory_order_relaxed) &&
                       h->closes.load(std::memory_order_relaxed) >= 1;
            },
            5000ms);

        CHECK(drained);
        CHECK_EQ(h->callbacks.load(std::memory_order_relaxed),
                 accepted.load(std::memory_order_relaxed));
        CHECK(h->errors.load(std::memory_order_relaxed) <= h->callbacks.load(std::memory_order_relaxed));
        CHECK_EQ(h->closes.load(std::memory_order_relaxed), 1);

        // 关闭后的写必须都被明确拒绝，且不产生额外回调。
        auto owner = std::make_shared<std::array<std::uint8_t, 16>>();
        owner->fill(0xee);
        const int cb_before = h->callbacks.load(std::memory_order_relaxed);
        CHECK(!ep->write({owner, owner->data(), owner->size()}));
        std::this_thread::sleep_for(20ms);
        CHECK_EQ(h->callbacks.load(std::memory_order_relaxed), cb_before);

        total_accepted += accepted.load(std::memory_order_relaxed);
        cli->last.reset();
    }

    CHECK(total_accepted > 0);
    mech->close_all();
    (void)wait_for([&] { return mech->endpoint_count() == 0; }, 3000ms);
    mech.reset();
}
