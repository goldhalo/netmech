// =============================================================================
//  runtime.cpp —— io 运行时（可注入线程池）的实现
// =============================================================================
//  分层：
//      Runtime（公共，可注入）
//          └── IoPool（内部，N 个 io_context + N 条线程）
//
//  默认运行时（`default_runtime()`）包的是 `IoPool::global()` —— 也就是
//  `initialize()` / `shutdown()` 一直管理的那一个，行为完全不变；
//  `Runtime::create()` 则**新建**一套独立线程池。
// =============================================================================
#include "netmech_srcpch.hpp"

#include "netmech/common.hpp"
#include "netmech/runtime.hpp"

#include "io_pool.hpp"
#include "runtime_internal.hpp"
#include "timer.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <thread>
#include <memory>
#include <system_error>
#include <utility>

namespace netmech {

// =============================================================================
//  Impl
// =============================================================================

struct Runtime::Impl {
    explicit Impl(IoPool* p) noexcept : pool(p) {}

    /// 池指针由 Runtime 负责创建；**Runtime 析构时不删**（见文件头：
    /// io_context 与进程同寿，池对象随进程回收）。
    IoPool* pool = nullptr;
};

// =============================================================================
//  RuntimeTimer::Impl
// =============================================================================

struct RuntimeTimer::Impl : public std::enable_shared_from_this<RuntimeTimer::Impl> {
    Impl(IoPool* p, std::size_t idx, bool periodic_in) noexcept
        : pool(p), index(idx), periodic(periodic_in)
    {
    }

    /// 安排底层 Timer。只在目标 io 线程执行（由 Runtime::after/every 投递）。
    void arm(std::chrono::milliseconds delay, std::function<void()> cb)
    {
        auto self = shared_from_this();
        const bool accepted = pool->post(
            index,
            [self, delay, cb = std::move(cb)]() mutable {
                if (!self->active.load(std::memory_order_acquire)) {
                    return;
                }

                // 回调必须自持 Impl：即使调用方已丢弃 RuntimeTimer 句柄，
                // 定时器仍应（按契约）继续有效，直到触发或显式 cancel。
                auto on_timer = [self, cb = std::move(cb)]() mutable {
                    if (!self->active.load(std::memory_order_acquire)) {
                        return;
                    }
                    if (!self->periodic) {
                        self->active.store(false, std::memory_order_release);
                    }
                    try {
                        if (cb) {
                            cb();
                        }
                    } catch (...) {
                        // 回调契约：不得抛出；这里兜底，异常不穿出 io 线程。
                    }
                    if (!self->periodic) {
                        // 断开 Impl -> Timer -> callback -> Impl 的环，让一次性
                        // 定时器在完成回调后立即释放。
                        self->timer.reset();
                    }
                };

                try {
                    std::error_code ec;
                    io_context_t& io = self->pool->context_at(self->index);
                    std::shared_ptr<Timer> t;
                    if (self->periodic) {
                        t = Timer::every(io, delay, std::weak_ptr<void>{},
                                         std::move(on_timer), ec);
                    } else {
                        t = Timer::after(io, delay, std::weak_ptr<void>{},
                                         std::move(on_timer), ec);
                    }
                    if (!t) {
                        self->active.store(false, std::memory_order_release);
                        return;
                    }
                    self->timer = std::move(t);
                } catch (...) {
                    self->active.store(false, std::memory_order_release);
                }
            });
        if (!accepted) {
            active.store(false, std::memory_order_release);
        }
    }

    /// 在目标 io 线程上摘掉底层 Timer（由 cancel 投递或回调内直调）。
    void cancel_on_io() noexcept
    {
        active.store(false, std::memory_order_release);
        if (timer) {
            timer->cancel();
            timer.reset();
        }
    }

    /// 任意线程可调；已触发/已取消时幂等。
    void cancel() noexcept
    {
        if (!active.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        if (!pool) {
            return;
        }
        io_context_t& io = pool->context_at(index);
        if (io.get_executor().running_in_this_thread()) {
            // 在定时回调内部取消（例如周期定时器自己停自己）：直接撤底层
            // Timer，避免再排下一拍。
            cancel_on_io();
            return;
        }
        try {
            auto self = shared_from_this();
            (void)pool->post(index, [self]() mutable { self->cancel_on_io(); });
        } catch (...) {
            // cancel 是 noexcept 公共接口：投递失败（极少数内存不足）只能放弃
            // 异步撤销；active 已置 false，回调即使晚到也不会再执行。
        }
    }

    IoPool*                    pool = nullptr;
    std::size_t                index = 0;
    bool                       periodic = false;
    std::atomic<bool>          active{true};
    /// 仅在目标 io 线程上访问。指向底层 Timer 悬空保护由回调自持 + reset 保证。
    std::shared_ptr<Timer>     timer;
};

// =============================================================================
//  Runtime
// =============================================================================

Runtime::Runtime(Impl* impl) noexcept : m_impl(impl)
{
}

Runtime::~Runtime()
{
    // 幂等；这里只停线程 + join，不销毁 io_context（见 runtime.hpp 的
    // 生命周期说明）。m_impl / pool 刻意泄漏（与 IoPool::global() 的做法一致）：
    // 进程结束时由 OS 回收，换掉一整类"IO 对象比 context 活得久"的崩溃。
    shutdown();
}

std::shared_ptr<Runtime> Runtime::create(const Options& opts,
                                         std::error_code& ec) noexcept
{
    ec.clear();

    std::size_t threads = opts.io_threads;
    if (threads == 0) {
        threads = std::thread::hardware_concurrency();
        if (threads == 0) {
            threads = 1;
        }
    }

    IoPool* pool = nullptr;
    try {
        pool = new IoPool(threads, opts.on_thread_start);
    } catch (const std::exception&) {
        ec = make_boost_error_code(NetErrc::not_initialized);
        return nullptr;
    } catch (...) {
        ec = make_boost_error_code(NetErrc::not_initialized);
        return nullptr;
    }

    if (!pool->start(threads)) {
        delete pool;
        ec = make_boost_error_code(NetErrc::not_initialized);
        return nullptr;
    }

    Impl* impl = new Impl(pool);
    try {
        return std::shared_ptr<Runtime>(new Runtime(impl));
    } catch (...) {
        // 构造 Runtime 失败：停掉刚起的线程，避免留下孤儿线程池。
        pool->stop_all();
        pool->join_threads();
        delete impl;   // 注意：Impl 不拥有 pool（见结构体注释），所以单独释放
        ec = make_boost_error_code(NetErrc::not_initialized);
        return nullptr;
    }
}

std::shared_ptr<Runtime> Runtime::create()
{
    return create(Options{});
}

std::shared_ptr<Runtime> Runtime::create(const Options& opts)
{
    std::error_code ec;
    std::shared_ptr<Runtime> rt = create(opts, ec);
    if (!rt) {
        // 线程创建失败属于启动期致命错误（与 IoPool::global() 的既有口径一致）：
        // 一个 io 线程都起不来，任何网络对象都无法工作。
        std::fputs("netmech: 无法创建 io 运行时（线程创建失败）\n", stderr);
        std::terminate();
    }
    return rt;
}

std::size_t Runtime::io_threads() const noexcept
{
    return (m_impl != nullptr && m_impl->pool != nullptr) ? m_impl->pool->size() : 0;
}

bool Runtime::running() const noexcept
{
    return m_impl != nullptr && m_impl->pool != nullptr && m_impl->pool->running();
}

void Runtime::shutdown() noexcept
{
    if (m_impl == nullptr || m_impl->pool == nullptr) {
        return;
    }
    m_impl->pool->stop_all();
    m_impl->pool->join_threads();
}

bool Runtime::post(std::size_t io_index, std::function<void()> job) noexcept
{
    if (!m_impl || !m_impl->pool) {
        return false;
    }
    return m_impl->pool->post(io_index, std::move(job));
}

RuntimeTimer Runtime::after(std::size_t io_index,
                            std::chrono::milliseconds delay,
                            std::function<void()> cb) noexcept
{
    if (!m_impl || !m_impl->pool || !m_impl->pool->running() ||
        delay.count() <= 0 || !cb) {
        return RuntimeTimer{};
    }
    try {
        const std::size_t count = m_impl->pool->size();
        const std::size_t idx = (count == 0) ? 0 : (io_index % count);
        std::shared_ptr<RuntimeTimer::Impl> impl =
            std::make_shared<RuntimeTimer::Impl>(m_impl->pool, idx, false);
        impl->arm(delay, std::move(cb));
        return RuntimeTimer(std::move(impl));
    } catch (...) {
        return RuntimeTimer{};
    }
}

RuntimeTimer Runtime::every(std::size_t io_index,
                            std::chrono::milliseconds interval,
                            std::function<void()> cb) noexcept
{
    if (!m_impl || !m_impl->pool || !m_impl->pool->running() ||
        interval.count() <= 0 || !cb) {
        return RuntimeTimer{};
    }
    try {
        const std::size_t count = m_impl->pool->size();
        const std::size_t idx = (count == 0) ? 0 : (io_index % count);
        std::shared_ptr<RuntimeTimer::Impl> impl =
            std::make_shared<RuntimeTimer::Impl>(m_impl->pool, idx, true);
        impl->arm(interval, std::move(cb));
        return RuntimeTimer(std::move(impl));
    } catch (...) {
        return RuntimeTimer{};
    }
}

bool Runtime::is_io_thread() const noexcept
{
    return m_impl != nullptr && m_impl->pool != nullptr &&
           m_impl->pool->is_io_thread();
}

RuntimeTimer::RuntimeTimer(std::shared_ptr<Impl> impl) noexcept
    : m_impl(std::move(impl))
{
}

RuntimeTimer::~RuntimeTimer() = default;

void RuntimeTimer::cancel() noexcept
{
    if (m_impl) {
        m_impl->cancel();
    }
}

bool RuntimeTimer::running() const noexcept
{
    return m_impl && m_impl->pool != nullptr &&
           m_impl->pool->running() &&
           m_impl->active.load(std::memory_order_acquire);
}

// =============================================================================
//  进程级默认运行时
// =============================================================================

namespace {

/// 默认运行时创建后记下池指针（只写一次）。退出兜底只碰这个指针 ——
/// 它是**永不销毁**的池对象，所以静态析构阶段访问也安全。
std::atomic<IoPool*> g_default_pool{nullptr};

/// 退出兜底：用户忘了调 `netmech::shutdown()` 时，进程正常退出前尽力停线程。
///
/// 为什么用"静态对象析构"而不是 `std::atexit`：
///  - 静态对象析构由 `__cxa_atexit` 登记，**带 DSO 句柄**：共享库被卸载时
///    会先跑它，不会出现"库已卸载、atexit 还在跑库代码"的崩溃；
///  - 本对象在装载时构造，因此在应用自己的静态对象**之后**析构 ——
///    先让应用收尾，再停线程。
///
/// 注意：它**不**代替 `netmech::shutdown()`。默认运行时是进程级、io_context
/// 永不销毁；退出期 io 线程与应用静态析构并发这件事仍然由调用方负责
/// （在退出前 `close()` 该关的对象）。这里只保证"线程会被 join 掉"。
struct DefaultRuntimeExitGuard {
    ~DefaultRuntimeExitGuard()
    {
        IoPool* pool = g_default_pool.load(std::memory_order_acquire);
        if (pool == nullptr) {
            return;   // 默认运行时从未被使用：不创建、不打扰
        }
        pool->stop_all();
        pool->join_threads();
    }
};

/// 装载时构造，退出时析构（见上）。
DefaultRuntimeExitGuard g_default_runtime_exit_guard;

} // namespace

Runtime& default_runtime()
{
    // 包住 IoPool::global()（即 initialize()/shutdown() 一直管理的那一个）。
    // 故意不释放：默认运行时与进程同寿。
    static Runtime* const instance = []() -> Runtime* {
        IoPool& pool = IoPool::global();
        g_default_pool.store(&pool, std::memory_order_release);   // 退出兜底用
        Runtime::Impl* impl = new Runtime::Impl(&pool);
        return new Runtime(impl);
    }();
    return *instance;
}

namespace detail {

std::shared_ptr<Runtime> default_runtime_handle() noexcept
{
    // no-op deleter：默认运行时是进程级的，库内对象持有它只为"取池"，
    // 不应该（也无法）延长它的生命周期。
    static const std::shared_ptr<Runtime> handle(&default_runtime(), [](Runtime*) {});
    return handle;
}

} // namespace detail

// =============================================================================
//  内部访问器
// =============================================================================

IoPool* Runtime::pool_ptr() const noexcept
{
    return (m_impl != nullptr) ? m_impl->pool : nullptr;
}

IoPool& detail::runtime_pool(Runtime& rt) noexcept
{
    return *rt.pool_ptr();
}

// =============================================================================
//  兼容旧 API 的两个全局函数（实现不变，语义见 common.hpp）
// =============================================================================

bool initialize(std::size_t io_threads) noexcept
{
    // 语义：只登记默认运行时的线程数，真正建池推迟到第一次取用。
    return IoPool::initialize(io_threads);
}

void shutdown() noexcept
{
    // 兑现 common.hpp 的"停掉全部 io 线程并 join"。
    // context 本身不销毁（进程级），此后对已存在对象的析构仍然安全。
    IoPool::global().stop_all();
    IoPool::global().join_threads();
}

} // namespace netmech
