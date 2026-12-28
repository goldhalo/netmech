// =============================================================================
//  bench_coro.cpp —— 回调 vs C++20 协程：单连接 echo 往返基准
// =============================================================================
//  目的：给「协程适配层有没有性能代价」一个可复现的数字，而不是感觉。
//
//  做法：
//    * 同一个进程、同一个 Runtime（2 条 io 线程）、同一台回声服务端（纯回调）；
//    * 客户端两种写法做同一件事：发一条 payload 字节消息 → 读完 echo → 再发下一条，
//      顺序 1 笔在途（最诚实的「状态机 vs 协程」对照）；
//    * 每笔记录延迟（steady_clock），统计 mean / p50 / p99、吞吐；
//    * 全局 operator new 计数器统计分配次数，换算 allocs/op；
//    * 每种模式先预热再测 rounds 轮，打印每轮与中位数。
//
//  注意：
//    * 回环延迟是微秒级，测量噪声不小；看中位数与数量级，不要抠小数位；
//    * allocs/op 是**客户端+服务端**的进程内总分配（服务端两种模式共用），
//      差值主要反映客户端写法；两种模式的差异看中位数。
//
//  用法：
//      bench_coro                 # 默认 20000 条 × 3 轮，32 字节，1 条 io 线程
//      bench_coro [messages] [rounds] [payload_bytes<=60] [io_threads]
//
//  ★ 为什么默认 io_threads=1
//    Runtime 有 N 条 io 线程时，新连接会轮询落到不同线程上：客户端与服务端
//    落在同一线程 vs 不同线程，单次往返延迟能差一个量级（跨线程唤醒 + 调度）。
//    两种客户端模式交替运行时这种「落点」会系统性偏向其中一方，不是适配层
//    开销的真实差别。固定 1 条 io 线程后两端必然同线程，才是 apples-to-apples
//    的「回调状态机 vs 协程」对照；多线程场景的额外噪声可用 io_threads=2 观察。
//    若你需要看多线程下的吞吐，请给两种模式各跑独立进程、多取几轮中位数。
// =============================================================================
#include <netmech/coro.hpp>
#include <netmech/net.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <vector>

namespace {
std::atomic<std::uint64_t> g_alloc_count{0};
} // namespace

void* operator new(std::size_t sz)
{
    g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(sz ? sz : 1)) {
        return p;
    }
    throw std::bad_alloc{};
}
void* operator new[](std::size_t sz) { return ::operator new(sz); }
void* operator new(std::size_t sz, const std::nothrow_t&) noexcept
{
    g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    return std::malloc(sz ? sz : 1);
}
void* operator new[](std::size_t sz, const std::nothrow_t& nt) noexcept
{
    return ::operator new(sz, nt);
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }

using namespace netmech;
using namespace netmech::coro;
using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;

bool wait_until(const std::function<bool()>& pred, std::chrono::milliseconds timeout)
{
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return pred();
}

// ---------------------------------------------------------------------------
// 回声服务端（纯回调；两种客户端共用）
// ---------------------------------------------------------------------------
class EchoConn final : public ConnHandler {
public:
    bool on_open(std::shared_ptr<Conn> c) override
    {
        m_conn = std::move(c);
        return m_conn->read({nullptr, m_buf.data(), m_buf.size()});
    }
    void on_read(std::error_code ec, Buf, std::size_t n) override
    {
        if (ec) {
            return;
        }
        if (!m_conn->write({nullptr, m_buf.data(), n})) {
            m_conn->close();
        }
    }
    void on_write(std::error_code ec, ConstBuf, std::size_t) override
    {
        if (ec) {
            return;
        }
        if (!m_conn->read({nullptr, m_buf.data(), m_buf.size()})) {
            m_conn->close();
        }
    }
    void on_close() override { m_conn.reset(); }

private:
    std::shared_ptr<Conn>        m_conn;
    std::array<std::uint8_t, 64> m_buf{};
};

class EchoLinkable final : public Linkable {
public:
    std::shared_ptr<ConnHandler> on_accept(Conn&) override
    {
        return std::make_shared<EchoConn>();
    }
};

struct RunResult {
    std::vector<std::uint64_t> samples_ns;
    double                     mean_ns = 0;
    double                     p50_ns = 0;
    double                     p99_ns = 0;
    double                     allocs_per_op = 0;
};

struct ClientOutcome {
    std::atomic<bool> done{false};
    RunResult         result;
};

RunResult summarize(std::vector<std::uint64_t> samples, std::uint64_t allocs)
{
    RunResult r;
    r.samples_ns = std::move(samples);
    if (r.samples_ns.empty()) {
        return r;
    }
    std::uint64_t total = 0;
    for (auto v : r.samples_ns) {
        total += v;
    }
    const auto n = static_cast<double>(r.samples_ns.size());
    r.mean_ns = static_cast<double>(total) / n;
    r.allocs_per_op = static_cast<double>(allocs) / n;
    std::sort(r.samples_ns.begin(), r.samples_ns.end());
    r.p50_ns = static_cast<double>(r.samples_ns[r.samples_ns.size() / 2]);
    r.p99_ns = static_cast<double>(r.samples_ns[(r.samples_ns.size() * 99) / 100]);
    return r;
}

// ---------------------------------------------------------------------------
// 客户端 A：回调状态机
//   on_open 发第一笔 → on_write 发读 → on_read 收齐 echo 后发下一笔……
// ---------------------------------------------------------------------------
class CallbackPingPong final : public ConnHandler {
public:
    CallbackPingPong(int n, std::string msg, std::shared_ptr<ClientOutcome> out)
        : m_n(n), m_msg(std::move(msg)), m_out(std::move(out)), m_samples(static_cast<std::size_t>(n))
    {
    }

    bool on_open(std::shared_ptr<Conn> c) override
    {
        m_conn = std::move(c);
        return send_next();
    }

    void on_write(std::error_code ec, ConstBuf, std::size_t) override
    {
        if (ec) {
            fail();
            return;
        }
        m_got = 0;
        if (!m_conn->read({nullptr, m_buf.data(), m_buf.size()})) {
            fail();
        }
    }

    void on_read(std::error_code ec, Buf, std::size_t n) override
    {
        if (ec) {
            fail();
            return;
        }
        m_got += n;
        if (m_got < m_msg.size()) {
            if (!m_conn->read({nullptr, m_buf.data() + m_got, m_buf.size() - m_got})) {
                fail();
            }
            return;
        }
        const auto now = Clock::now();
        m_samples[m_index] = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - m_t0).count());
        ++m_index;
        if (m_index >= m_n) {
            finish();
            return;
        }
        send_next();
    }

    void on_close() override
    {
        m_conn.reset();
        if (!m_out->done.load()) {
            finish();
        }
    }

private:
    bool send_next()
    {
        m_t0 = Clock::now();
        if (!m_conn->write({nullptr, m_msg.data(), m_msg.size()})) {
            fail();
            return false;
        }
        return true;
    }
    void finish()
    {
        if (m_index < m_n) {
            m_samples.resize(static_cast<std::size_t>(m_index));
        }
        m_out->result = summarize(std::move(m_samples), g_alloc_count.load());
        m_out->done.store(true, std::memory_order_release);
        if (m_conn) {
            m_conn->close();
        }
    }
    void fail() { finish(); }

    int                        m_n;
    std::string                m_msg;
    std::shared_ptr<ClientOutcome> m_out;
    std::shared_ptr<Conn>      m_conn;
    std::vector<std::uint8_t>  m_buf = std::vector<std::uint8_t>(64);
    std::vector<std::uint64_t> m_samples;
    int                        m_index = 0;
    std::size_t                m_got = 0;
    Clock::time_point          m_t0{};
};

class CallbackClientLink final : public Linkable {
public:
    CallbackClientLink(int n, std::string msg, std::shared_ptr<ClientOutcome> out)
        : m_n(n), m_msg(std::move(msg)), m_out(std::move(out))
    {
    }
    std::shared_ptr<ConnHandler> on_linkup(Conn&) override
    {
        return std::make_shared<CallbackPingPong>(m_n, m_msg, m_out);
    }

private:
    int                            m_n;
    std::string                    m_msg;
    std::shared_ptr<ClientOutcome> m_out;
};

// ---------------------------------------------------------------------------
// 客户端 B：协程（同一个协议：写 → 读齐 echo → 下一条）
// ---------------------------------------------------------------------------
task<> pingpong_body(CoroConn& c, int n, std::string msg, std::shared_ptr<ClientOutcome> out)
{
    std::vector<std::uint64_t> samples;
    samples.reserve(static_cast<std::size_t>(n));
    std::array<std::uint8_t, 64> rbuf{};
    for (int i = 0; i < n; ++i) {
        const auto t0 = Clock::now();
        auto w = co_await c.write({nullptr, msg.data(), msg.size()});
        if (w.ec) {
            break;
        }
        std::size_t got = 0;
        while (got < msg.size()) {
            auto r = co_await c.read({nullptr, rbuf.data() + got, rbuf.size() - got});
            if (r.ec) {
                break;
            }
            got += r.n;
        }
        if (got != msg.size()) {
            break;
        }
        const auto t1 = Clock::now();
        samples.push_back(static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()));
    }
    out->result = summarize(std::move(samples), g_alloc_count.load());
    out->done.store(true, std::memory_order_release);
    co_return;
}

// 一次「客户端模式运行」：connect + 等 done。返回 RunResult。
RunResult run_once(Mechanism& mech, const Address& target, bool coro_mode, int messages,
                   const std::string& msg)
{
    auto out = std::make_shared<ClientOutcome>();
    g_alloc_count.store(0, std::memory_order_relaxed);

    std::shared_ptr<Linkable> link;
    if (coro_mode) {
        link = std::make_shared<CoroLinkable>(
            [messages, msg, out](CoroConn& c) -> task<> {
                return pingpong_body(c, messages, msg, out);
            });
    } else {
        link = std::make_shared<CallbackClientLink>(messages, msg, out);
    }

    if (auto e = mech.connect(target, std::weak_ptr<Linkable>(link), 3000)) {
        std::printf("connect failed: %s\n", e.message().c_str());
        std::exit(1);
    }
    if (!wait_until([&] { return out->done.load(std::memory_order_acquire); }, 60000ms)) {
        std::printf("client run timed out\n");
        std::exit(1);
    }
    // 让服务端把这一条连接收尾，避免影响下一轮
    std::this_thread::sleep_for(30ms);
    return out->result;
}

} // namespace

int main(int argc, char** argv)
{
    int messages = 20000;
    int rounds   = 3;
    int payload  = 32;
    int threads  = 1;
    if (argc > 1) {
        messages = std::atoi(argv[1]);
    }
    if (argc > 2) {
        rounds = std::atoi(argv[2]);
    }
    if (argc > 3) {
        payload = std::atoi(argv[3]);
    }
    if (argc > 4) {
        threads = std::atoi(argv[4]);
    }
    if (messages <= 0 || rounds <= 0 || payload <= 0 || payload > 60 || threads < 1) {
        std::printf("usage: bench_coro [messages>0] [rounds>0] [payload 1..60] [io_threads>=1]\n");
        return 2;
    }
    const std::string msg(static_cast<std::size_t>(payload), 'x');

    Runtime::Options ro;
    ro.io_threads  = static_cast<std::size_t>(threads);
    std::error_code ec;
    auto rt = Runtime::create(ro, ec);
    if (!rt) {
        std::printf("Runtime::create failed: %s\n", ec.message().c_str());
        return 1;
    }
    auto mech = Mechanism::create(Mechanism::Config{}, rt);
    if (!mech) {
        std::printf("Mechanism::create failed\n");
        return 1;
    }

    auto echo_link = std::make_shared<EchoLinkable>();
    const Address wild("127.0.0.1", 0);
    if (auto e = mech->listen(wild, std::weak_ptr<Linkable>(echo_link))) {
        std::printf("listen failed: %s\n", e.message().c_str());
        return 1;
    }
    const auto bound = mech->local_address_of(wild);
    if (!bound.has_value()) {
        std::printf("no bound address\n");
        return 1;
    }

    std::printf("echo roundtrip: payload=%d bytes, messages/round=%d, rounds=%d, io_threads=%d\n",
                payload, messages, rounds, threads);

    // 预热（不计入统计）
    (void)run_once(*mech, *bound, false, 300, msg);
    (void)run_once(*mech, *bound, true, 300, msg);

    std::vector<RunResult> cb_runs;
    std::vector<RunResult> co_runs;
    for (int r = 0; r < rounds; ++r) {
        // 交替顺序减少系统性漂移
        const bool first_coro = (r % 2 != 0);
        for (int k = 0; k < 2; ++k) {
            const bool coro_mode = (k == 0) ? first_coro : !first_coro;
            RunResult res = run_once(*mech, *bound, coro_mode, messages, msg);
            if (coro_mode) {
                co_runs.push_back(res);
            } else {
                cb_runs.push_back(res);
            }
            std::printf("%-10s round %d: n=%zu mean=%7.0f ns p50=%7.0f p99=%7.0f "
                        "allocs/op=%.2f\n",
                        coro_mode ? "coroutine" : "callback", r + 1, res.samples_ns.size(),
                        res.mean_ns, res.p50_ns, res.p99_ns, res.allocs_per_op);
            std::fflush(stdout);
        }
    }

    auto print_median = [](const char* name, std::vector<RunResult>& runs) {
        auto pick = [&](auto getter) {
            std::vector<double> v;
            for (auto& x : runs) {
                if (!x.samples_ns.empty()) {
                    v.push_back(getter(x));
                }
            }
            if (v.empty()) {
                return 0.0;
            }
            std::sort(v.begin(), v.end());
            return v[v.size() / 2];
        };
        const double mean   = pick([](const RunResult& x) { return x.mean_ns; });
        const double p50    = pick([](const RunResult& x) { return x.p50_ns; });
        const double p99    = pick([](const RunResult& x) { return x.p99_ns; });
        const double allocs = pick([](const RunResult& x) { return x.allocs_per_op; });
        std::printf("%-10s MEDIAN: mean=%7.0f ns (%.0f msg/s) p50=%7.0f p99=%7.0f allocs/op=%.2f\n",
                    name, mean, mean > 0 ? 1e9 / mean : 0.0, p50, p99, allocs);
    };
    print_median("callback", cb_runs);
    print_median("coroutine", co_runs);

    mech->unlisten(wild);
    mech->close_all();
    rt->shutdown();
    return 0;
}
