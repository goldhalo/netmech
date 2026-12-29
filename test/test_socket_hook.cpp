// ============================================================================
//  test_socket_hook.cpp —— Config::socket_option_hook 原生 socket 选项钩子
//
//  覆盖：
//    * listener / accepted / connecting 三种角色都会调用，且拿到可用的原生句柄；
//    * listener 钩子失败让 listen() 同步返回错误且不留监听器；
//    * connecting 钩子失败让 connect() 同步返回错误且不产生 linkup/linkfail；
//    * accepted 钩子失败触发 on_accept_failed，不进入 on_accept。
// ============================================================================
#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <sys/socket.h>
#  include <cerrno>
#endif

#include <netmech/net.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>

#include "test_framework.hpp"
#include "test_support.hpp"

using namespace netmech;
using namespace netmech_test;
using namespace std::chrono_literals;

namespace {

#if defined(_WIN32)
using native_socket_t = SOCKET;
using socket_length_t = int;
#else
using native_socket_t = int;
using socket_length_t = socklen_t;
#endif

native_socket_t as_native(std::uintptr_t handle) noexcept
{
    return static_cast<native_socket_t>(handle);
}

std::error_code last_socket_error() noexcept
{
#if defined(_WIN32)
    return std::error_code(WSAGetLastError(), std::system_category());
#else
    return std::error_code(errno, std::generic_category());
#endif
}

std::error_code set_keepalive(native_socket_t s, int value) noexcept
{
    const int arg = value;
    if (::setsockopt(s, SOL_SOCKET, SO_KEEPALIVE,
                     reinterpret_cast<const char*>(&arg),
                     static_cast<socket_length_t>(sizeof(arg))) != 0) {
        return last_socket_error();
    }
    return {};
}

/// 在每次回调里设置 SO_KEEPALIVE 并用 SO_TYPE 读回，确认句柄是有效的 TCP socket。
std::error_code enable_keepalive_and_check(std::uintptr_t handle) noexcept
{
    native_socket_t s = as_native(handle);
    if (const auto ec = set_keepalive(s, 1)) {
        return ec;
    }
    // 用一个所有 TCP socket 状态都可读回的选项验证句柄确实有效。
    int type = 0;
    socket_length_t type_len = static_cast<socket_length_t>(sizeof(type));
    if (::getsockopt(s, SOL_SOCKET, SO_TYPE,
                     reinterpret_cast<char*>(&type), &type_len) != 0) {
        return last_socket_error();
    }
    if (type != SOCK_STREAM) {
        return std::make_error_code(std::errc::invalid_argument);
    }
    return {};
}

/// 记录 out-of-band 的 on_accept_failed（与普通 on_accept 区分）。
class AcceptFailLinkable final : public EchoLinkable {
public:
    void on_accept_failed(const Address& remote, std::error_code ec) override
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_error = ec;
            m_remote = remote.to_string();
        }
        failed.fetch_add(1, std::memory_order_release);
    }

    std::error_code error() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_error;
    }

    std::string remote() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_remote;
    }

    std::atomic<int> failed{0};

private:
    mutable std::mutex m_mutex;
    std::error_code    m_error;
    std::string        m_remote;
};

} // namespace

// ---------------------------------------------------------------------------
// 1. 三种角色都调用；原生句柄上设置 SO_KEEPALIVE 可读回
// ---------------------------------------------------------------------------
NETMECH_TEST(socket_hook_runs_for_listener_accepted_and_connecting)
{
    std::atomic<int> listener_hits{0};
    std::atomic<int> accepted_hits{0};
    std::atomic<int> connecting_hits{0};
    std::atomic<int> hook_errors{0};

    Mechanism::Config cfg;
    cfg.socket_option_hook = [&](std::uintptr_t handle, SocketRole role) -> std::error_code {
        if (const auto ec = enable_keepalive_and_check(handle)) {
            hook_errors.fetch_add(1, std::memory_order_relaxed);
            return ec;
        }
        switch (role) {
        case SocketRole::listener:   listener_hits.fetch_add(1); break;
        case SocketRole::accepted:   accepted_hits.fetch_add(1); break;
        case SocketRole::connecting: connecting_hits.fetch_add(1); break;
        }
        return {};
    };

    auto mech = Mechanism::create(cfg);
    REQUIRE(mech != nullptr);

    auto srv = std::make_shared<EchoLinkable>();
    const Address listen_addr{"127.0.0.1", 0};
    const auto lec = mech->listen(listen_addr, srv, 8);
    CHECK(!lec);
    CHECK_EQ(listener_hits.load(), 1);
    CHECK_EQ(hook_errors.load(), 0);

    const auto bound = mech->listening_address(listen_addr);
    REQUIRE(bound.has_value());

    auto cli = std::make_shared<EchoLinkable>();
    const auto cec = mech->connect(*bound, cli, 3000);
    CHECK(!cec);
    CHECK_EQ(connecting_hits.load(), 1);

    REQUIRE(wait_for([&] {
        return accepted_hits.load() >= 1 && cli->linked_up.load() >= 1;
    }, 3000ms));
    CHECK_EQ(accepted_hits.load(), 1);
    CHECK_EQ(hook_errors.load(), 0);

    mech->close_all();
    mech.reset();
}

// ---------------------------------------------------------------------------
// 2. listener 钩子失败：listen() 同步失败，不留半个监听器
// ---------------------------------------------------------------------------
NETMECH_TEST(socket_hook_listener_failure_aborts_listen)
{
    const std::error_code want = std::make_error_code(std::errc::permission_denied);

    Mechanism::Config cfg;
    cfg.socket_option_hook = [&](std::uintptr_t, SocketRole role) -> std::error_code {
        return role == SocketRole::listener ? want : std::error_code{};
    };

    auto mech = Mechanism::create(cfg);
    REQUIRE(mech != nullptr);

    auto srv = std::make_shared<EchoLinkable>();
    const auto ec = mech->listen(Address{"127.0.0.1", 0}, srv, 8);
    CHECK(ec == want);
    CHECK(mech->listening_addresses().empty());
    CHECK_EQ(mech->endpoint_count(), 0u);
}

// ---------------------------------------------------------------------------
// 3. connecting 钩子失败：connect() 同步失败，不产生 linkup / linkfail
// ---------------------------------------------------------------------------
NETMECH_TEST(socket_hook_connecting_failure_aborts_connect)
{
    const std::error_code want = std::make_error_code(std::errc::permission_denied);

    Mechanism::Config cfg;
    cfg.socket_option_hook = [&](std::uintptr_t, SocketRole role) -> std::error_code {
        return role == SocketRole::connecting ? want : std::error_code{};
    };

    auto mech = Mechanism::create(cfg);
    REQUIRE(mech != nullptr);

    auto srv = std::make_shared<EchoLinkable>();
    const Address listen_addr{"127.0.0.1", 0};
    REQUIRE(!mech->listen(listen_addr, srv, 8));
    const auto bound = mech->listening_address(listen_addr);
    REQUIRE(bound.has_value());

    auto cli = std::make_shared<EchoLinkable>();
    const auto ec = mech->connect(*bound, cli, 3000);
    CHECK(ec == want);

    std::this_thread::sleep_for(100ms);
    CHECK_EQ(cli->accepted.load(), 0u);
    CHECK_EQ(cli->linked_up.load(), 0u);
    CHECK_EQ(cli->linked_fail.load(), 0u);
    CHECK_EQ(mech->endpoint_count(), 0u);

    mech->close_all();
    mech.reset();
}

// ---------------------------------------------------------------------------
// 4. accepted 钩子失败：走 on_accept_failed，不进入 on_accept
// ---------------------------------------------------------------------------
NETMECH_TEST(socket_hook_accepted_failure_notifies_accept_failed)
{
    const std::error_code want = std::make_error_code(std::errc::permission_denied);

    Mechanism::Config cfg;
    cfg.socket_option_hook = [&](std::uintptr_t, SocketRole role) -> std::error_code {
        return role == SocketRole::accepted ? want : std::error_code{};
    };

    auto mech = Mechanism::create(cfg);
    REQUIRE(mech != nullptr);

    auto srv = std::make_shared<AcceptFailLinkable>();
    const Address listen_addr{"127.0.0.1", 0};
    REQUIRE(!mech->listen(listen_addr, srv, 8));
    const auto bound = mech->listening_address(listen_addr);
    REQUIRE(bound.has_value());

    auto cli = std::make_shared<EchoLinkable>();
    const auto cec = mech->connect(*bound, cli, 3000);
    CHECK(!cec);

    REQUIRE(wait_for([&] { return srv->failed.load(std::memory_order_acquire) >= 1; },
                     3000ms));
    CHECK_EQ(srv->accepted.load(), 0u);
    CHECK(srv->error() == want);
    CHECK(!srv->remote().empty());

    // 客户端一侧是否已 linkup 取决于内核完成握手与 accept 的先后；这里只
    // 关心服务端没有把这条连接交给业务。等待其自然收敛后关闭。
    wait_for([&] { return cli->linked_down.load() >= 1; }, 2000ms);

    mech->close_all();
    mech.reset();
}

// ---------------------------------------------------------------------------
// 5. 回调抛异常：归一化为 invalid_argument，不穿透也不留下半初始化 socket
// ---------------------------------------------------------------------------
NETMECH_TEST(socket_hook_exception_is_normalized)
{
    Mechanism::Config cfg;
    cfg.socket_option_hook = [](std::uintptr_t, SocketRole) -> std::error_code {
        throw std::runtime_error("hook bug");
    };

    auto mech = Mechanism::create(cfg);
    REQUIRE(mech != nullptr);

    auto srv = std::make_shared<EchoLinkable>();
    const auto ec = mech->listen(Address{"127.0.0.1", 0}, srv, 8);
    CHECK(ec == NetErrc::invalid_argument);
    CHECK(mech->listening_addresses().empty());
    CHECK_EQ(mech->endpoint_count(), 0u);
}
