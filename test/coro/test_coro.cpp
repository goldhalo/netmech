// ============================================================================
//  test_coro.cpp —— C++20 协程适配层（netmech/coro.hpp）回归
//
//  只验证「适配层契约」本身：
//    · echo 往返（read/write 顺序、分片读取、协程局部 buffer 存活）；
//    · body 返回 => 自动关连接；对端读到错误并在协程里正常退出；
//    · body 抛异常 => on_exception 收到，不 terminate，连接关闭；
//    · 客户端连接失败 => on_fail 收到；
//    · 多条连接各自独立协程。
//  不在这里测性能 —— 性能对比见 bench/coro/bench_coro.cpp。
// ============================================================================
#include <netmech/coro.hpp>
#include <netmech/net.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "test_framework.hpp"

using namespace netmech;
using namespace netmech::coro;
using namespace netmech_test;
using namespace std::chrono_literals;

namespace {

bool wait_until(const std::function<bool()>& pred, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(2ms);
    }
    return pred();
}

// ---------------------------------------------------------------------------
// 1. echo 往返：分片读 + 多消息 + 协程局部 buffer 跨 co_await 存活
// ---------------------------------------------------------------------------
NETMECH_TEST(coro_echo_roundtrip)
{
    auto mech = Mechanism::create();
    REQUIRE(mech != nullptr);

    struct State {
        std::atomic<int> errors{0};
        std::atomic<int> bytes{0};
        std::atomic<int> client_done{0};
        std::atomic<int> server_done{0};
    };
    auto st = std::make_shared<State>();

    auto server_body = [st](CoroConn& c) -> task<> {
        std::array<std::uint8_t, 64> buf{};
        for (;;) {
            auto r = co_await c.read({nullptr, buf.data(), buf.size()});
            if (r.ec) {
                break;
            }
            std::size_t off = 0;
            while (off < r.n) {
                auto w = co_await c.write({nullptr, buf.data() + off, r.n - off});
                if (w.ec) {
                    st->errors.fetch_add(1);
                    co_return;
                }
                off += w.n;
            }
            st->bytes.fetch_add(static_cast<int>(r.n));
        }
        st->server_done.store(1);
        co_return;
    };

    const std::string msgs[] = {"hello", std::string(200, 'x'), "tail"};
    const int expect_bytes = 5 + 200 + 4;

    auto client_body = [st, &msgs](CoroConn& c) -> task<> {
        std::array<std::uint8_t, 64> rbuf{};
        for (const auto& m : msgs) {
            auto w = co_await c.write({nullptr, m.data(), m.size()});
            if (w.ec) {
                st->errors.fetch_add(1);
                break;
            }
            std::size_t got = 0;
            while (got < m.size()) {
                auto r = co_await c.read({nullptr, rbuf.data(), rbuf.size()});
                if (r.ec) {
                    st->errors.fetch_add(1);
                    break;
                }
                for (std::size_t i = 0; i < r.n && got + i < m.size(); ++i) {
                    if (rbuf[i] != static_cast<std::uint8_t>(m[got + i])) {
                        st->errors.fetch_add(1);
                    }
                }
                got += r.n;
            }
            if (got != m.size()) {
                break;
            }
        }
        st->client_done.store(1);
        co_return;
    };

    auto server = std::make_shared<CoroLinkable>(server_body);
    auto client = std::make_shared<CoroLinkable>(client_body);

    const Address wild("127.0.0.1", 0);
    REQUIRE(!mech->listen(wild, std::weak_ptr<Linkable>(server)));
    const auto bound = mech->local_address_of(wild);
    REQUIRE(bound.has_value());

    REQUIRE(!mech->connect(*bound, std::weak_ptr<Linkable>(client), 3000));

    REQUIRE(wait_until([&] { return st->client_done.load() != 0; }, 3000ms));
    CHECK_EQ(st->errors.load(), 0);
    CHECK_EQ(st->bytes.load(), expect_bytes);

    // 客户端 body 返回 → 自动关连接；服务端读到 EOF → 退出。
    REQUIRE(wait_until([&] { return st->server_done.load() != 0; }, 3000ms));
    CHECK_EQ(st->errors.load(), 0);

    mech->unlisten(wild);
    mech->close_all();
}

// ---------------------------------------------------------------------------
// 2. body 立即返回 => 连接被自动关闭；对端读到非空错误而不是挂死
// ---------------------------------------------------------------------------
NETMECH_TEST(coro_body_return_closes_connection)
{
    auto mech = Mechanism::create();
    REQUIRE(mech != nullptr);

    struct State {
        std::atomic<int>      client_done{0};
        std::atomic<int>      read_ec{0};
        std::atomic<int>      server_done{0};
    };
    auto st = std::make_shared<State>();

    auto server_body = [st](CoroConn&) -> task<> {
        st->server_done.store(1);
        co_return;   // 没有 read/write：on_open 里跑完 → after_resume 关连接
    };

    auto client_body = [st](CoroConn& c) -> task<> {
        std::array<std::uint8_t, 16> buf{};
        auto r = co_await c.read({nullptr, buf.data(), buf.size()});
        st->read_ec.store(r.ec ? 1 : 0);
        st->client_done.store(1);
        co_return;
    };

    auto server = std::make_shared<CoroLinkable>(server_body);
    auto client = std::make_shared<CoroLinkable>(client_body);

    const Address wild("127.0.0.1", 0);
    REQUIRE(!mech->listen(wild, std::weak_ptr<Linkable>(server)));
    const auto bound = mech->local_address_of(wild);
    REQUIRE(bound.has_value());
    REQUIRE(!mech->connect(*bound, std::weak_ptr<Linkable>(client), 3000));

    REQUIRE(wait_until([&] { return st->client_done.load() != 0; }, 3000ms));
    CHECK_EQ(st->read_ec.load(), 1);
    CHECK_EQ(st->server_done.load(), 1);

    mech->unlisten(wild);
    mech->close_all();
}

// ---------------------------------------------------------------------------
// 3. body 抛异常 => on_exception 收到 + 连接关闭 + 对端读到错误
// ---------------------------------------------------------------------------
NETMECH_TEST(coro_exception_reports_and_closes)
{
    auto mech = Mechanism::create();
    REQUIRE(mech != nullptr);

    struct State {
        std::atomic<int> client_done{0};
        std::atomic<int> client_ec{0};
        std::atomic<int> exc_seen{0};
        std::atomic<int> server_done{0};
        std::string      exc_text;
    };
    auto st = std::make_shared<State>();

    auto server_body = [st](CoroConn&) -> task<> {
        throw std::runtime_error("coro-boom");
        co_return;
    };

    auto client_body = [st](CoroConn& c) -> task<> {
        std::array<std::uint8_t, 16> buf{};
        auto r = co_await c.read({nullptr, buf.data(), buf.size()});
        st->client_ec.store(r.ec ? 1 : 0);
        st->client_done.store(1);
        co_return;
    };

    CoroLinkOptions sopts;
    sopts.on_exception = [st](std::exception_ptr ex) {
        try {
            if (ex) {
                std::rethrow_exception(ex);
            }
        } catch (const std::exception& e) {
            st->exc_text = e.what();
        } catch (...) {
            st->exc_text = "unknown";
        }
        st->exc_seen.store(1);
    };
    auto server = std::make_shared<CoroLinkable>(server_body, std::move(sopts));
    auto client = std::make_shared<CoroLinkable>(client_body);

    const Address wild("127.0.0.1", 0);
    REQUIRE(!mech->listen(wild, std::weak_ptr<Linkable>(server)));
    const auto bound = mech->local_address_of(wild);
    REQUIRE(bound.has_value());
    REQUIRE(!mech->connect(*bound, std::weak_ptr<Linkable>(client), 3000));

    REQUIRE(wait_until([&] { return st->client_done.load() != 0 && st->exc_seen.load() != 0; },
                       3000ms));
    CHECK_EQ(st->client_ec.load(), 1);
    CHECK_EQ(st->exc_seen.load(), 1);
    CHECK(st->exc_text == "coro-boom");

    mech->unlisten(wild);
    mech->close_all();
}

// ---------------------------------------------------------------------------
// 4. 连接失败 => on_fail 收到（不再建协程）
// ---------------------------------------------------------------------------
NETMECH_TEST(coro_linkfail_callback)
{
    auto mech = Mechanism::create();
    REQUIRE(mech != nullptr);

    // 先拿一个空闲端口，再关掉监听 → 连它必被拒绝
    auto dummy = std::make_shared<CoroLinkable>([](CoroConn&) -> task<> { co_return; });
    const Address wild("127.0.0.1", 0);
    REQUIRE(!mech->listen(wild, std::weak_ptr<Linkable>(dummy)));
    const auto bound = mech->local_address_of(wild);
    REQUIRE(bound.has_value());
    mech->unlisten(wild);

    struct State {
        std::atomic<int> failed{0};
        std::atomic<int> body_started{0};
        std::error_code  ec;
    };
    auto st = std::make_shared<State>();

    CoroLinkOptions opts;
    opts.on_fail = [st](const Address&, std::error_code ec) {
        st->ec = ec;
        st->failed.store(1);
    };
    auto client = std::make_shared<CoroLinkable>(
        [st](CoroConn&) -> task<> {
            st->body_started.fetch_add(1);
            co_return;
        },
        std::move(opts));

    const auto initiate = mech->connect(*bound, std::weak_ptr<Linkable>(client), 500);
    if (initiate) {
        st->ec = initiate;
        st->failed.store(1);
    }

    REQUIRE(wait_until([&] { return st->failed.load() != 0; }, 3000ms));
    CHECK(st->ec != std::error_code{});
    CHECK_EQ(st->body_started.load(), 0);

    mech->close_all();
}

// ---------------------------------------------------------------------------
// 5. 多条连接：每个连接独立协程，互不干扰
// ---------------------------------------------------------------------------
NETMECH_TEST(coro_multiple_connections)
{
    auto mech = Mechanism::create();
    REQUIRE(mech != nullptr);

    struct State {
        std::atomic<int> active{0};
        std::atomic<int> errors{0};
        std::atomic<int> done{0};
        std::atomic<int> opens{0};
    };
    auto st = std::make_shared<State>();

    auto echo_body = [st](CoroConn& c) -> task<> {
        st->opens.fetch_add(1);
        st->active.fetch_add(1);
        std::array<std::uint8_t, 64> buf{};
        for (;;) {
            auto r = co_await c.read({nullptr, buf.data(), buf.size()});
            if (r.ec) {
                break;
            }
            auto w = co_await c.write({nullptr, buf.data(), r.n});
            if (w.ec) {
                st->errors.fetch_add(1);
                break;
            }
        }
        st->active.fetch_sub(1);
        co_return;
    };
    auto server = std::make_shared<CoroLinkable>(echo_body);

    const Address wild("127.0.0.1", 0);
    REQUIRE(!mech->listen(wild, std::weak_ptr<Linkable>(server)));
    const auto bound = mech->local_address_of(wild);
    REQUIRE(bound.has_value());

    constexpr int kClients = 4;
    std::vector<std::shared_ptr<CoroLinkable>> clients;
    auto client_body = [st](CoroConn& c) -> task<> {
        std::array<std::uint8_t, 32> rbuf{};
        const std::string msg = "ping";
        for (int i = 0; i < 10; ++i) {
            auto w = co_await c.write({nullptr, msg.data(), msg.size()});
            if (w.ec) {
                st->errors.fetch_add(1);
                break;
            }
            std::size_t got = 0;
            while (got < msg.size()) {
                auto r = co_await c.read({nullptr, rbuf.data(), rbuf.size()});
                if (r.ec) {
                    st->errors.fetch_add(1);
                    break;
                }
                got += r.n;
            }
            if (got != msg.size()) {
                break;
            }
        }
        st->done.fetch_add(1);
        co_return;
    };
    for (int i = 0; i < kClients; ++i) {
        auto cl = std::make_shared<CoroLinkable>(client_body);
        clients.push_back(cl);
        REQUIRE(!mech->connect(*bound, std::weak_ptr<Linkable>(cl), 3000));
    }

    REQUIRE(wait_until([&] { return st->done.load() == kClients; }, 5000ms));
    CHECK_EQ(st->errors.load(), 0);
    CHECK_EQ(st->opens.load(), kClients);
    REQUIRE(wait_until([&] { return st->active.load() == 0; }, 3000ms));

    mech->unlisten(wild);
    mech->close_all();
}

} // namespace

// ---------------------------------------------------------------------------
// 6. 带返回值的协程（task<T>）可被 body co_await：可复用的异步步骤
// ---------------------------------------------------------------------------
namespace {

task<int> echo_once(CoroConn& c, std::string msg)
{
    auto w = co_await c.write({nullptr, msg.data(), msg.size()});
    if (w.ec) {
        co_return -1;
    }
    std::array<std::uint8_t, 32> buf{};
    std::size_t got = 0;
    while (got < msg.size()) {
        auto r = co_await c.read({nullptr, buf.data() + got, buf.size() - got});
        if (r.ec) {
            co_return -2;
        }
        got += r.n;
    }
    co_return static_cast<int>(got);
}

task<int> value_failure()
{
    throw std::runtime_error("value-task-boom");
    co_return 0;
}

} // namespace

NETMECH_TEST(coro_value_task_awaited)
{
    auto mech = Mechanism::create();
    REQUIRE(mech != nullptr);

    auto st = std::make_shared<std::atomic<int>>(0);
    auto echo_body = [](CoroConn& c) -> task<> {
        std::array<std::uint8_t, 64> buf{};
        for (;;) {
            auto r = co_await c.read({nullptr, buf.data(), buf.size()});
            if (r.ec) {
                break;
            }
            auto w = co_await c.write({nullptr, buf.data(), r.n});
            if (w.ec) {
                break;
            }
        }
        co_return;
    };
    auto client_body = [st](CoroConn& c) -> task<> {
        const int n = co_await echo_once(c, "hello");
        st->store(n);
        co_return;
    };
    auto server = std::make_shared<CoroLinkable>(echo_body);
    auto client = std::make_shared<CoroLinkable>(client_body);

    const Address wild("127.0.0.1", 0);
    REQUIRE(!mech->listen(wild, std::weak_ptr<Linkable>(server)));
    const auto bound = mech->local_address_of(wild);
    REQUIRE(bound.has_value());
    REQUIRE(!mech->connect(*bound, std::weak_ptr<Linkable>(client), 3000));

    REQUIRE(wait_until([&] { return st->load() != 0; }, 3000ms));
    CHECK_EQ(st->load(), 5);

    mech->unlisten(wild);
    mech->close_all();
}

NETMECH_TEST(coro_value_task_exception_propagates)
{
    auto mech = Mechanism::create();
    REQUIRE(mech != nullptr);

    struct State {
        std::atomic<int> exc_seen{0};
        std::atomic<int> body_done{0};
        std::string      text;
    };
    auto st = std::make_shared<State>();
    auto noop = [](CoroConn&) -> task<> { co_return; };
    auto server = std::make_shared<CoroLinkable>(noop);
    CoroLinkOptions opts;
    opts.on_exception = [st](std::exception_ptr ex) {
        try {
            if (ex) {
                std::rethrow_exception(ex);
            }
        } catch (const std::exception& e) {
            st->text = e.what();
        }
        st->exc_seen.store(1);
    };
    auto client = std::make_shared<CoroLinkable>(
        [st](CoroConn&) -> task<> {
            const int v = co_await value_failure();   // 子协程抛异常 → 在 await_resume 重抛
            (void)v;
            st->body_done.store(1);
            co_return;
        },
        opts);

    const Address wild("127.0.0.1", 0);
    REQUIRE(!mech->listen(wild, std::weak_ptr<Linkable>(server)));
    const auto bound = mech->local_address_of(wild);
    REQUIRE(bound.has_value());
    REQUIRE(!mech->connect(*bound, std::weak_ptr<Linkable>(client), 3000));

    REQUIRE(wait_until([&] { return st->exc_seen.load() != 0; }, 3000ms));
    CHECK(st->text == "value-task-boom");
    CHECK_EQ(st->body_done.load(), 0);   // 异常打断了 body

    mech->unlisten(wild);
    mech->close_all();
}

int main()
{
    const int rc = netmech_test::run_all();
    netmech::shutdown();
    return rc;
}
