// =============================================================================
//  netmech - C++20 协程适配层（可选；公共头里**唯一**需要 C++20 的文件）
// =============================================================================
//  文件    : netmech/coro.hpp
//  用途    : 用 C++20 协程写「一条连接的处理流程」——读、写、关闭都写成
//            顺序代码，替代手写的 `on_open/on_read/on_write` 状态机。
//  依赖    : 标准库 + netmech 自己的 C++17 公共头（**不引 Asio / OpenSSL**）。
//  语言    : 需要 C++20（`/std:c++20` 或 `-std=c++20`）；**不在 netmech/net.hpp
//            里 include**，C++17 用户完全不受影响。
//
//  ★ 它不是什么
//  ---------------------------------------------------------------------------
//  协程**不会**让底层网络的 syscall / epoll / IOCP 变快 —— 底层仍是同一个
//  Asio io_context、同一套回调。本层只是把「回调整理成线性协程」：
//    · 每条连接一个协程帧（一次分配）保存局部状态，代替应用层手写状态机；
//    · `co_await read()` / `co_await write()` 把「读 → 处理 → 写 → 再读」
//      写成顺序代码，天然保序、天然反压（写完才继续），不再需要发送队列；
//    · 连接关闭时在途的 read/write 以错误完成，协程从 `co_await` 处恢复后
//      正常走清理路径（`on_close` 的「恰好一次」由 netmech 保证）。
//
//  ★ 生命周期与所有权（重要）
//  ---------------------------------------------------------------------------
//  * `CoroConn` 是 netmech 的 `ConnHandler`：由 `CoroLinkable` 创建、库强持有，
//    直到连接关闭；body 协程帧由 `CoroConn` 持有，body 结束或连接关闭时销毁。
//  * `CoroConn` 在 `on_close()` 里释放它持有的 `shared_ptr<Conn>`（避免
//    handler ↔ Conn 成环泄漏，见 iohandler.hpp 的「生命周期」）。
//  * **body 返回 = 关闭连接**：协程跑完 `co_return` 后，若连接还开着，
//    CoroConn 会调用 `conn().close()`；对端会看到正常 FIN，随后本端 `on_close`
//    照常派发（netmech 的关闭流程不变）。
//  * body 抛异常：被 promise 捕获，交给 `CoroLinkOptions::on_exception`
//    （不写 stderr、不 terminate），然后关闭连接。
//  * body 里**不要**持有 `shared_ptr<CoroConn>`（会和 handler 形成环）；
//    需要跨回调保存连接请用 `conn()` 的引用或另存 `shared_ptr<Conn>`（注意在
//    body 结束时释放）。正常写法里 body 只通过参数 `CoroConn&` 访问连接。
//
//  ★ 线程模型
//  ---------------------------------------------------------------------------
//  * 与 netmech 一致：callbacks 在该连接的 io 线程上串行；`on_open` 里启动
//    body，之后所有 `co_await` 的恢复都在同一条 io 线程上发生。协程里**不要**
//    阻塞（同步 sleep / 长计算会卡住该 io 线程上的其它连接）。
//  * `CoroConn::close()` 可从任意线程调用（转发到 `Conn::close()`）；
//    `CoroConn::read/write` 的 awaitable 只能在 body 协程里用（必须在连接
//    的 io 线程上）。
//
//  ★ 与回调 API 的契约对应
//  ---------------------------------------------------------------------------
//  * `Conn::read()` 同一时刻只允许一笔在途；适配层同时只允许一个 read awaiter
//    在途（多开会返回 `std::errc::operation_in_progress`）。
//  * `Conn::write()` 成功受理则恰好一次 `on_write`；适配层把 write 序列化
//    （一次只挂一笔），所以 `co_await write()` 返回时该帧已落地或出错。
//  * `write()` 返回 false 的两种原因分别映射：连接已关闭 →
//    `NetErrc::link_closed`；发送队列满（反压）→ `NetErrc::buffer_full`。
//    因为适配层把写序列化在单连接上，正常使用不会遇到 `buffer_full`；
//    若同一条连接上还有外部代码直接 `Conn::write()` 抢占配额，调用方需要
//    自行退避重试（本层不替你等队列）。
//  * `read/write` 的 buffer 所有权沿用 netmech 原语义：`Buf/ConstBuf` 原样传给
//    `Conn::read/write`；buffer 指向内存在 co_await 恢复前必须有效（放在协程
//    局部变量里的 `std::array` 天然满足，因为协程帧会保活它）。
//
//  ★ 用法
//  ---------------------------------------------------------------------------
//  @code
//  #include <netmech/coro.hpp>
//  using netmech::coro::task;
//
//  task<> echo_loop(netmech::coro::CoroConn& c) {
//      std::array<std::uint8_t, 4096> buf{};
//      for (;;) {
//          auto r = co_await c.read({nullptr, buf.data(), buf.size()});
//          if (r.ec) break;
//          auto w = co_await c.write({nullptr, buf.data(), r.n});
//          if (w.ec) break;
//      }
//  }
//
//  // 服务端 / 客户端共用同一个入口：
//  auto link = std::make_shared<netmech::coro::CoroLinkable>(echo_loop);
//  mech->listen({"127.0.0.1", 0}, link);
//  mech->connect(addr, std::make_shared<netmech::coro::CoroLinkable>(
//      [](netmech::coro::CoroConn& c) -> task { ... }));
//  @endcode
//
//  ★ 取消 / 超时
//  ---------------------------------------------------------------------------
//  netmech 的取消粒度是「连接」：`close()`（或保活超时、对端断开）会让在途
//  read/write 以错误回调完成，对应 `co_await` 返回非空 `ec`；协程据此退出
//  并清理。本层**不内置定时器**：需要在协程里做超时，可结合
//  `Conn::enable_recv_keepalive()`（连接级）或外部定时投递到 io 线程后调用
//  `close()`；不要在协程里忙等。
// =============================================================================
#pragma once

#if defined(_MSC_VER)
#  if !defined(__cpp_impl_coroutine)
#    error "netmech/coro.hpp 需要 C++20 协程（MSVC: /std:c++20）"
#  endif
#else
#  if __cplusplus < 202002L
#    error "netmech/coro.hpp 需要 C++20 协程（-std=c++20）"
#  endif
#endif

#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>

#include "netmech/common.hpp"
#include "netmech/conn.hpp"
#include "netmech/iohandler.hpp"
#include "netmech/linkable.hpp"

namespace netmech {
namespace coro {

class CoroConn;
class ReadAwaiter;
class WriteAwaiter;

/// 协程的返回类型（`task<>` = `task<void>`：连接处理流程没有返回值，结果通过
/// 连接写回或 `CoroLinkOptions` 回调交付；需要返回值的可复用异步步骤用
/// `task<T>`，见下方主模板）。
///
/// 惰性启动：`initial_suspend` 挂起；由 `CoroConn` 在 `on_open()` 里 `resume()`。
/// 帧的所有权归持有 `task` 的对象（通常是 `CoroConn`）；`task` 析构时销毁帧。
template <class T = void>
class task;

/// 协程的返回类型（`void` 特化）。
///
/// 惰性启动：`initial_suspend` 挂起；由 `CoroConn` 在 `on_open()` 里 `resume()`。
/// 帧的所有权归持有 `task` 的对象（通常是 `CoroConn`）；`task` 析构时销毁帧。
template <>
class task<void> {
public:
    struct promise_type {
        std::exception_ptr exception;

        task get_return_object() noexcept
        {
            return task{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { exception = std::current_exception(); }
    };

    task() noexcept = default;
    explicit task(std::coroutine_handle<promise_type> h) noexcept : m_handle(h) {}

    task(task&& other) noexcept : m_handle(std::exchange(other.m_handle, {})) {}
    task& operator=(task&& other) noexcept
    {
        if (this != &other) {
            destroy();
            m_handle = std::exchange(other.m_handle, {});
        }
        return *this;
    }
    task(const task&) = delete;
    task& operator=(const task&) = delete;

    ~task() { destroy(); }

    explicit operator bool() const noexcept { return static_cast<bool>(m_handle); }
    bool done() const noexcept { return m_handle && m_handle.done(); }

    /// 从初始挂起处（或任意挂起处）恢复执行。调用前应确认未 done。
    void resume()
    {
        if (m_handle) {
            m_handle.resume();
        }
    }

    /// 仅在 done() 之后有意义；返回 body 里逃逸出来的异常（无则空）。
    std::exception_ptr exception() const noexcept
    {
        return m_handle ? m_handle.promise().exception : std::exception_ptr{};
    }

    /// 销毁协程帧（幂等）。要求当前不是「正在执行中」。
    void destroy() noexcept
    {
        if (m_handle) {
            m_handle.destroy();
            m_handle = {};
        }
    }

private:
    std::coroutine_handle<promise_type> m_handle;
};

/// 带返回值的协程类型：用在「一段可复用的异步步骤」上（例如应用层的
/// `co_await modbusmech::coro::read_holding_registers(conn, ...)`）。
///
/// 与 `task<void>` 一样是惰性启动、帧归持有者所有；区别是它可以被 `co_await`：
///
/// ```cpp
/// task<int> answer() { co_return 42; }
/// task<> body(netmech::coro::CoroConn& c) { int x = co_await answer(); }
/// ```
///
/// 注意：被 `co_await` 的 `task<T>` 必须是**右值**（临时对象或 `std::move`），
/// 这样它的帧会在 `co_await` 表达式结束时随临时对象一起销毁；也可以把 task
/// 存成局部变量，作用域结束时销毁（帧活到那时，足够安全）。
template <class T>
class task {
public:
    static_assert(!std::is_void_v<T>, "void 请用 task<>（特化）");

    struct promise_type {
        std::optional<T>        value;
        std::exception_ptr      exception;
        std::coroutine_handle<> continuation;

        task get_return_object() noexcept
        {
            return task{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }

        struct final_awaiter {
            bool await_ready() const noexcept { return false; }
            std::coroutine_handle<> await_suspend(
                std::coroutine_handle<promise_type> h) noexcept
            {
                // 对称转移回调用方（若无人 co_await，则停在挂起状态等持有者 resume）
                return h.promise().continuation ? h.promise().continuation
                                                : std::noop_coroutine();
            }
            void await_resume() noexcept {}
        };
        final_awaiter final_suspend() noexcept { return {}; }

        template <class U>
        void return_value(U&& v)
        {
            value.emplace(std::forward<U>(v));
        }
        void unhandled_exception() noexcept { exception = std::current_exception(); }
    };

    task() noexcept = default;
    explicit task(std::coroutine_handle<promise_type> h) noexcept : m_handle(h) {}
    task(task&& other) noexcept : m_handle(std::exchange(other.m_handle, {})) {}
    task& operator=(task&& other) noexcept
    {
        if (this != &other) {
            destroy();
            m_handle = std::exchange(other.m_handle, {});
        }
        return *this;
    }
    task(const task&) = delete;
    task& operator=(const task&) = delete;
    ~task() { destroy(); }

    explicit operator bool() const noexcept { return static_cast<bool>(m_handle); }
    bool done() const noexcept { return m_handle && m_handle.done(); }
    void resume() { if (m_handle) m_handle.resume(); }
    std::exception_ptr exception() const noexcept
    {
        return m_handle ? m_handle.promise().exception : std::exception_ptr{};
    }
    void destroy() noexcept
    {
        if (m_handle) {
            m_handle.destroy();
            m_handle = {};
        }
    }

    /// co_await 用：启动子协程（对称转移），子协程结束时回到调用方。
    auto operator co_await() & noexcept
    {
        struct awaiter {
            std::coroutine_handle<promise_type> h;
            bool await_ready() const noexcept { return false; }
            std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept
            {
                h.promise().continuation = caller;
                return h;
            }
            T await_resume()
            {
                if (h.promise().exception) {
                    std::rethrow_exception(h.promise().exception);
                }
                return std::move(*h.promise().value);
            }
        };
        return awaiter{m_handle};
    }
    auto operator co_await() && noexcept
    {
        struct awaiter {
            std::coroutine_handle<promise_type> h;
            bool await_ready() const noexcept { return false; }
            std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept
            {
                h.promise().continuation = caller;
                return h;
            }
            T await_resume()
            {
                if (h.promise().exception) {
                    std::rethrow_exception(h.promise().exception);
                }
                return std::move(*h.promise().value);
            }
        };
        return awaiter{m_handle};
    }

private:
    std::coroutine_handle<promise_type> m_handle;
};

/// `co_await conn.read(...)` 的结果：错误码 + 实际读到的字节数。
/// 数据写在调用方传入的 `Buf::data` 指向的内存里（netmech 不改这块语义）。
struct read_result {
    std::error_code ec;
    std::size_t     n = 0;
};

/// `co_await conn.write(...)` 的结果：错误码 + 已写出字节数（成功时 == 提交数）。
struct write_result {
    std::error_code ec;
    std::size_t     n = 0;
};

/// 一条连接上的协程 body 签名：`task<> body(CoroConn& self)`。
using Body = std::function<task<>(CoroConn&)>;

/// `CoroLinkable` 的辅助回调（都可空）。
struct CoroLinkOptions {
    /// `Mechanism::listen/connect` 层面的失败：`on_linkfail`（客户端建链失败）
    /// 或 `on_accept_failed`（服务端接管前失败，如 TLS 握手失败）。
    std::function<void(const Address&, std::error_code)> on_fail;

    /// body 里逃逸出来的异常（由 promise 捕获，不会 terminate）。在 io 线程上调用。
    std::function<void(std::exception_ptr)> on_exception;

    /// `Linkable::on_linkdown` 透传（连接关闭后；在 io 线程上调用）。
    std::function<void(Conn&)> on_linkdown;
};

/// 一条已建立连接上的协程驱动器：它自己就是 netmech 的 `ConnHandler`。
///
/// 通常不需要直接构造 —— 用 `CoroLinkable` 作为 `Mechanism::listen/connect`
/// 的 Linkable 即可，每个新连接自动得到一个 `CoroConn`。
class CoroConn final : public ConnHandler, public std::enable_shared_from_this<CoroConn> {
public:
    /// @param[in] body         连接建立后在 io 线程上启动的协程（`task` 惰性；
    ///                         由 on_open 启动）。
    /// @param[in] on_exception body 异常回调（可空）。
    explicit CoroConn(Body body, std::function<void(std::exception_ptr)> on_exception = {})
        : m_body(std::move(body)), m_on_exception(std::move(on_exception))
    {
    }

    CoroConn(const CoroConn&)            = delete;
    CoroConn& operator=(const CoroConn&) = delete;
    ~CoroConn() override = default;

    // ---- 连接信息（在 body 内使用；在 on_open 之前不可调用） ----

    [[nodiscard]] Conn& conn() noexcept { return *m_conn; }
    [[nodiscard]] const Conn& conn() const noexcept { return *m_conn; }
    [[nodiscard]] std::uint64_t id() const noexcept { return m_conn ? m_conn->id() : 0; }
    [[nodiscard]] bool is_open() const noexcept
    {
        return !m_closed && m_conn && m_conn->is_open();
    }

    /// 关闭连接（转发到 `Conn::close()`，幂等、任意线程可调）。
    void close() noexcept
    {
        if (m_conn) {
            m_conn->close();
        }
    }

    // ---- 协程读 / 写 ----

    /// 读一段数据（`co_await conn.read(buf)`）。
    ///
    /// @param[in] buf  目标缓冲；data 内存在 co_await 恢复前必须有效（协程帧里
    ///                 的局部数组天然满足）。`buf.owner` 语义同 `Conn::read`。
    /// @param[in] mode some = 收到多少算多少；exact = 收满 buf.size。
    /// @return awaiter；`co_await` 的结果是 `read_result{ec, n}`。
    ///         `ec` 非空（对端断开 / close / keepalive 超时 / 参数错误 / 并发读）
    ///         都表示这笔读没有成功 —— body 通常应退出循环并清理。
    ///
    /// @note 同一时刻只允许一笔在途：若上一笔 read 尚未完成（在单协程里不可能
    ///       同时发生；多协程共享同一 CoroConn 时可能），第二笔立即得到
    ///       `std::errc::operation_in_progress`。
    [[nodiscard]] ReadAwaiter read(Buf buf, ReadMode mode = ReadMode::some) noexcept;

    /// 写一段数据（`co_await conn.write(buf)`）。序列化：返回时已完成或失败。
    ///
    /// @param[in] buf 待发数据；data 内容在 co_await 恢复前不得修改（同 netmech
    ///                语义）。`buf.owner` 由 netmech 保活到写完。
    /// @return awaiter；`co_await` 的结果是 `write_result{ec, n}`。
    ///         `ec == NetErrc::buffer_full` 表示发送队列满（反压），**连接仍然
    ///         活着**，调用方可以退避后重试；其它非空 ec 表示连接关闭/出错。
    [[nodiscard]] WriteAwaiter write(ConstBuf buf) noexcept;

    // ---- ConnHandler（由 netmech 调用；应用不直接调） ----

    bool on_open(std::shared_ptr<Conn> ep) override;
    void on_read(std::error_code ec, Buf buf, std::size_t n) override;
    void on_write(std::error_code ec, ConstBuf buf, std::size_t n) override;
    void on_close() override;

private:
    friend class ReadAwaiter;
    friend class WriteAwaiter;

    bool start_read(std::coroutine_handle<> h, Buf buf, ReadMode mode);
    bool start_write(std::coroutine_handle<> h, ConstBuf buf);
    void after_resume() noexcept;

    Body                                     m_body;
    std::function<void(std::exception_ptr)>  m_on_exception;

    std::shared_ptr<Conn> m_conn;
    task<>                m_task;
    bool                  m_closed = false;

    std::coroutine_handle<> m_read_waiter;
    std::coroutine_handle<> m_write_waiter;
    read_result             m_read_result{};
    write_result            m_write_result{};
};

/// `co_await conn.read(buf)` 的 awaiter。
class ReadAwaiter {
public:
    ReadAwaiter(CoroConn* self, Buf buf, ReadMode mode) noexcept
        : m_self(self), m_buf(buf), m_mode(mode)
    {
    }

    bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<> h)
    {
        return m_self->start_read(h, m_buf, m_mode);
    }
    read_result await_resume() noexcept { return m_self->m_read_result; }

private:
    CoroConn* m_self;
    Buf       m_buf;
    ReadMode  m_mode;
};

/// `co_await conn.write(buf)` 的 awaiter。
class WriteAwaiter {
public:
    WriteAwaiter(CoroConn* self, ConstBuf buf) noexcept : m_self(self), m_buf(buf) {}

    bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<> h)
    {
        return m_self->start_write(h, m_buf);
    }
    write_result await_resume() noexcept { return m_self->m_write_result; }

private:
    CoroConn* m_self;
    ConstBuf  m_buf;
};

inline ReadAwaiter CoroConn::read(Buf buf, ReadMode mode) noexcept
{
    return ReadAwaiter{this, buf, mode};
}

inline WriteAwaiter CoroConn::write(ConstBuf buf) noexcept
{
    return WriteAwaiter{this, buf};
}

// -----------------------------------------------------------------------------
//  CoroConn 的驱动实现
// -----------------------------------------------------------------------------

inline bool CoroConn::start_read(std::coroutine_handle<> h, Buf buf, ReadMode mode)
{
    if (m_closed || !m_conn || !m_conn->is_open()) {
        m_read_result = {make_error_code(NetErrc::link_closed), 0};
        return false;
    }
    if (m_read_waiter) {
        m_read_result = {std::make_error_code(std::errc::operation_in_progress), 0};
        return false;
    }
    if (buf.data == nullptr || buf.size == 0) {
        m_read_result = {make_error_code(NetErrc::invalid_argument), 0};
        return false;
    }
    m_read_waiter = h;
    if (!m_conn->read(buf, mode)) {
        m_read_waiter = {};
        m_read_result = {m_conn->is_open()
                             ? std::make_error_code(std::errc::operation_in_progress)
                             : make_error_code(NetErrc::link_closed),
                         0};
        return false;   // 立即恢复（await_suspend 返回 false）
    }
    return true;        // 挂起，等 on_read 恢复
}

inline bool CoroConn::start_write(std::coroutine_handle<> h, ConstBuf buf)
{
    if (m_closed || !m_conn || !m_conn->is_open()) {
        m_write_result = {make_error_code(NetErrc::link_closed), 0};
        return false;
    }
    if (m_write_waiter) {
        m_write_result = {std::make_error_code(std::errc::operation_in_progress), 0};
        return false;
    }
    if (buf.data == nullptr || buf.size == 0) {
        m_write_result = {make_error_code(NetErrc::invalid_argument), 0};
        return false;
    }
    m_write_waiter = h;
    if (!m_conn->write(buf)) {
        m_write_waiter = {};
        const bool still_open = m_conn->is_open();
        m_write_result = {still_open ? make_error_code(NetErrc::buffer_full)
                                     : make_error_code(NetErrc::link_closed),
                          0};
        return false;
    }
    return true;
}

inline bool CoroConn::on_open(std::shared_ptr<Conn> ep)
{
    m_conn = std::move(ep);
    if (!m_body || !m_conn) {
        return false;
    }
    m_task = m_body(*this);
    if (!m_task) {
        m_conn.reset();
        return false;
    }
    m_task.resume();
    after_resume();
    return true;
}

/// body 结束后：销毁帧、报告异常、关闭仍然打开的连接（body 返回 = 关闭）。
inline void CoroConn::after_resume() noexcept
{
    if (!m_task || !m_task.done()) {
        return;
    }
    const std::exception_ptr ex = m_task.exception();
    m_task.destroy();
    if (ex && m_on_exception) {
        try {
            m_on_exception(ex);
        } catch (...) {
            // 回调抛异常不能影响 netmech 的 io 线程
        }
    }
    if (m_conn && m_conn->is_open()) {
        m_conn->close();
    }
}

inline void CoroConn::on_read(std::error_code ec, Buf /*buf*/, std::size_t n)
{
    if (!m_read_waiter) {
        return;   // 防御：不应出现（受理的读恰好一次回调）
    }
    m_read_result = {ec, n};
    const auto h  = std::exchange(m_read_waiter, {});
    h.resume();
    after_resume();
}

inline void CoroConn::on_write(std::error_code ec, ConstBuf /*buf*/, std::size_t n)
{
    if (!m_write_waiter) {
        return;
    }
    m_write_result = {ec, n};
    const auto h   = std::exchange(m_write_waiter, {});
    h.resume();
    after_resume();
}

inline void CoroConn::on_close()
{
    m_closed = true;

    // 按 netmech 契约：在途 read/write 的完成回调（ec 非空）先于 on_close。
    // 这里做防御式兜底 —— 万一仍有挂起的 awaiter，用 link_closed 恢复它。
    if (m_read_waiter) {
        m_read_result = {make_error_code(NetErrc::link_closed), 0};
        const auto h  = std::exchange(m_read_waiter, {});
        h.resume();
    }
    if (m_write_waiter) {
        m_write_result = {make_error_code(NetErrc::link_closed), 0};
        const auto h   = std::exchange(m_write_waiter, {});
        h.resume();
    }

    // 销毁协程帧（若协程已在上面恢复中结束，这里只做收尾；若仍挂起——例如
    // body 在等一个已被取消且没有回调的操作——销毁帧释放局部变量）。
    if (m_task) {
        const std::exception_ptr ex = m_task.exception();
        m_task.destroy();
        if (ex && m_on_exception) {
            try {
                m_on_exception(ex);
            } catch (...) {
            }
        }
    }

    // 关键：释放对 Conn 的强引用，避免 handler ↔ Conn 成环泄漏。
    m_conn.reset();
}

// -----------------------------------------------------------------------------
//  CoroLinkable：直接把 CoroLinkable 交给 Mechanism::listen / connect
// -----------------------------------------------------------------------------

/// 把「每条连接一个协程 body」适配成 netmech 的 `Linkable`。
///
/// 服务端：`listen(addr, std::make_shared<CoroLinkable>(body, opts))`
/// 客户端：`connect(addr, std::make_shared<CoroLinkable>(body, opts), ms)`
/// 每个被接受的连接都会得到**独立**的 `CoroConn`（不要复用 handler 实例）。
///
/// @note 与 `Mechanism::listen/connect` 的生命周期一致：调用方必须持有这个
///       `shared_ptr<CoroLinkable>` 直到 `unlisten()` / 连接结束后。
class CoroLinkable final : public Linkable {
public:
    explicit CoroLinkable(Body body, CoroLinkOptions opts = {})
        : m_body(std::move(body)), m_opts(std::move(opts))
    {
    }

    std::shared_ptr<ConnHandler> on_accept(Conn& /*c*/) override { return make_handler(); }
    std::shared_ptr<ConnHandler> on_linkup(Conn& /*c*/) override { return make_handler(); }

    void on_accept_failed(const Address& remote, std::error_code ec) override
    {
        if (m_opts.on_fail) {
            m_opts.on_fail(remote, ec);
        }
    }

    void on_linkfail(const Address& remote, std::error_code ec) override
    {
        if (m_opts.on_fail) {
            m_opts.on_fail(remote, ec);
        }
    }

    void on_linkdown(Conn& c) override
    {
        if (m_opts.on_linkdown) {
            m_opts.on_linkdown(c);
        }
    }

private:
    std::shared_ptr<ConnHandler> make_handler()
    {
        if (!m_body) {
            return nullptr;
        }
        return std::make_shared<CoroConn>(m_body, m_opts.on_exception);
    }

    Body           m_body;
    CoroLinkOptions m_opts;
};

} // namespace coro
} // namespace netmech
