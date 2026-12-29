// ============================================================================
//  test_conn_parts.cpp —— 散集写 / 受理结果 / 发送队列统计
//
//  覆盖：
//    * 一笔 write_parts() 的所有 part 按顺序发出，只回调一次；
//    * 一笔超过一个 batch 的散集写仍只回调一次（内部拆多次系统调用）；
//    * 单缓冲写与散集写混合时，受理顺序 = 字节顺序 = 回调顺序；
//    * 参数非法 / handler 未提供散集写能力时的明确拒绝；
//    * try_write* 的 buffer_full / link_closed / invalid_argument 归因；
//    * 队列快照的当前量、历史峰值、满队列拒绝次数。
// ============================================================================
#include <netmech/net.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "test_framework.hpp"
#include "test_support.hpp"

using namespace netmech;
using namespace netmech_test;
using namespace std::chrono_literals;

namespace {

/// 服务端：把收到的字节按顺序拼接。
class PartsCollector final : public ConnHandler {
public:
    bool on_open(std::shared_ptr<Conn> ep) override
    {
        m_ep = std::move(ep);
        return arm();
    }

    void on_read(std::error_code ec, Buf buf, std::size_t n) override
    {
        if (ec) {
            errors.fetch_add(1);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_data.append(static_cast<const char*>(buf.data), n);
        }
        received.fetch_add(n);
        arm();
    }

    void on_write(std::error_code, ConstBuf, std::size_t) override {}
    void on_close() override { m_ep.reset(); }

    bool arm()
    {
        return m_ep && m_ep->read({nullptr, m_rx.data(), m_rx.size()});
    }

    std::string data() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_data;
    }

    std::atomic<std::size_t> received{0};
    std::atomic<int>         errors{0};

private:
    std::shared_ptr<Conn>         m_ep;
    std::array<std::uint8_t, 256> m_rx{};
    mutable std::mutex            m_mutex;
    std::string                   m_data;
};

class PartsServer final : public Linkable {
public:
    std::shared_ptr<ConnHandler> on_accept(Conn&) override
    {
        auto h = std::make_shared<PartsCollector>();
        last.set(h);
        return h;
    }
    SyncSlot<PartsCollector> last;
};

/// 客户端：同时实现单缓冲回调与散集回调，并记录它们发生的顺序。
class PartsClient : public ConnHandler, public WritePartsHandler {
public:
    struct Callback {
        bool        scatter = false;
        std::size_t n = 0;
        std::size_t count = 0;
        bool        has_error = false;
        std::vector<std::pair<const void*, std::size_t>> parts;
    };

    WritePartsHandler* write_parts_handler() noexcept override { return this; }

    bool on_open(std::shared_ptr<Conn> ep) override
    {
        m_ep = std::move(ep);
        ep_slot.set(m_ep);
        return arm();
    }

    void on_read(std::error_code ec, Buf, std::size_t) override
    {
        if (!ec) {
            arm();
        }
    }

    void on_write(std::error_code ec, ConstBuf buf, std::size_t n) override
    {
        Callback cb;
        cb.scatter = false;
        cb.n = n;
        cb.count = 1;
        cb.has_error = static_cast<bool>(ec);
        cb.parts.emplace_back(buf.data, buf.size);
        record(std::move(cb));
        single_callbacks.fetch_add(1);
        if (ec) {
            callback_errors.fetch_add(1);
        }
    }

    void on_write_parts(std::error_code ec, WriteView view, std::size_t n) override
    {
        Callback cb;
        cb.scatter = true;
        cb.n = n;
        cb.count = view.count;
        cb.has_error = static_cast<bool>(ec);
        cb.parts.reserve(view.count);
        for (std::size_t i = 0; i < view.count; ++i) {
            cb.parts.emplace_back(view.parts[i].data, view.parts[i].size);
        }
        record(std::move(cb));
        parts_callbacks.fetch_add(1);
        if (ec) {
            callback_errors.fetch_add(1);
        }
    }

    void on_close() override { m_ep.reset(); }

    bool ready() const { return ep_slot.ready(); }
    std::shared_ptr<Conn> ep() const { return ep_slot.get(); }

    std::vector<Callback> callbacks() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_callbacks;
    }

    std::atomic<int> single_callbacks{0};
    std::atomic<int> parts_callbacks{0};
    std::atomic<int> callback_errors{0};

protected:
    bool arm()
    {
        return m_ep && m_ep->read({nullptr, m_rx.data(), m_rx.size()});
    }

    void record(Callback cb)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_callbacks.push_back(std::move(cb));
    }

    std::shared_ptr<Conn>         m_ep;
    SyncSlot<Conn>                ep_slot;
    std::array<std::uint8_t, 256> m_rx{};
    mutable std::mutex            m_mutex;
    std::vector<Callback>         m_callbacks;
};

class PartsClientLink final : public Linkable {
public:
    std::shared_ptr<ConnHandler> on_linkup(Conn&) override
    {
        auto h = std::make_shared<PartsClient>();
        last.set(h);
        return h;
    }
    SyncSlot<PartsClient> last;
};

/// 不接受散集写的 handler：用于验证能力缺失时的明确拒绝。
class NoPartsClient final : public ConnHandler {
public:
    bool on_open(std::shared_ptr<Conn> ep) override
    {
        m_ep = std::move(ep);
        ep_slot.set(m_ep);
        return arm();
    }

    void on_read(std::error_code ec, Buf, std::size_t) override
    {
        if (!ec) {
            arm();
        }
    }

    void on_write(std::error_code, ConstBuf, std::size_t) override
    {
        write_callbacks.fetch_add(1);
    }

    void on_close() override { m_ep.reset(); }

    bool arm()
    {
        return m_ep && m_ep->read({nullptr, m_rx.data(), m_rx.size()});
    }

    SyncSlot<Conn> ep_slot;
    std::atomic<int> write_callbacks{0};

private:
    std::shared_ptr<Conn>         m_ep;
    std::array<std::uint8_t, 256> m_rx{};
};

class NoPartsClientLink final : public Linkable {
public:
    std::shared_ptr<ConnHandler> on_linkup(Conn&) override
    {
        auto h = std::make_shared<NoPartsClient>();
        last.set(h);
        return h;
    }
    SyncSlot<NoPartsClient> last;
};

/// 在 on_open 里把队列灌满，检查受理结果与快照。
class QueueFullClient final : public PartsClient {
public:
    bool on_open(std::shared_ptr<Conn> ep) override
    {
        const bool ok = PartsClient::on_open(ep);

        std::memset(m_frame.data(), 'Q', m_frame.size());
        ConstBuf buf{nullptr, m_frame.data(), m_frame.size()};

        first_error = ep->try_write(buf);
        second_error = ep->try_write(buf);
        legacy_write_ok = ep->write(buf);
        stats_in_open = ep->write_queue_stats();
        setup_done.store(true, std::memory_order_release);
        return ok;
    }

    std::array<std::uint8_t, 64> m_frame{};
    std::error_code first_error;
    std::error_code second_error;
    bool legacy_write_ok = true;
    WriteQueueStats stats_in_open;
    std::atomic<bool> setup_done{false};
};

class QueueFullClientLink final : public Linkable {
public:
    std::shared_ptr<ConnHandler> on_linkup(Conn&) override
    {
        auto h = std::make_shared<QueueFullClient>();
        last.set(h);
        return h;
    }
    SyncSlot<QueueFullClient> last;
};

std::shared_ptr<Mechanism> make_mech()
{
    return Mechanism::create();
}

} // namespace

// ---------------------------------------------------------------------------
// 1. 一笔散集写：所有 part 按顺序发出，只回调一次
// ---------------------------------------------------------------------------
NETMECH_TEST(write_parts_sends_all_parts_with_single_completion)
{
    auto mech = make_mech();
    REQUIRE(mech != nullptr);

    auto srv = std::make_shared<PartsServer>();
    const Address listen_addr{"127.0.0.1", 0};
    REQUIRE(!mech->listen(listen_addr, srv, 8));
    const auto bound = mech->listening_address(listen_addr);
    REQUIRE(bound.has_value());

    auto cli = std::make_shared<PartsClientLink>();
    REQUIRE(!mech->connect(*bound, cli, 3000));
    REQUIRE(wait_for([&] { return cli->last.ready() && srv->last.ready(); }, 3000ms));

    auto ep = cli->last.get()->ep();
    REQUIRE(ep != nullptr);
    REQUIRE(wait_for([&] { return srv->last.get()->errors.load() == 0 &&
                                 srv->last.get()->received.load() == 0; }, 1000ms));

    std::string title = "HEADER-TOKEN";
    std::string body(777, 'b');
    std::string trailer = "TAIL";
    std::vector<std::string> chunks;
    chunks.push_back(title);
    chunks.push_back(std::string(13, 'x'));
    chunks.push_back(body);
    chunks.push_back(std::string(1, 'z'));
    chunks.push_back(trailer);

    std::vector<ConstBuf> parts;
    parts.reserve(chunks.size());
    std::size_t total = 0;
    for (const std::string& chunk : chunks) {
        parts.push_back(ConstBuf{nullptr, chunk.data(), chunk.size()});
        total += chunk.size();
    }

    const auto ec = ep->try_write_parts(parts.data(), parts.size());
    CHECK(!ec);

    REQUIRE(wait_for([&] {
        return cli->last.get()->parts_callbacks.load() == 1 &&
               srv->last.get()->received.load() == total;
    }, 5000ms));

    CHECK_EQ(cli->last.get()->parts_callbacks.load(), 1);
    CHECK_EQ(cli->last.get()->single_callbacks.load(), 0);
    CHECK_EQ(cli->last.get()->callback_errors.load(), 0);

    const auto callbacks = cli->last.get()->callbacks();
    REQUIRE(callbacks.size() == 1u);
    CHECK(callbacks[0].scatter);
    CHECK_EQ(callbacks[0].n, total);
    CHECK_EQ(callbacks[0].count, parts.size());
    CHECK(!callbacks[0].has_error);
    REQUIRE(callbacks[0].parts.size() == parts.size());
    for (std::size_t i = 0; i < parts.size(); ++i) {
        CHECK_EQ(callbacks[0].parts[i].first, parts[i].data);
        CHECK_EQ(callbacks[0].parts[i].second, parts[i].size);
    }

    const std::string expected = title + chunks[1] + body + chunks[3] + trailer;
    CHECK(srv->last.get()->data() == expected);

    CHECK_EQ(ep->write_requests(), 1u);
    CHECK_GE(ep->write_batches(), 1u);

    const auto stats = ep->write_queue_stats();
    CHECK_EQ(stats.queued_requests, 0u);
    CHECK_EQ(stats.queued_bytes, 0u);
    CHECK_EQ(stats.peak_requests, 1u);
    CHECK_EQ(stats.peak_bytes, static_cast<std::uint64_t>(total));
    CHECK_EQ(stats.queue_full_rejections, 0u);

    mech->close_all();
    mech.reset();
}

// ---------------------------------------------------------------------------
// 2. 一笔散集写跨多个 batch（>16 个缓冲段）：仍只在整笔完成后回调一次
// ---------------------------------------------------------------------------
NETMECH_TEST(write_parts_across_batches_completes_once)
{
    auto mech = make_mech();
    REQUIRE(mech != nullptr);

    auto srv = std::make_shared<PartsServer>();
    const Address listen_addr{"127.0.0.1", 0};
    REQUIRE(!mech->listen(listen_addr, srv, 8));
    const auto bound = mech->listening_address(listen_addr);
    REQUIRE(bound.has_value());

    auto cli = std::make_shared<PartsClientLink>();
    REQUIRE(!mech->connect(*bound, cli, 3000));
    REQUIRE(wait_for([&] { return cli->last.ready() && srv->last.ready(); }, 3000ms));
    auto ep = cli->last.get()->ep();
    REQUIRE(ep != nullptr);

    // 80 个段，每段 64B：buffer sequence 上限只有 16 段/批，因此至少拆成 5 批。
    constexpr std::size_t kParts = 80;
    constexpr std::size_t kPartSize = 64;
    std::vector<std::array<std::uint8_t, kPartSize>> blocks(kParts);
    std::vector<ConstBuf> parts;
    parts.reserve(kParts);
    for (std::size_t i = 0; i < kParts; ++i) {
        for (std::size_t j = 0; j < kPartSize; ++j) {
            blocks[i][j] = static_cast<std::uint8_t>((i + j) & 0x7f);
        }
        parts.push_back(ConstBuf{nullptr, blocks[i].data(), kPartSize});
    }

    const auto ec = ep->try_write_parts(parts.data(), parts.size());
    CHECK(!ec);

    const std::size_t total = kParts * kPartSize;
    REQUIRE(wait_for([&] {
        return cli->last.get()->parts_callbacks.load() == 1 &&
               srv->last.get()->received.load() == total;
    }, 5000ms));

    CHECK_EQ(cli->last.get()->parts_callbacks.load(), 1);
    CHECK_EQ(cli->last.get()->single_callbacks.load(), 0);
    CHECK_EQ(cli->last.get()->callback_errors.load(), 0);
    // 一整笔请求跨多个底层 batch，但只允许一次完成回调。
    CHECK_GE(ep->write_batches(), 2u);
    CHECK_EQ(ep->write_requests(), 1u);

    const auto cb = cli->last.get()->callbacks();
    REQUIRE(cb.size() == 1u);
    CHECK_EQ(cb[0].n, total);
    CHECK_EQ(cb[0].count, kParts);

    std::vector<std::uint8_t> expected;
    expected.reserve(total);
    for (const auto& block : blocks) {
        expected.insert(expected.end(), block.begin(), block.end());
    }
    const std::string got = srv->last.get()->data();
    REQUIRE(got.size() == expected.size());
    CHECK(std::memcmp(got.data(), expected.data(), expected.size()) == 0);

    mech->close_all();
    mech.reset();
}

// ---------------------------------------------------------------------------
// 3. 单缓冲与散集混合：受理顺序 = 字节顺序 = 完成回调顺序
// ---------------------------------------------------------------------------
NETMECH_TEST(mixed_single_and_parts_writes_keep_fifo_order)
{
    auto mech = make_mech();
    REQUIRE(mech != nullptr);

    auto srv = std::make_shared<PartsServer>();
    const Address listen_addr{"127.0.0.1", 0};
    REQUIRE(!mech->listen(listen_addr, srv, 8));
    const auto bound = mech->listening_address(listen_addr);
    REQUIRE(bound.has_value());

    auto cli = std::make_shared<PartsClientLink>();
    REQUIRE(!mech->connect(*bound, cli, 3000));
    REQUIRE(wait_for([&] { return cli->last.ready() && srv->last.ready(); }, 3000ms));
    auto ep = cli->last.get()->ep();
    REQUIRE(ep != nullptr);

    std::string s1 = "S1:";
    std::string p1 = "P1:";
    std::string p2 = "P2:";
    std::string s3 = "S3";
    ConstBuf pparts[2] = {
        ConstBuf{nullptr, p1.data(), p1.size()},
        ConstBuf{nullptr, p2.data(), p2.size()},
    };

    CHECK(!ep->try_write(ConstBuf{nullptr, s1.data(), s1.size()}));
    CHECK(!ep->try_write_parts(pparts, 2));
    CHECK(!ep->try_write(ConstBuf{nullptr, s3.data(), s3.size()}));

    const std::size_t total = s1.size() + p1.size() + p2.size() + s3.size();
    REQUIRE(wait_for([&] {
        return cli->last.get()->single_callbacks.load() == 2 &&
               cli->last.get()->parts_callbacks.load() == 1 &&
               srv->last.get()->received.load() == total;
    }, 5000ms));

    CHECK(srv->last.get()->data() == (s1 + p1 + p2 + s3));

    const auto cbs = cli->last.get()->callbacks();
    REQUIRE(cbs.size() == 3u);
    CHECK(!cbs[0].scatter);
    CHECK(cbs[1].scatter);
    CHECK(!cbs[2].scatter);
    CHECK_EQ(cbs[0].n, s1.size());
    CHECK_EQ(cbs[1].n, p1.size() + p2.size());
    CHECK_EQ(cbs[2].n, s3.size());
    CHECK_EQ(ep->write_requests(), 3u);

    mech->close_all();
    mech.reset();
}

// ---------------------------------------------------------------------------
// 4. 参数非法 / 非零字节 part 允许零长度 / 有效请求不受影响
// ---------------------------------------------------------------------------
NETMECH_TEST(write_parts_validates_arguments)
{
    auto mech = make_mech();
    REQUIRE(mech != nullptr);

    auto srv = std::make_shared<PartsServer>();
    const Address listen_addr{"127.0.0.1", 0};
    REQUIRE(!mech->listen(listen_addr, srv, 8));
    const auto bound = mech->listening_address(listen_addr);
    REQUIRE(bound.has_value());

    auto cli = std::make_shared<PartsClientLink>();
    REQUIRE(!mech->connect(*bound, cli, 3000));
    REQUIRE(wait_for([&] { return cli->last.ready() && srv->last.ready(); }, 3000ms));
    auto ep = cli->last.get()->ep();
    REQUIRE(ep != nullptr);

    CHECK_EQ(ep->try_write_parts(nullptr, 1), NetErrc::invalid_argument);
    CHECK_EQ(ep->try_write_parts(nullptr, 0), NetErrc::invalid_argument);

    ConstBuf zero_only{nullptr, nullptr, 0};
    CHECK_EQ(ep->try_write_parts(&zero_only, 1), NetErrc::invalid_argument);

    std::uint8_t byte = 0;
    ConstBuf bad_null{nullptr, nullptr, 5};
    CHECK_EQ(ep->try_write_parts(&bad_null, 1), NetErrc::invalid_argument);

    ConstBuf list[2] = {
        ConstBuf{nullptr, nullptr, 3},
        ConstBuf{nullptr, &byte, 1},
    };
    CHECK_EQ(ep->try_write_parts(list, 2), NetErrc::invalid_argument);

    CHECK_EQ(ep->try_write(ConstBuf{}), NetErrc::invalid_argument);
    CHECK_EQ(ep->try_write(ConstBuf{nullptr, nullptr, 1}), NetErrc::invalid_argument);
    CHECK_EQ(cli->last.get()->parts_callbacks.load(), 0);

    // 零长度 part 允许存在（但整笔总字节必须 > 0）；它会被原样带回回调。
    ConstBuf with_zero[3] = {
        ConstBuf{nullptr, nullptr, 0},
        ConstBuf{nullptr, &byte, 1},
        ConstBuf{nullptr, nullptr, 0},
    };
    CHECK(!ep->try_write_parts(with_zero, 3));
    REQUIRE(wait_for([&] {
        return cli->last.get()->parts_callbacks.load() == 1 &&
               srv->last.get()->received.load() == 1;
    }, 3000ms));
    CHECK_EQ(cli->last.get()->callback_errors.load(), 0);
    const auto cbs = cli->last.get()->callbacks();
    REQUIRE(cbs.size() == 1u);
    CHECK_EQ(cbs[0].count, 3u);
    CHECK_EQ(cbs[0].n, 1u);

    mech->close_all();
    mech.reset();
}

// ---------------------------------------------------------------------------
// 5. handler 未实现 WritePartsHandler：try_write_parts 明确返回 invalid_argument
// ---------------------------------------------------------------------------
NETMECH_TEST(write_parts_requires_handler_capability)
{
    auto mech = make_mech();
    REQUIRE(mech != nullptr);

    auto srv = std::make_shared<PartsServer>();
    const Address listen_addr{"127.0.0.1", 0};
    REQUIRE(!mech->listen(listen_addr, srv, 8));
    const auto bound = mech->listening_address(listen_addr);
    REQUIRE(bound.has_value());

    auto cli = std::make_shared<NoPartsClientLink>();
    REQUIRE(!mech->connect(*bound, cli, 3000));
    REQUIRE(wait_for([&] { return cli->last.ready() && srv->last.ready(); }, 3000ms));
    auto c = cli->last.get();
    auto ep = c->ep_slot.get();
    REQUIRE(ep != nullptr);

    std::uint8_t byte = 0x41;
    ConstBuf part{nullptr, &byte, 1};
    const auto ec = ep->try_write_parts(&part, 1);
    CHECK_EQ(ec, NetErrc::invalid_argument);
    CHECK(!ep->write_parts(&part, 1));

    REQUIRE(wait_for([&] { return srv->last.get()->received.load() == 0; }, 100ms));
    CHECK_EQ(c->write_callbacks.load(), 0);
    CHECK_EQ(ep->write_queue_stats().queued_requests, 0u);

    mech->close_all();
    mech.reset();
}

// ---------------------------------------------------------------------------
// 6. 关闭后写：try_write / try_write_parts 返回 link_closed，不产生回调
// ---------------------------------------------------------------------------
NETMECH_TEST(try_write_reports_link_closed_after_close)
{
    auto mech = make_mech();
    REQUIRE(mech != nullptr);

    auto srv = std::make_shared<PartsServer>();
    const Address listen_addr{"127.0.0.1", 0};
    REQUIRE(!mech->listen(listen_addr, srv, 8));
    const auto bound = mech->listening_address(listen_addr);
    REQUIRE(bound.has_value());

    auto cli = std::make_shared<PartsClientLink>();
    REQUIRE(!mech->connect(*bound, cli, 3000));
    REQUIRE(wait_for([&] { return cli->last.ready() && srv->last.ready(); }, 3000ms));
    auto ep = cli->last.get()->ep();
    REQUIRE(ep != nullptr);

    std::uint8_t byte = 0x42;
    ConstBuf part{nullptr, &byte, 1};

    ep->close();
    CHECK_EQ(ep->try_write(part), NetErrc::link_closed);
    CHECK_EQ(ep->try_write_parts(&part, 1), NetErrc::link_closed);
    CHECK(!ep->write(part));
    CHECK(!ep->write_parts(&part, 1));
    CHECK_EQ(cli->last.get()->parts_callbacks.load(), 0);
    CHECK_EQ(cli->last.get()->single_callbacks.load(), 0);

    CHECK_EQ(mech->try_write(999999999u, part), NetErrc::not_connected);
    CHECK_EQ(mech->try_write_parts(999999999u, &part, 1), NetErrc::not_connected);

    mech->close_all();
    mech.reset();
}

// ---------------------------------------------------------------------------
// 7. 队列满：返回 buffer_full、不断链；快照给出当前量 / 峰值 / 拒绝数
// ---------------------------------------------------------------------------
NETMECH_TEST(try_write_reports_queue_full_and_stats)
{
    // 限额只来自 Mechanism::Config（不手工 set_send_queue_limit）：验证
    // Config::send_queue_count / send_queue_bytes 真正下发到了每条 Conn。
    Mechanism::Config cfg;
    cfg.send_queue_count = 1;
    cfg.send_queue_bytes = 1024;
    auto mech = Mechanism::create(cfg);
    REQUIRE(mech != nullptr);

    auto srv = std::make_shared<PartsServer>();
    const Address listen_addr{"127.0.0.1", 0};
    REQUIRE(!mech->listen(listen_addr, srv, 8));
    const auto bound = mech->listening_address(listen_addr);
    REQUIRE(bound.has_value());

    auto cli = std::make_shared<QueueFullClientLink>();
    REQUIRE(!mech->connect(*bound, cli, 3000));
    REQUIRE(wait_for([&] { return cli->last.ready() && srv->last.ready(); }, 3000ms));

    auto c = cli->last.get();
    REQUIRE(wait_for([&] { return c->setup_done.load(std::memory_order_acquire); }, 3000ms));
    auto ep = c->ep();
    REQUIRE(ep != nullptr);

    CHECK(!c->first_error);
    CHECK_EQ(c->second_error, NetErrc::buffer_full);
    CHECK(!c->legacy_write_ok);
    CHECK_EQ(c->stats_in_open.queued_requests, 1u);
    CHECK_EQ(c->stats_in_open.queued_bytes, 64u);
    CHECK_EQ(c->stats_in_open.peak_requests, 1u);
    CHECK_EQ(c->stats_in_open.peak_bytes, 64u);
    // try_write 一次 + legacy write 一次，均因队列满被拒。
    CHECK_EQ(c->stats_in_open.queue_full_rejections, 2u);

    REQUIRE(wait_for([&] {
        return c->single_callbacks.load() == 1 &&
               srv->last.get()->received.load() == 64;
    }, 5000ms));
    CHECK_EQ(c->callback_errors.load(), 0);

    const auto stats = ep->write_queue_stats();
    CHECK_EQ(stats.queued_requests, 0u);
    CHECK_EQ(stats.queued_bytes, 0u);
    CHECK_EQ(stats.peak_requests, 1u);
    CHECK_EQ(stats.peak_bytes, 64u);
    CHECK_EQ(stats.queue_full_rejections, 2u);
    CHECK_EQ(ep->write_requests(), 1u);

    // 队列清空后连接仍可用：再写一笔应成功。
    std::string more = "after-full";
    CHECK(!ep->try_write(ConstBuf{nullptr, more.data(), more.size()}));
    REQUIRE(wait_for([&] {
        return c->single_callbacks.load() == 2 &&
               srv->last.get()->received.load() == 64 + more.size();
    }, 3000ms));
    CHECK_EQ(ep->write_queue_stats().queued_requests, 0u);

    mech->close_all();
    mech.reset();
}

// ---------------------------------------------------------------------------
// 8. 在 on_open 中提交散集写后立即关闭：错误回调原样归还所有 part，且在 on_close 前
// ---------------------------------------------------------------------------
namespace {

class CloseAfterPartsClient final : public ConnHandler, public WritePartsHandler {
public:
    WritePartsHandler* write_parts_handler() noexcept override { return this; }

    bool on_open(std::shared_ptr<Conn> ep) override
    {
        m_ep = std::move(ep);
        ep_slot.set(m_ep);

        for (std::size_t i = 0; i < 2; ++i) {
            std::memset(m_parts_data[i].data(), static_cast<int>('A' + i),
                        m_parts_data[i].size());
            m_parts[i] = ConstBuf{nullptr, m_parts_data[i].data(),
                                   m_parts_data[i].size()};
        }
        write_accepted = m_ep->write_parts(m_parts, 2);
        m_ep->close();
        return true;
    }

    void on_read(std::error_code, Buf, std::size_t) override {}
    void on_write(std::error_code, ConstBuf, std::size_t) override {}

    void on_write_parts(std::error_code ec, WriteView view, std::size_t n) override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        write_ec = ec;
        write_n = n;
        write_count = view.count;
        write_ptrs.clear();
        for (std::size_t i = 0; i < view.count; ++i) {
            write_ptrs.emplace_back(view.parts[i].data, view.parts[i].size);
        }
        // 关闭竞态下：请求已归还，队列快照不应再把它算作“未完成”，且它仍
        // 应有资格计入已受理写请求数 / on_write_parts 调用次数。
        callback_stats = m_ep->write_queue_stats();
        callback_write_requests = m_ep->write_requests();
        write_done.store(true, std::memory_order_release);
    }

    void on_close() override
    {
        close_after_write.store(write_done.load(std::memory_order_acquire),
                                std::memory_order_release);
        m_ep.reset();
    }

    bool write_accepted = false;
    std::atomic<bool> write_done{false};
    std::atomic<bool> close_after_write{false};
    std::error_code write_ec;
    std::size_t write_n = 0;
    std::size_t write_count = 0;
    WriteQueueStats callback_stats;
    std::uint64_t callback_write_requests = 0;
    std::vector<std::pair<const void*, std::size_t>> write_ptrs;
    SyncSlot<Conn> ep_slot;

private:
    std::shared_ptr<Conn>        m_ep;
    std::array<std::uint8_t, 8>  m_parts_data[2]{};
    ConstBuf                     m_parts[2]{};
    mutable std::mutex           m_mutex;
};

class CloseAfterPartsClientLink final : public Linkable {
public:
    std::shared_ptr<ConnHandler> on_linkup(Conn&) override
    {
        auto h = std::make_shared<CloseAfterPartsClient>();
        last.set(h);
        return h;
    }
    SyncSlot<CloseAfterPartsClient> last;
};

} // namespace

NETMECH_TEST(write_parts_close_returns_all_parts_before_on_close)
{
    auto mech = make_mech();
    REQUIRE(mech != nullptr);

    auto srv = std::make_shared<PartsServer>();
    const Address listen_addr{"127.0.0.1", 0};
    REQUIRE(!mech->listen(listen_addr, srv, 8));
    const auto bound = mech->listening_address(listen_addr);
    REQUIRE(bound.has_value());

    auto cli = std::make_shared<CloseAfterPartsClientLink>();
    REQUIRE(!mech->connect(*bound, cli, 3000));
    REQUIRE(wait_for([&] { return cli->last.ready(); }, 3000ms));
    auto c = cli->last.get();
    REQUIRE(wait_for([&] { return c->write_done.load(std::memory_order_acquire); }, 3000ms));
    REQUIRE(wait_for([&] { return c->close_after_write.load(std::memory_order_acquire); }, 3000ms));

    CHECK(c->write_accepted);
    CHECK(c->write_done.load());
    CHECK(c->close_after_write.load());
    CHECK(static_cast<bool>(c->write_ec));
    CHECK_EQ(c->write_count, 2u);
    CHECK_EQ(c->write_ptrs.size(), 2u);
    if (c->write_ptrs.size() == 2u) {
        CHECK(c->write_ptrs[0].first != nullptr);
        CHECK(c->write_ptrs[1].first != nullptr);
        CHECK(c->write_ptrs[0].first != c->write_ptrs[1].first);
        CHECK_EQ(c->write_ptrs[0].second, 8u);
        CHECK_EQ(c->write_ptrs[1].second, 8u);
    }
    CHECK_EQ(c->write_n, 0u);
    CHECK_EQ(c->callback_stats.queued_requests, 0u);
    CHECK_EQ(c->callback_stats.queued_bytes, 0u);
    CHECK_EQ(c->callback_stats.peak_requests, 1u);
    CHECK_EQ(c->callback_stats.peak_bytes, 16u);
    CHECK_EQ(c->callback_stats.queue_full_rejections, 0u);
    CHECK_EQ(c->callback_write_requests, 1u);

    mech->close_all();
    mech.reset();
}

// ---------------------------------------------------------------------------
// 9. on_open 返回 false：on_close 不调用，但已受理的散集写仍须以错误回调一次
// ---------------------------------------------------------------------------
namespace {

class RejectAfterPartsClient final : public ConnHandler, public WritePartsHandler {
public:
    WritePartsHandler* write_parts_handler() noexcept override { return this; }

    bool on_open(std::shared_ptr<Conn> ep) override
    {
        m_ep = std::move(ep);
        for (std::size_t i = 0; i < 2; ++i) {
            std::memset(m_data[i].data(), static_cast<int>('x' + i), m_data[i].size());
            m_parts[i] = ConstBuf{nullptr, m_data[i].data(), m_data[i].size()};
        }
        write_accepted = m_ep->write_parts(m_parts, 2);
        return false;   // 接管失败：不产生 on_close
    }

    void on_read(std::error_code, Buf, std::size_t) override {}
    void on_write(std::error_code, ConstBuf, std::size_t) override {}

    void on_write_parts(std::error_code ec, WriteView view, std::size_t n) override
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_error = ec;
            m_count = view.count;
            m_n = n;
        }
        write_done.store(true, std::memory_order_release);
    }

    void on_close() override
    {
        close_called.store(true, std::memory_order_release);
        m_ep.reset();
    }

    std::error_code error() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_error;
    }
    std::size_t count() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_count;
    }
    std::size_t n() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_n;
    }

    bool write_accepted = false;
    std::atomic<bool> write_done{false};
    std::atomic<bool> close_called{false};

private:
    std::shared_ptr<Conn>        m_ep;
    std::array<std::uint8_t, 8>  m_data[2]{};
    ConstBuf                     m_parts[2]{};
    mutable std::mutex           m_mutex;
    std::error_code              m_error;
    std::size_t                  m_count = 0;
    std::size_t                  m_n = 0;
};

class RejectAfterPartsClientLink final : public Linkable {
public:
    std::shared_ptr<ConnHandler> on_linkup(Conn&) override
    {
        auto h = std::make_shared<RejectAfterPartsClient>();
        last.set(h);
        return h;
    }
    SyncSlot<RejectAfterPartsClient> last;
};

} // namespace

NETMECH_TEST(write_parts_on_open_false_still_returns_error_once_without_on_close)
{
    auto mech = make_mech();
    REQUIRE(mech != nullptr);

    auto srv = std::make_shared<PartsServer>();
    const Address listen_addr{"127.0.0.1", 0};
    REQUIRE(!mech->listen(listen_addr, srv, 8));
    const auto bound = mech->listening_address(listen_addr);
    REQUIRE(bound.has_value());

    auto cli = std::make_shared<RejectAfterPartsClientLink>();
    REQUIRE(!mech->connect(*bound, cli, 3000));
    REQUIRE(wait_for([&] { return cli->last.ready(); }, 3000ms));

    auto c = cli->last.get();
    REQUIRE(wait_for([&] { return c->write_done.load(std::memory_order_acquire); },
                     3000ms));
    wait_for([&] { return srv->last.ready(); }, 1000ms);
    std::this_thread::sleep_for(30ms);   // 负断言观察窗：on_close 不应出现

    CHECK(c->write_accepted);
    CHECK(static_cast<bool>(c->error()));
    CHECK_EQ(c->count(), 2u);
    CHECK_EQ(c->n(), 0u);
    CHECK(!c->close_called.load(std::memory_order_acquire));

    mech->close_all();
    mech.reset();
}
