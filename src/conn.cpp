// =============================================================================
//  netmech - Conn 实现
// =============================================================================
//  文件    : src/conn.cpp
//  用途    : public Conn 门面 + 内部状态机实现。设计要点见 conn_state.hpp。
//  编码    : UTF-8
//
//  ★ 本文件必须守住的不变量（验收点）
//  -----------------------------------
//  [V1] 所有进入用户代码的位置都经过 invoke_user / invoke_void
//       （异常绝不逃逸到 io_context，防止 std::terminate）。
//  [V2] 所有回调都在本 Conn 所在的 io 线程上串行执行。
//  [V3] 一次 async_* 返回 true ⇔ 恰好调用一次回调；返回 false ⇒ 绝不调用。
//  [V4] close() 幂等；关闭时把未完成的读/写全部以非 0 错误码回调一次。
//  [V5] 发起 IO 的判断只依赖显式 in_flight 标记，不依赖队列长度。
//  [V6] 用户回调**一律在内部状态更新完成之后**派发：回调里重入 async_* 永远
//       看到一致状态。
//  [V7] 回调过程中可能发生 close()（用户主动或内部错误），因此每次派发前后
//       都要检查 closed。
//
//  ★ "受理返回 true 但随后立刻被 close" 的处理
//  -------------------------------------------
//  公共头约定：返回 true ⇒ 回调恰好一次；返回 false ⇒ 回调绝不发生。
//  受理与 io 线程执行之间可能插入 close()，此时投递的 lambda 仍会执行，
//  由 `do_close` 统一把投递队列里的请求以非 0 错误码回调一次 —— 满足 [V3]。
// =============================================================================
#include "netmech_srcpch.hpp"
#include <cstdio>
#include <array>
#include <atomic>
#include <optional>
#include <functional>
#include <memory>
#include <vector>
#include <deque>
#include <mutex>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <system_error>
#include <utility>

#include "conn_state.hpp"
#include "stats_internal.hpp"
#include "address_internal.hpp"

#include "netmech/conn.hpp"
#include "netmech/common.hpp"
#include "io_pool.hpp"

namespace netmech {

namespace {
/// 一批最多合并几笔写请求（缓冲序列长度由 Transport 接口定义）。
constexpr std::size_t kMaxWriteBatch = kMaxIoBatch;
/// 一批最多提交多少字节（限制单次系统调用的数据量，避免长尾延迟）。
constexpr std::size_t kMaxWriteBatchBytes = 64 * 1024;
} // namespace


namespace {

/// 把 close 原因归一化为非 0 错误码（保证关闭时回调能看到非 0）。
error_code_t normalize_close_error(const error_code_t& ec) noexcept
{
    if (ec) {
        return ec;
    }
    return asio::error::operation_aborted;
}

} // namespace

// =============================================================================
// Conn::Impl：构造/析构与通用投递
// =============================================================================

Conn::Impl::Impl(TransportPtr&& tr,
                             io_context_t& ioc,
                             IoPool& pool_in,
                             std::weak_ptr<Conn> owner_in,
                             endpoint_id_t ep_id,
                             endpoint_t local,
                             endpoint_t remote,
                             std::shared_ptr<void> user_ctx)
    : pool(&pool_in)
    , transport(std::move(tr))
    , id(ep_id)
    , local_addr(local)
    , remote_addr(remote)
    , owner(std::move(owner_in))
    , user_context(std::move(user_ctx))
    , hs_timer(ioc)
    , recv_ka(ioc)
    , send_ka(ioc)
{
}

Conn::Impl::~Impl()
{
    // 走到这里说明所有**在途异步操作**都已结束。
    //
    // ★ 析构顺序的约束（关键）：
    //   `socket` 与两个 timer 的析构都会**访问它们所属的 io_context**。
    //   若此刻 io_context 已被 stop 或已开始析构，就是"在销毁 A 的过程中
    //   依赖 A" —— 表现为退出期 0xC0000005。
    //   因此这里先关闭 socket / 取消定时器，但**不**做任何阻塞等待：
    //   IO 对象（socket、两个 timer）与 `pool` 的析构顺序由成员声明顺序
    //   决定（`pool` 声明在 socket 之前 ⇒ 析构时先析构 recv_ka/send_ka、
    //   再析构 socket、最后 pool）。只要保证"先丢弃 Conn 的强引用、
    //   再拆 io 池"，socket 的析构就发生在 io_context 存活期间。
    error_code_t ignored;
    recv_ka.timer.cancel(ignored);
    send_ka.timer.cancel(ignored);
    hs_timer.cancel(ignored);
    // 兜底关闭（正常路径已在 do_close 里关过；这里只处理"没走到 do_close"的情况）。
    // 同样尊重 linger_zero，理由见 do_close 里的注释。
    if (transport) {
        transport->close(/*graceful=*/!linger_zero);
    }

    // 兜底摘除：若某个路径没能走到 do_close（理论上不应发生），这里保证
    // Mechanism 的连接表不会残留一个已失效的 id（否则 endpoint_count()
    // 会永久偏大）。fire_unregister 自身幂等。
    fire_unregister();
}

std::shared_ptr<Conn::Impl> Conn::Impl::self_ref() noexcept
{
    try {
        return shared_from_this();
    } catch (...) {
        return std::shared_ptr<Conn::Impl>();
    }
}

std::shared_ptr<Conn> Conn::Impl::public_self() const noexcept
{
    try {
        return owner.lock();
    } catch (...) {
        return std::shared_ptr<Conn>();
    }
}

void Conn::Impl::post(std::function<void()> fn)
{
    if (!fn || !transport) {
        return;
    }
    asio::post(transport->get_executor(), [fn = std::move(fn)]() mutable {
        try {
            fn();
        } catch (...) {
            // 内部任务本身不会抛；这是最后一道防线，绝不 terminate。
        }
    });
}

// =============================================================================
// 写：受理 / 排队 / 泵 / 完成
// =============================================================================

std::error_code Conn::Impl::accept_write(ConstBuf buf)
{
    if (buf.data == nullptr || buf.size == 0) {
        return make_boost_error_code(NetErrc::invalid_argument);
    }

    WriteQueue::Request req;
    req.buf   = std::move(buf);
    req.bytes = req.buf.size;
    return enqueue_write_request(std::move(req));
}

std::error_code Conn::Impl::accept_write_parts(const ConstBuf* parts, std::size_t count)
{
    if (parts == nullptr || count == 0) {
        return make_boost_error_code(NetErrc::invalid_argument);
    }
    if (!scatter_write_supported.load(std::memory_order_acquire)) {
        // 没有安装 WritePartsHandler：调用方用错了 API，明确拒绝而不是受理后
        // 让回调无处可去。
        return make_boost_error_code(NetErrc::invalid_argument);
    }

    // 先在调用线程完成全部校验与拷贝，再进入配额/投递临界区。这样可以保证
    // "返回 true / 空 error_code" 时请求对象已经完整、不再依赖调用方内存。
    std::size_t total = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const ConstBuf& part = parts[i];
        if (part.size > 0 && part.data == nullptr) {
            return make_boost_error_code(NetErrc::invalid_argument);
        }
        if (part.size > (std::numeric_limits<std::size_t>::max)() - total) {
            return make_boost_error_code(NetErrc::invalid_argument);
        }
        total += part.size;
    }
    if (total == 0) {
        return make_boost_error_code(NetErrc::invalid_argument);
    }

    WriteQueue::Request req;
    try {
        if (count <= WriteQueue::Request::kInlineParts) {
            for (std::size_t i = 0; i < count; ++i) {
                req.inline_parts[i] = parts[i];
            }
        } else {
            req.heap_parts = std::make_unique<std::vector<ConstBuf>>();
            req.heap_parts->assign(parts, parts + count);
        }
    } catch (...) {
        // 拷贝描述符失败：未受理、未占用配额；按通用内存不足返回。
        return make_boost_error_code(NetErrc::not_enough_memory);
    }
    req.part_count = count;
    req.bytes      = total;
    req.scatter    = true;
    return enqueue_write_request(std::move(req));
}

std::error_code Conn::Impl::enqueue_write_request(WriteQueue::Request&& req)
{
    const std::size_t bytes = req.bytes;

    if (closing.load(std::memory_order_acquire)) {
        return make_boost_error_code(NetErrc::link_closed);
    }

    // 关键临界区：配额预留与"投递到 io_context 的排队顺序"在**同一把锁**内完成。
    // 这样并发调用者之间的 FIFO 顺序被确定，且 `write()` 能同步返回准确结果。
    std::lock_guard<std::mutex> lock(quota_mutex);

    // 锁内复查 closing：close 会把 closed 置位后再加本锁清账，因此这里看到
    // false 就意味着 close 还没开始清账，本次受理有效。
    if (closing.load(std::memory_order_acquire)) {
        return make_boost_error_code(NetErrc::link_closed);
    }

    const bool over_bytes = (limit_bytes != 0) &&
                            (reserved_bytes > limit_bytes ||
                             bytes > limit_bytes - reserved_bytes);
    const bool over_count = (limit_count != 0) &&
                            (reserved_count >= limit_count);
    if (over_bytes || over_count) {
        ++queue_full_rejections;   // 只统计"因队列上限"，关闭/非法参数不计
        return make_boost_error_code(NetErrc::buffer_full);   // **不断链**
    }

    reserved_bytes += bytes;
    ++reserved_count;

    try {
        if (!write_pump_scheduled) {
            // 先投递唤醒、后入队：on_write_wake 需要拿 quota_mutex 才能摘 inbox，
            // 而本线程尚未释放锁，因此它不可能在请求入队前看到空队列而提前退出。
            // 这样 post 抛异常时请求尚未进 inbox，仍能按"未受理"回滚配额。
            //
            // ★ 强自持：任务捕获 Impl 的强引用 → 连接活到任务执行。
            std::shared_ptr<Conn::Impl> state = self_ref();
            if (!state) {
                reserved_bytes -= bytes;
                --reserved_count;
                return make_boost_error_code(NetErrc::link_closed);
            }
            asio::post(transport->get_executor(),
                       [impl = std::move(state)]() mutable {
                           impl->on_write_wake();
                       });
            write_pump_scheduled = true;
        }

        // 请求先进入 inbox，由唯一的 on_write_wake 搬到 writes.pending；同一批
        // 写入共享一次唤醒，而不是每笔 write 各 post 一个 do_accept_write 任务。
        // Request 的 owner 引用计数保留到回调，缓冲生命周期语义不变。
        write_inbox.push_back(std::move(req));

        // 峰值只在请求**真正入队**后记录（配额与入队在同一把锁内）。
        if (static_cast<std::uint64_t>(reserved_count) > peak_reserved_requests) {
            peak_reserved_requests = static_cast<std::uint64_t>(reserved_count);
        }
        if (static_cast<std::uint64_t>(reserved_bytes) > peak_reserved_bytes) {
            peak_reserved_bytes = static_cast<std::uint64_t>(reserved_bytes);
        }
    } catch (...) {
        // 投递/入队失败：回滚配额，按未受理返回。
        reserved_bytes -= bytes;
        --reserved_count;
        return make_boost_error_code(NetErrc::link_closed);
    }
    return error_code_t{};
}

void Conn::Impl::do_accept_write(WriteQueue::Request req)
{
    if (closing.load(std::memory_order_acquire)) {
        // 受理后、执行前被 close：仍须恰好一次通知（[V3]）。这笔请求已受理、
        // 会收到一次完成回调，因此也计入 write_requests；并先归还它占的配额，
        // 让回调里看到的队列快照不再把它算作“未完成”。
        write_requests.fetch_add(1, std::memory_order_relaxed);
        release_send_quota(req.bytes);
        notify_write_request(normalize_close_error(close_reason), req, std::size_t{0});
        return;
    }

    writes.push(std::move(req));
    write_requests.fetch_add(1, std::memory_order_relaxed);
    pump_write();
}

void Conn::Impl::on_write_wake()
{
    // 一次唤醒把 inbox 当前已入队的全部请求搬到 io 线程私有队列。
    // 摘取 + 清 scheduled 都在 quota_mutex 内：生产者若在之后入队，会看到
    // scheduled=false 并 post 下一次唤醒；若在之前入队，则被本次 swap 一并带走。
    std::deque<WriteQueue::Request> batch;
    {
        std::lock_guard<std::mutex> lock(quota_mutex);
        batch.swap(write_inbox);
        write_pump_scheduled = false;
    }

    for (auto& req : batch) {
        do_accept_write(std::move(req));
    }
}

void Conn::Impl::pump_write()
{
    // 显式状态机：`in_flight` 为真说明有一批在飞，不再发起；队列空则无事可做。
    // **绝不使用"队列长度==1"之类的隐式判据**（[V5]，旧实现 A-03 的根因）。
    if (writes.in_flight || writes.empty()) {
        return;
    }
    if (closing.load(std::memory_order_acquire)) {
        return;
    }

    // ---- 批量组装：队首连续若干笔，合成一个 buffer sequence ----
    //
    // 为什么值得这么做：小包高频场景下，每笔一次系统调用的开销（~2–5 μs）
    // 会直接吃掉吞吐。合并成一次 writev/WSASend 后，系统调用次数降一个量级。
    //
    // 截断规则：最多 kMaxWriteBatch 个**缓冲段**、且累计不超过
    // kMaxWriteBatchBytes（队首第一笔除外）。后者的作用是限制单次提交的数据量，
    // 避免队首几笔特别大时形成长尾延迟。
    //
    // 散集写的一笔可能包含多个缓冲段：一段写完不代表这一笔完成；只有整笔的
    // 全部字节都交付内核后才出队并回调一次。因此本函数按"段"切批、按"请求"
    // 归因，两者不能混为一谈。
    std::array<asio::const_buffer, kMaxWriteBatch> bufs{};
    std::size_t count = 0;      ///< 已装入的缓冲段数
    std::size_t total = 0;

    for (const auto& req : writes.pending) {
        if (count == kMaxWriteBatch) {
            break;
        }
        const std::size_t left = req.bytes - req.sent;
        if (left == 0) {
            continue;   // 已写完（理论上不该出现，防御）
        }
        if (count > 0 && total + left > kMaxWriteBatchBytes) {
            break;
        }
        if (!req.scatter) {
            bufs[count++] = asio::const_buffer(
                static_cast<const std::uint8_t*>(req.buf.data) + req.sent, left);
            total += left;
            continue;
        }

        // 散集请求：从 sent 指向的逻辑偏移开始，逐个 part 装入剩余部分。
        std::size_t skip = req.sent;
        bool truncated = false;
        const ConstBuf* const parts = req.parts_data();
        for (std::size_t i = 0; i < req.part_count; ++i) {
            const ConstBuf& part = parts[i];
            if (skip >= part.size) {
                skip -= part.size;
                continue;
            }
            const std::size_t offset = skip;
            skip = 0;
            const std::size_t segment = part.size - offset;
            if (segment == 0) {
                continue;
            }
            if (count == kMaxWriteBatch) {
                truncated = true;   // 这一段没装下：本请求只提交了前缀
                break;
            }
            bufs[count++] = asio::const_buffer(
                static_cast<const std::uint8_t*>(part.data) + offset, segment);
            total += segment;
        }
        if (truncated) {
            break;                  // 当前请求未装完，后续请求不能再插到它前面
        }
    }
    if (count == 0) {
        return;
    }

    writes.in_flight = true;
    write_batches.fetch_add(1, std::memory_order_relaxed);

    try {
        // ★ 强自持：完成处理捕获 Impl 的强引用。
        std::shared_ptr<Conn::Impl> self = self_ref();
        if (!self) {
            writes.in_flight = false;
            return;
        }
        // ★ 这里必须把 `bufs` **当成 buffer sequence** 传进去，
        //   不能写 `asio::buffer(bufs.data(), count)` —— 那会构造一个
        //   "指向 const_buffer 数组的字节视图"（把 count 当字节数），
        //   发出去的就是 buffer 对象自身的内存，接收端全是乱码。
        //   数组里未使用的元素是零长度 buffer，asio 会自动跳过。
        //
        //   bufs 必须活到完成回调：按值捕获（16 × 16B，无堆分配）。
        transport->async_write(
            bufs,
            [impl = std::move(self), bufs](const error_code_t& ec, std::size_t n) mutable {
                (void)bufs;   // 仅为延长生命周期，不参与计算
                impl->handle_write_done(ec, n);
            });
    } catch (...) {
        // 发起失败（socket 已失效等）：按一次"写失败"走统一错误路径。
        // ★ 不要在这里清 in_flight —— 交给 handle_write_done 收尾。
        handle_write_done(asio::error::bad_descriptor, std::size_t{0});
    }
}

void Conn::Impl::handle_write_done(const error_code_t& ec, std::size_t n)
{
    if (!writes.in_flight) {
        return;   // 防御：状态不一致时直接忽略
    }
    writes.in_flight = false;

    // ---- 按字节数逐笔归因 ----
    //
    // 一次 async_write 只回调一次，n 是**这次系统调用实际交付内核的总字节数**。
    // 队列按 FIFO 顺序被依次填满，所以从队首开始扣 n：
    //   · 某一笔的剩余量 ≤ 剩余 n → 这一笔完整写完，出队并记录
    //   · 否则 → 这一笔只写出一部分，推进 `sent`，下次从断点续传
    //
    // 归因必须是"逐笔"的：契约要求发了几笔就回调几次，不能合并成一次回调 ——
    // 否则调用方无法知道哪块缓冲可以释放。
    std::vector<WriteQueue::Request> finished;

    std::size_t remaining = n;
    while (!writes.pending.empty() && remaining > 0) {
        WriteQueue::Request& front = writes.pending.front();
        const std::size_t left = front.bytes - front.sent;
        if (remaining >= left) {
            remaining -= left;
            finished.push_back(std::move(front));
            writes.pending.pop_front();
        } else {
            front.sent += remaining;
            remaining = 0;
            break;
        }
    }

    // 配额与统计：只按"完整写完"的笔计（部分写的那笔仍占着配额）。
    for (const auto& req : finished) {
        release_send_quota(req.bytes);
        bytes_written.fetch_add(static_cast<std::uint64_t>(req.bytes), std::memory_order_relaxed);
        detail::stats_on_write(static_cast<std::uint64_t>(req.bytes));
        if (req.bytes > 0) {
            send_ka.progressed.store(true, std::memory_order_release);
        }
    }

    const bool was_closed = closing.load(std::memory_order_acquire);

    // ---- 逐笔回调：发了几笔就回调几次（契约"受理即恰好一次"）----
    for (auto& req : finished) {
        if (was_closed) {
            notify_write_request(normalize_close_error(close_reason), req, req.bytes);
        } else {
            notify_write_request(std::error_code{}, req, req.bytes);
        }
    }

    // 出错 → 关闭（关闭流程会把队列里剩余请求统一以错误归还）
    if (ec) {
        if (!closing.load(std::memory_order_acquire)) {
            fail_connection(ec);
        }
        return;
    }

    // 未出错 → 队列里还有货就继续泵
    if (!closing.load(std::memory_order_acquire)) {
        pump_write();
    }
}

void Conn::Impl::notify_write(const error_code_t& ec, const ConstBuf& buf,
                                  std::size_t n) noexcept
{
    if (!handler || !handler_inited) {
        // 退休快照兜底：handler 已释放，但这笔写是"已受理"的，必须回一次。
        if (retired_handler) {
            std::shared_ptr<ConnHandler> h = retired_handler;
            invoke_void([&] { h->on_write(ec, buf, n); });
        }
        return;
    }
    // 复制一份强引用：回调里若打开新的写，不会影响本次调用。
    std::shared_ptr<ConnHandler> h = handler;
    try {
        h->on_write(ec, buf, n);
    } catch (...) {
        // 契约要求回调不抛异常；这里兜底，避免异常穿过 io 线程。
    }
}

void Conn::Impl::notify_write_request(const error_code_t& ec,
                                      const WriteQueue::Request& req,
                                      std::size_t n) noexcept
{
    if (!req.scatter) {
        notify_write(ec, req.buf, n);
        return;
    }
    notify_write_parts(ec, req, n);
}

void Conn::Impl::notify_write_parts(const error_code_t& ec,
                                    const WriteQueue::Request& req,
                                    std::size_t n) noexcept
{
    // 与 notify_write 相同的强引用/退休快照规则：回调对象必须活到本次调用结束。
    std::shared_ptr<ConnHandler> h;
    if (handler && handler_inited) {
        h = handler;
    } else if (retired_handler) {
        h = retired_handler;
    }
    if (!h) {
        return;
    }

    WritePartsHandler* sink = h->write_parts_handler();
    if (sink == nullptr) {
        // 设计上 accept_write_parts 已在受理前确认能力；走到这里说明 handler
        // 自身违反契约（只能返回稳定 sink）。不回调未知对象，避免越界。
        return;
    }

    WriteView view;
    view.parts = req.parts_data();
    view.count = req.part_count;
    try {
        sink->on_write_parts(ec, view, n);
    } catch (...) {
        // 回调契约：不得抛出。这里兜底，异常不穿过 io 线程。
    }
}

void Conn::Impl::notify_idle(const IdleInfo& info) noexcept
{
    if (!handler || !handler_inited) {
        return;
    }
    std::shared_ptr<ConnHandler> h = handler;
    try {
        h->on_idle(info);
    } catch (...) {
        // 同上：回调不得抛异常。
    }
}

// =============================================================================
// 读：受理 / 完成
// =============================================================================

bool Conn::Impl::accept_read(Buf buf, ReadMode mode)
{
    if (buf.data == nullptr || buf.size == 0) {
        return false;                              // invalid_argument
    }
    if (closing.load(std::memory_order_acquire)) {
        return false;                              // link_closed
    }

    // 同一时刻只允许一笔读在途（公共契约）。CAS 保证并发调用者中只有一个成功。
    bool expected = false;
    if (!has_pending_read.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                 std::memory_order_acquire)) {
        return false;                              // 已有读在途
    }

    try {
        // ★ 强自持：同 accept_write（任务持有强引用 → 连接活到任务执行）。
        std::shared_ptr<Conn::Impl> state = self_ref();
        if (!state) {
            has_pending_read.store(false, std::memory_order_release);
            return false;
        }
        asio::post(transport->get_executor(),
                   [impl = std::move(state), buf, mode]() mutable {
                       impl->do_accept_read(std::move(buf), mode);
                   });
    } catch (...) {
        has_pending_read.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

void Conn::Impl::do_accept_read(Buf buf, ReadMode mode)
{
    if (closing.load(std::memory_order_acquire)) {
        has_pending_read.store(false, std::memory_order_release);
        // 受理后、执行前被 close：仍须恰好一次（[V3]）。
        notify_read(normalize_close_error(close_reason), buf, std::size_t{0});
        return;
    }

    ReadQueue::Request req;
    req.buf   = std::move(buf);
    req.exact = (mode == ReadMode::exact);
    reads.in_flight.emplace(std::move(req));

    const bool use_exact = (mode == ReadMode::exact);
    const asio::mutable_buffer wire(reads.in_flight->buf.data, reads.in_flight->buf.size);

    try {
        // ★ 强自持：完成处理捕获 Impl 的强引用（同 pump_write）。
        std::shared_ptr<Conn::Impl> self = self_ref();
        if (!self) {
            std::optional<ReadQueue::Request> failed = reads.take_in_flight();
            has_pending_read.store(false, std::memory_order_release);
            if (failed.has_value()) {
                notify_read(normalize_close_error(close_reason), failed->buf, std::size_t{0});
            }
            return;
        }
        Transport::IoHandler on_done =
            [impl = std::move(self), use_exact](const error_code_t& ec, std::size_t n) mutable {
                impl->handle_read_done(ec, n, use_exact);
            };
        if (use_exact) {
            transport->async_read_exact(wire, std::move(on_done));
        } else {
            transport->async_read_some(wire, std::move(on_done));
        }
    } catch (...) {
        // 发起失败：**取回**在途请求并以错误通知一次（已受理 ⇒ 必有通知）。
        //
        // ★ 顺序很重要：必须先 take 再 reset。早期写法先 reset()，Request 随之
        //   被销毁 → 用户的读通知被**静默丢弃**，违反"已受理 ⇒ 恰好一次"。
        std::optional<ReadQueue::Request> failed = reads.take_in_flight();
        has_pending_read.store(false, std::memory_order_release);
        if (failed.has_value()) {
            notify_read(normalize_close_error(close_reason), failed->buf, std::size_t{0});
        }
        return;
    }
}

void Conn::Impl::handle_read_done(const error_code_t& ec, std::size_t n, bool exact)
{
    (void)exact;
    if (!reads.in_flight.has_value()) {
        return;   // 关闭流程已取走槽位（通知由关闭流程负责）
    }

    // 取走在途请求：之后所有判断都基于"已出队"的确定状态（[V5]/[V6]）。
    std::optional<ReadQueue::Request> req = reads.take_in_flight();
    has_pending_read.store(false, std::memory_order_release);

    if (!ec) {
        bytes_read.fetch_add(static_cast<std::uint64_t>(n), std::memory_order_relaxed);
        detail::stats_on_read(static_cast<std::uint64_t>(n));
        if (n > 0) {
            // 只有真正读到数据才算接收方向有进展（保活语义）。
            recv_ka.progressed.store(true, std::memory_order_release);
        }
    }

    const bool was_closed = closing.load(std::memory_order_acquire);

    if (!was_closed) {
        notify_read(ec, req->buf, n);
    } else {
        notify_read(normalize_close_error(close_reason), req->buf, std::size_t{0});
    }

    // 出错 → 关闭（若用户回调里没有先行关闭）。
    if (ec) {
        if (!closing.load(std::memory_order_acquire)) {
            fail_connection(ec);
        }
    }
}

void Conn::Impl::notify_read(const error_code_t& ec, const Buf& buf,
                                 std::size_t n) noexcept
{
    if (!handler || !handler_inited) {
        if (retired_handler) {
            std::shared_ptr<ConnHandler> h = retired_handler;
            invoke_void([&] { h->on_read(ec, buf, n); });
        }
        return;
    }
    std::shared_ptr<ConnHandler> h = handler;
    try {
        h->on_read(ec, buf, n);
    } catch (...) {
        // 契约要求回调不抛异常；这里兜底，避免异常穿过 io 线程。
    }
}

// =============================================================================
// 保活
// =============================================================================

// -----------------------------------------------------------------------------
//  保活投递
// -----------------------------------------------------------------------------
//  ★ 这四处曾经只捕获裸 `this`（Impl*），存在 UAF 窗口：
//    任务入队后、执行前，`Impl` 可能因用户释放 Conn 而析构，
//    任务执行时解引用已释放的 Impl。
//
//    `Impl::post()` 本身不持有 Impl 的 shared_ptr（它只持有 std::function），
//    所以必须由**调用方**保证存活。
//
//    修复：任务捕获 Impl 的**强引用**，把它的生命延长到任务执行完毕。
//    这样保活配置**不会因为"连接恰好先没了"而丢失**。
// -----------------------------------------------------------------------------

void Conn::Impl::post_keepalive_recv(std::chrono::milliseconds delay,
                                        std::chrono::milliseconds interval,
                                        std::uint32_t max_miss)
{
    // ★ 强自持：任务捕获 Impl 的**强引用** —— 保活配置一定生效，
    //   不会因为"连接恰好先没了"而丢失。
    std::shared_ptr<Conn::Impl> self = self_ref();
    if (!self) {
        return;
    }
    post([impl = std::move(self), delay, interval, max_miss]() mutable {
        impl->do_apply_recv_keepalive(delay, interval, max_miss);
    });
}

void Conn::Impl::post_keepalive_recv_disable()
{
    std::shared_ptr<Conn::Impl> self = self_ref();
    if (!self) {
        return;
    }
    post([impl = std::move(self)]() mutable {
        impl->do_disable_recv_keepalive();
    });
}

void Conn::Impl::post_keepalive_send(std::chrono::milliseconds delay,
                                        std::chrono::milliseconds interval,
                                        std::uint32_t max_miss)
{
    std::shared_ptr<Conn::Impl> self = self_ref();
    if (!self) {
        return;
    }
    post([impl = std::move(self), delay, interval, max_miss]() mutable {
        impl->do_apply_send_keepalive(delay, interval, max_miss);
    });
}

void Conn::Impl::post_keepalive_send_disable()
{
    std::shared_ptr<Conn::Impl> self = self_ref();
    if (!self) {
        return;
    }
    post([impl = std::move(self)]() mutable {
        impl->do_disable_send_keepalive();
    });
}

void Conn::Impl::do_apply_recv_keepalive(std::chrono::milliseconds delay,
                                            std::chrono::milliseconds interval,
                                            std::uint32_t max_miss)
{
    // 非法参数（interval <= 0 / max_miss == 0 / delay < 0）静默忽略，保持原状。
    if (interval.count() <= 0 || max_miss == 0 || delay.count() < 0) {
        return;
    }
    if (closing.load(std::memory_order_acquire)) {
        return;
    }

    // 显式复位全部状态（旧实现 m_hasRecvData / m_recvTimeCurCnt 漏清零 → B-13）。
    recv_ka.reset();
    recv_ka.active = true;
    recv_ka.delay = delay;
    recv_ka.interval = interval;
    recv_ka.max_miss = max_miss;
    recv_ka.miss = 0;

    error_code_t ignored;
    recv_ka.timer.cancel(ignored);

    // 首拍 = delay + interval（与旧实现语义一致：delay 之后按 interval 检查）。
    recv_ka.timer.expires_after(delay + interval);
    const std::uint64_t gen = recv_ka.generation;
    // ★ 强自持：定时器回调捕获 Impl 的**强引用** —— 连接活到这一拍结束。
    std::shared_ptr<Conn::Impl> self = self_ref();
    if (!self) {
        return;
    }
    recv_ka.timer.async_wait([impl = std::move(self), gen](const error_code_t& ec) mutable {
        impl->on_recv_keepalive_tick(ec, gen);
    });
}

void Conn::Impl::do_disable_recv_keepalive()
{
    if (!recv_ka.active) {
        return;
    }
    recv_ka.reset();                        // 显式复位（含代次自增）
    error_code_t ignored;
    recv_ka.timer.cancel(ignored);
}

void Conn::Impl::do_apply_send_keepalive(std::chrono::milliseconds delay,
                                            std::chrono::milliseconds interval,
                                            std::uint32_t max_miss)
{
    // 参数非法（interval <= 0 / delay < 0 / max_miss == 0）时静默忽略，保持原状。
    if (interval.count() <= 0 || delay.count() < 0 || max_miss == 0) {
        return;
    }
    if (closing.load(std::memory_order_acquire)) {
        return;
    }

    send_ka.reset();
    send_ka.active = true;
    send_ka.delay = delay;
    send_ka.interval = interval;
    send_ka.max_miss = max_miss;

    error_code_t ignored;
    send_ka.timer.cancel(ignored);
    send_ka.timer.expires_after(delay + interval);
    const std::uint64_t gen = send_ka.generation;
    // ★ 强自持：同 recv 侧。
    std::shared_ptr<Conn::Impl> self = self_ref();
    if (!self) {
        return;
    }
    send_ka.timer.async_wait([impl = std::move(self), gen](const error_code_t& ec) mutable {
        impl->on_send_keepalive_tick(ec, gen);
    });
}

void Conn::Impl::do_disable_send_keepalive()
{
    if (!send_ka.active) {
        return;
    }
    send_ka.reset();
    error_code_t ignored;
    send_ka.timer.cancel(ignored);
}

void Conn::Impl::on_recv_keepalive_tick(const error_code_t& ec, std::uint64_t gen)
{
    if (ec) {
        // operation_aborted = 被 disable/close/重新 enable 取消：正常退出，不重排。
        return;
    }
    if (!recv_ka.active || recv_ka.generation != gen) {
        return;                              // 旧代次的等待，忽略（B-14）
    }
    if (closing.load(std::memory_order_acquire)) {
        return;
    }

    // 每拍**无条件消费**"本拍内是否收到数据"标志：判断与清零合成一步（B-13）。
    const bool progressed = recv_ka.progressed.exchange(false, std::memory_order_acq_rel);
    if (progressed) {
        recv_ka.miss = 0;
    } else {
        ++recv_ka.miss;

        // 分级预警：**每一拍未通过都通知**，最后一拍之后才断链。
        if (recv_ka.max_miss != 0) {
            IdleInfo info;
            info.kind   = IdleKind::recv;
            info.missed = recv_ka.miss;
            info.limit  = recv_ka.max_miss;
            notify_idle(info);

            if (recv_ka.miss >= recv_ka.max_miss) {
                if (!closing.load(std::memory_order_acquire)) {
                    fail_connection(make_boost_error_code(NetErrc::keepalive_timeout));
                }
                return;
            }
        }
    }

    // 重排下一拍：相对时间（expires_after），不补拍、不受系统时钟影响（B-14）。
    recv_ka.timer.expires_after(recv_ka.interval);
    // ★ 强自持：同 recv 侧（续拍）。
    std::shared_ptr<Conn::Impl> self = self_ref();
    if (!self) {
        return;
    }
    recv_ka.timer.async_wait([impl = std::move(self), gen](const error_code_t& ec2) mutable {
        impl->on_recv_keepalive_tick(ec2, gen);
    });
}

void Conn::Impl::on_send_keepalive_tick(const error_code_t& ec, std::uint64_t gen)
{
    if (ec) {
        return;
    }
    if (!send_ka.active || send_ka.generation != gen) {
        return;
    }
    if (closing.load(std::memory_order_acquire)) {
        return;
    }

    const bool progressed = send_ka.progressed.exchange(false, std::memory_order_acq_rel);
    if (progressed) {
        send_ka.miss = 0;
    } else {
        ++send_ka.miss;

        // 与接收侧对称：每一拍未通过都通知，最后一拍之后才断链。
        if (send_ka.max_miss != 0) {
            IdleInfo info;
            info.kind   = IdleKind::send;
            info.missed = send_ka.miss;
            info.limit  = send_ka.max_miss;
            notify_idle(info);

            if (send_ka.miss >= send_ka.max_miss) {
                if (!closing.load(std::memory_order_acquire)) {
                    fail_connection(make_boost_error_code(NetErrc::keepalive_timeout));
                }
                return;
            }
        }
    }

    send_ka.timer.expires_after(send_ka.interval);
    // ★ 强自持：同 recv 侧（续拍）。
    std::shared_ptr<Conn::Impl> self = self_ref();
    if (!self) {
        return;
    }
    send_ka.timer.async_wait([impl = std::move(self), gen](const error_code_t& ec2) mutable {
        impl->on_send_keepalive_tick(ec2, gen);
    });
}

// =============================================================================
// 接管：握手 + 交棒
// =============================================================================
//
//  明文路径与 0.90 **完全一致**：establish() 同步调用 ready，不额外投递，
//  因此 on_accept / on_linkup 的时序、重入语义都没有变化 —— 这是"P0 只插
//  抽象层、不改行为"的落点。
//
//  TLS 路径多两件事：
//    1. 握手本身（带超时）；
//    2. 握手期间的并发配额（CPU 密集操作，且 1 个 io_context 只有 1 条线程）。

void Conn::Impl::establish(std::function<void()> ready)
{
    if (!ready) {
        do_close(make_boost_error_code(NetErrc::not_connected));
        return;
    }
    if (closing.load(std::memory_order_acquire) || !transport) {
        // 受理之后、执行之前就被 close()：按既有语义收敛（不交棒）。
        do_close(normalize_close_error(close_reason));
        return;
    }

    if (!transport->needs_handshake()) {
        ready();                       // 明文：同步交棒（行为与 0.90 一致）
        return;
    }

    if (acquire_handshake_slot_hook) {
        bool acquired = false;
        try {
            acquired = acquire_handshake_slot_hook();
        } catch (...) {
            acquired = false;
        }
        if (!acquired) {
            // 并发握手已达上限：立刻拒绝，不排队（排队只会把 CPU 挤得更死）。
            fail_establish(make_boost_error_code(NetErrc::tls_handshake_failed));
            return;
        }
        handshake_slot_held = true;
    }

    handshake_active = true;

    if (handshake_timeout_ms > 0) {
        std::shared_ptr<Conn::Impl> timer_self = self_ref();
        if (timer_self) {
            hs_timer.expires_after(std::chrono::milliseconds(handshake_timeout_ms));
            hs_timer.async_wait([impl = std::move(timer_self)](const error_code_t& ec) mutable {
                if (ec) {
                    return;            // 被完成路径取消
                }
                impl->on_handshake_timeout();
            });
        }
    }

    std::shared_ptr<Conn::Impl> self = self_ref();
    if (!self) {
        fail_establish(make_boost_error_code(NetErrc::not_connected));
        return;
    }
    try {
        // ★ 强自持：完成处理捕获 Impl 的强引用 —— 握手期间连接不会被回收。
        transport->async_handshake(
            [impl = std::move(self), ready = std::move(ready)](
                const error_code_t& ec) mutable {
                impl->on_handshake_done(ec, std::move(ready));
            });
    } catch (...) {
        // 发起失败（例如 socket 已失效）：按握手失败收尾，保证"恰好一次"通知。
        fail_establish(asio::error::operation_aborted);
    }
}

void Conn::Impl::on_handshake_done(const error_code_t& ec, std::function<void()> ready)
{
    if (!handshake_active) {
        return;                        // 已被超时 / 关闭路径收尾
    }
    handshake_active = false;
    {
        error_code_t ignored;
        hs_timer.cancel(ignored);
    }
    release_handshake_slot();

    if (closing.load(std::memory_order_acquire)) {
        do_close(normalize_close_error(close_reason));
        return;
    }
    if (ec) {
        fail_establish(ec);
        return;
    }
    if (ready) {
        ready();
    }
}

void Conn::Impl::on_handshake_timeout()
{
    if (!handshake_active) {
        return;
    }
    // 先关传输：挂起的 async_handshake 会以 operation_aborted 收敛，
    // 其回调看到 handshake_active 已为 false 后静默退出。
    handshake_active = false;
    if (transport) {
        transport->close(/*graceful=*/false);
    }
    release_handshake_slot();
    fail_establish(make_boost_error_code(NetErrc::tls_handshake_timeout));
}

void Conn::Impl::fail_establish(const error_code_t& ec)
{
    const error_code_t err = normalize_close_error(ec);

    handshake_active = false;
    {
        error_code_t ignored;
        hs_timer.cancel(ignored);
    }
    release_handshake_slot();

    std::shared_ptr<Linkable> lb;
    try {
        lb = linkable.lock();
    } catch (...) {
        lb = std::shared_ptr<Linkable>();
    }
    if (lb) {
        // 复制为局部变量再进嵌套 lambda：MSVC 对"外层显式捕获 + 内层 [&]
        // 引用该捕获名"会歧义解析（同 mechanism.cpp 里的说明）。
        std::shared_ptr<Linkable> keep = lb;
        const Address remote = detail::from_asio_endpoint(remote_addr);
        if (server_side) {
            invoke_void([keep, remote, err]() { keep->on_accept_failed(remote, err); });
        } else {
            invoke_void([keep, remote, err]() { keep->on_linkfail(remote, err); });
        }
    }

    // 从未交给业务：不投递 on_linkdown，handler 也从未安装。
    link_established = false;
    do_close(err);
}

void Conn::Impl::release_handshake_slot() noexcept
{
    if (!handshake_slot_held) {
        return;
    }
    handshake_slot_held = false;
    if (release_handshake_slot_hook) {
        invoke_void([this]() { release_handshake_slot_hook(); });
    }
}

// =============================================================================
// 关闭
// =============================================================================

void Conn::Impl::request_close(const error_code_t& reason) noexcept
{
    try {
        // ★ 强自持：关闭任务同时捕获 **Impl** 与**公共对象 Conn** 的强引用 ——
        //   这是"关闭流程必定执行、通知不会丢"的关键：
        //     * 抓住 Impl  → do_close 必定跑完（冲刷挂起回调 + on_fini）；
        //     * 抓住 Conn → `on_linkdown(ep)` 拿到的**一定是一个有效的
        //       Conn**。否则调用方先释放 Conn 时，公共对象会先析构，
        //       `owner.lock()` 失败 → on_linkdown 被**静默丢弃**。
        std::shared_ptr<Conn::Impl> state = self_ref();
        if (state && transport) {
            std::shared_ptr<Conn> ep = public_self();
            asio::post(transport->get_executor(),
                       [impl = std::move(state), ep = std::move(ep), reason]() mutable {
                           (void)ep;   // 保持公共对象存活到本任务结束
                           impl->do_close(reason);
                       });
            return;
        }
        do_close(reason);   // 无公共对象（异常路径）：退化为直接执行
    } catch (...) {
        // io_context 已停止：退化为在本线程直接执行（仍幂等、仍串行语义可接受）。
        do_close(reason);
    }
}

void Conn::Impl::fail_connection(const error_code_t& ec) noexcept
{
    // 任何错误都收敛到同一条关闭路径，保证 on_fini / on_linkdown 只发生一次。
    do_close(normalize_close_error(ec));
}

void Conn::Impl::do_close(const error_code_t& reason) noexcept
{
    // 幂等判据用 `closed`（流程已完成标志），而不是 `closing`（意图标志）。
    // 因为 close() 会先把 closing 置位，如果这里用 closing 判定，就会在
    // close() 之后立刻 return，导致挂起回调/on_fini/on_linkdown 全部丢失。
    if (closed.exchange(true, std::memory_order_acq_rel)) {
        return;                              // 幂等：关闭流程已执行过
    }
    detail::stats_on_close();
    closing.store(true, std::memory_order_release);
    if (!close_reason) {
        close_reason = reason;               // 首个原因胜出
    }

    // 1) 先关 socket：此后不会再有新的 IO 完成，且 on_linkdown 里再 async_*
    //    必然返回 false（不会出现旧实现"linkdown 里 send 被静默丢弃"）。
    //    先 shutdown/close 再跑回调，也避免"数据与 FIN 乱序"（A-16）。
    //
    //    ★ linger_zero=true 时必须跳过 shutdown：先 shutdown 会把 FIN 发出去，
    //      SO_LINGER{1,0} 的 RST 就发不成，端口照样进 TIME_WAIT ——
    //      也就是说这个配置项**只有在这里生效**（真正关 socket 的是这一处，
    //      ~Impl 里那次只是兜底，socket 早已关闭）。
    //
    //    ★ TLS 说明：`graceful=true` 时 TlsTransport 会**尽力**发送
    //      close_notify（一次非阻塞 SSL_shutdown），随后照常 shutdown+close。
    //      它**不等待**对端回 close_notify —— 等待是异步的，且恶意对端可以
    //      永不回应；本库 close() 的契约是"同步、noexcept、不阻塞"。
    //      因此对端可能观察到 truncation，这属于已知取舍（见 conn.hpp）。
    if (transport) {
        transport->close(/*graceful=*/!linger_zero);
    }

    // 1.5) 握手未完成就被关闭：释放配额并取消超时定时器。
    //      （挂起的 async_handshake 会因上面那次 close 以 operation_aborted
    //        收尾，on_handshake_done 里看到 handshake_active 已为 false 直接返回。）
    handshake_active = false;
    release_handshake_slot();
    {
        error_code_t hs_ignored;
        hs_timer.cancel(hs_ignored);
    }

    // 2) 取消并复位保活定时器（不依赖回调时序，显式 reset）。
    recv_ka.reset();
    send_ka.reset();
    error_code_t ignored;
    recv_ka.timer.cancel(ignored);
    send_ka.timer.cancel(ignored);

    // 2.5) on_open 返回 false / 抛异常时 handler_inited 仍为 false。旧路径里，
    //      on_open 期间受理的写请求是一个稍后才执行的 post 任务；do_close 先跑完
    //      finish_handler() 留下 retired_handler，任务随后用它派发错误回调。
    //      现在 inbox 请求会在本次 do_close 内同步冲刷，因此必须先把 handler 放进
    //      退休快照，否则 notify_write/notify_read 会因 !handler_inited 静默丢弃。
    //      （此时不调用 on_close —— on_open 未成功，契约不配平。）
    if (handler && !handler_inited) {
        retired_handler = std::move(handler);
    }

    // 3) 收集未完成的读/写请求：**必须各自被回调恰好一次**（非 0 错误码）。
    //    旧实现直接 fini() 掉队列，用户回调静默丢失。
    std::optional<ReadQueue::Request> read_req = reads.take_in_flight();
    std::deque<WriteQueue::Request>  write_reqs = writes.drain();
    {
        // 已受理但尚未被 on_write_wake 搬走的请求（inbox）。它们晚于 writes.pending
        // 中的请求被受理，因此追加到队尾以保持 FIFO。必须在 quota_mutex 内摘取：
        // 生产者也是在该锁内入队的；closing 已置位后新生产者只会得到拒绝。
        std::deque<WriteQueue::Request> inbox_batch;
        {
            std::lock_guard<std::mutex> lock(quota_mutex);
            inbox_batch.swap(write_inbox);
            write_pump_scheduled = false;
        }
        for (auto& req : inbox_batch) {
            write_reqs.push_back(std::move(req));
        }
    }
    has_pending_read.store(false, std::memory_order_release);

    const error_code_t user_ec = normalize_close_error(reason);

    // 4) 读通知（若有）：把在途缓冲连同错误码一起归还。
    if (read_req.has_value()) {
        notify_read(user_ec, read_req->buf, std::size_t{0});
    }

    // 5) 写通知：按受理顺序（FIFO）逐个归还，每个恰好一次。
    for (WriteQueue::Request& req : write_reqs) {
        // 已部分写出的那笔，把真实已发字节数带回去（不是恒为 0）
        release_send_quota(req.bytes);
        notify_write_request(user_ec, req, req.sent);
    }

    // 5.5) 此时写队列与 inbox 中的请求已全部归还；再清一次，兜底覆盖仍登记在
    //      write_pump_scheduled 下、但尚未执行的唤醒任务（它稍后只会看到空 inbox）。
    release_all_quota();

    // 6) on_close：只有 on_open 成功过的 handler 才配平调用。
    finish_handler();

    // 7) on_linkdown：只有"连接曾成功建立并交给 Linkable"的才通知。
    notify_linkdown();

    // 8) 从 Mechanism 的连接表摘除（恰好一次）。
    //    必须放在最后：此时用户可见的所有通知都已投递完毕，摘除只影响
    //    `endpoint_count()` 的计数与表内强引用，不会提前让对象析构导致
    //    上面第 4~7 步访问悬垂。
    fire_unregister();
}

void Conn::Impl::release_all_quota() noexcept
{
    std::lock_guard<std::mutex> lock(quota_mutex);
    reserved_bytes = 0;
    reserved_count = 0;
}

void Conn::Impl::release_send_quota(std::size_t bytes) noexcept
{
    std::lock_guard<std::mutex> lock(quota_mutex);
    reserved_bytes = (reserved_bytes >= bytes) ? (reserved_bytes - bytes) : 0;
    reserved_count = (reserved_count > 0) ? (reserved_count - 1) : 0;
}

void Conn::Impl::set_send_limit(std::size_t bytes, std::size_t count) noexcept
{
    std::lock_guard<std::mutex> lock(quota_mutex);
    limit_bytes = bytes;
    limit_count = count;
}

WriteQueueStats Conn::Impl::write_queue_stats() const noexcept
{
    WriteQueueStats out;
    std::lock_guard<std::mutex> lock(quota_mutex);
    out.queued_requests       = static_cast<std::uint64_t>(reserved_count);
    out.queued_bytes          = static_cast<std::uint64_t>(reserved_bytes);
    out.peak_requests         = peak_reserved_requests;
    out.peak_bytes            = peak_reserved_bytes;
    out.queue_full_rejections = queue_full_rejections;
    return out;
}

void Conn::Impl::finish_handler() noexcept
{
    if (!handler) {
        return;
    }
    std::shared_ptr<ConnHandler> h = std::move(handler);
    const bool inited = handler_inited;
    handler_inited = false;

    // ★ 留一份快照：on_open 返回 false 之前已受理的 read/write 稍后完成时，
    //   队列里那笔 request 还要有地方派发错误（否则回调静默丢失）。
    retired_handler = h;

    if (inited && h) {
        invoke_void([&h]() { h->on_close(); });
    }
}

void Conn::Impl::notify_linkdown() noexcept
{
    if (!link_established) {
        return;
    }
    link_established = false;

    std::shared_ptr<Linkable> lb;
    try {
        lb = linkable.lock();
    } catch (...) {
        lb = std::shared_ptr<Linkable>();
    }
    if (!lb) {
        return;                              // 订阅者已析构：不再投递（旧实现裸指针悬垂）
    }
    std::shared_ptr<Conn> self = public_self();
    if (!self) {
        return;
    }
    invoke_void([&lb, &self]() { lb->on_linkdown(*self); });
}

// =============================================================================
// 内部工厂
// =============================================================================
//  访问控制：`Conn::Impl` 是 public 头中的 **private 嵌套类型**，私有构造
//  只 friend `Mechanism`（私有构造）。
//  方案 A 落地后：`Conn::Impl` 的**前向声明已移到公共头 public 段**，
//  因此实现层可以合法命名该类型；`m_impl` 与私有构造函数仍然受保护。
//  唯一需要 friend 权限的是"调用私有构造函数"这一动作 —— 它只能发生在
//  `Mechanism` 的成员函数里（见 mechanism.cpp 的 Mechanism::construct_endpoint）。
//  本函数只负责：把 `shared_ptr<void>` 还原为 `shared_ptr<Conn::Impl>`，
//  再转交给那个受控入口。
//
//  ★ 重要：本函数绝不能静默失败。
//    若构造入口未就绪（例如某条创建路径绕过了 Mechanism），这里必须通过
//    `endpoint_factory_ready()` 让调用方感知，而不是返回空指针 ——
//    否则表现为"连接建立了但没有任何回调"（极难排查）。

namespace {

/// 受控构造入口（由 mechanism.cpp 定义）。
/// 返回空表示入口本身不可用（不应发生；调用方须视为失败并关闭 socket）。
using MakeFn = std::shared_ptr<Conn> (*)(std::shared_ptr<Conn::Impl>);

MakeFn g_construct_fn = nullptr;

} // namespace

void install_endpoint_factory(MakeFn fn) noexcept
{
    g_construct_fn = fn;
}

bool endpoint_factory_ready() noexcept
{
    return g_construct_fn != nullptr;
}

std::shared_ptr<Conn> MakeConnObject(std::shared_ptr<Conn::Impl> impl)
{
    const MakeFn fn = g_construct_fn;
    if (!impl || fn == nullptr) {
        return std::shared_ptr<Conn>();
    }
    return fn(std::move(impl));
}

// =============================================================================
// Conn（公共门面）
// =============================================================================

Conn::Conn(std::shared_ptr<Impl> impl) : m_impl(std::move(impl))
{
}

Conn::~Conn() = default;

std::uint64_t Conn::id() const noexcept
{
    return m_impl ? m_impl->id : detail::IdRegistry::kInvalidId;
}

Address Conn::local_address() const
{
    return m_impl ? detail::from_asio_endpoint(m_impl->local_addr) : Address{};
}

Address Conn::remote_address() const
{
    return m_impl ? detail::from_asio_endpoint(m_impl->remote_addr) : Address{};
}

std::shared_ptr<void> Conn::user_context() const noexcept
{
    return m_impl ? m_impl->user_context : std::shared_ptr<void>();
}

bool Conn::is_secure() const noexcept
{
    if (!m_impl || !m_impl->transport) {
        return false;
    }
    try {
        return m_impl->transport->is_secure();
    } catch (...) {
        return false;   // 契约：noexcept
    }
}

std::string Conn::alpn_protocol() const noexcept
{
    if (!m_impl || !m_impl->transport) {
        return std::string();
    }
    try {
        // transport 里存的是握手下完成时的快照（std::string），只读、无锁。
        return m_impl->transport->negotiated_protocol();
    } catch (...) {
        // 契约要求 noexcept：取不到就当"没协商"。
        return std::string();
    }
}

bool Conn::read(Buf buf, ReadMode mode)
{
    if (!m_impl) {
        return false;
    }
    return m_impl->accept_read(std::move(buf), mode);
}

bool Conn::write(ConstBuf buf)
{
    if (!m_impl) {
        return false;
    }
    return !m_impl->accept_write(std::move(buf));
}

bool Conn::write_parts(const ConstBuf* parts, std::size_t count)
{
    if (!m_impl) {
        return false;
    }
    return !m_impl->accept_write_parts(parts, count);
}

std::error_code Conn::try_write(ConstBuf buf)
{
    if (!m_impl) {
        return make_boost_error_code(NetErrc::not_connected);
    }
    return m_impl->accept_write(std::move(buf));
}

std::error_code Conn::try_write_parts(const ConstBuf* parts, std::size_t count)
{
    if (!m_impl) {
        return make_boost_error_code(NetErrc::not_connected);
    }
    return m_impl->accept_write_parts(parts, count);
}

WriteQueueStats Conn::write_queue_stats() const noexcept
{
    if (!m_impl) {
        return WriteQueueStats{};
    }
    return m_impl->write_queue_stats();
}

void Conn::set_send_queue_limit(std::size_t bytes, std::size_t count)
{
    if (m_impl) {
        m_impl->set_send_limit(bytes, count);
    }
}

void Conn::enable_recv_keepalive(std::chrono::milliseconds delay,
                                     std::chrono::milliseconds interval,
                                     std::uint32_t max_miss)
{
    if (m_impl) {
        m_impl->post_keepalive_recv(delay, interval, max_miss);
    }
}

void Conn::disable_recv_keepalive()
{
    if (m_impl) {
        m_impl->post_keepalive_recv_disable();
    }
}

void Conn::enable_send_keepalive(std::chrono::milliseconds delay,
                                     std::chrono::milliseconds interval,
                                     std::uint32_t max_miss)
{
    if (m_impl) {
        m_impl->post_keepalive_send(delay, interval, max_miss);
    }
}

void Conn::disable_send_keepalive()
{
    if (m_impl) {
        m_impl->post_keepalive_send_disable();
    }
}

void Conn::close() noexcept
{
    if (!m_impl) {
        return;
    }
    // 幂等：用 closing 做"意图"去重。首次调用置位并投递，后续调用直接返回。
    if (m_impl->closing.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    // ★ 关键：这里只置 closing，**不置 closed**。
    //   `closed` 由该连接 io 线程上的 do_close 置位，代表"关闭流程已执行完
    //   （挂起回调已派发、on_fini/on_linkdown 已投递）"。
    //   若在此处就把 closed 置 true，do_close 会因幂等判定直接返回，
    //   结果是挂起回调全部丢失 —— 这正是 build-test-dev 复现的 P0。
    m_impl->request_close(asio::error::operation_aborted);
}

bool Conn::is_open() const noexcept
{
    return m_impl && !m_impl->closing.load(std::memory_order_acquire);
}

void Conn::post(std::function<void()> fn, bool allow_inline) noexcept
{
    if (!m_impl || !fn || !m_impl->transport) {
        return;
    }
    auto self = m_impl;   // 持住 Impl：fn 执行前连接不会被回收
    // 与 UdpEndpoint::post 同一套语义：dispatch 在 io 线程上同步执行，
    // 否则排队。任务异常在这里兜底（V1：绝不逃逸到 io_context）。
    if (allow_inline) {
        asio::dispatch(self->transport->get_executor(),
                       [self, fn = std::move(fn)]() mutable {
                           try {
                               fn();
                           } catch (...) {
                           }
                       });
    } else {
        asio::post(self->transport->get_executor(),
                   [self, fn = std::move(fn)]() mutable {
                       try {
                           fn();
                       } catch (...) {
                       }
                   });
    }
}

std::uint64_t Conn::write_requests() const noexcept
{
    return m_impl ? m_impl->write_requests.load(std::memory_order_relaxed) : 0;
}

std::uint64_t Conn::write_batches() const noexcept
{
    return m_impl ? m_impl->write_batches.load(std::memory_order_relaxed) : 0;
}

} // namespace netmech
