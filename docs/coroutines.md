# C++20 协程适配层（netmech/coro.hpp）

> 状态：**可选能力**。库本体与所有既有测试仍是 C++17 / 回调式；协程适配层是
> header-only 的 C++20 头，放在 `include/netmech/coro.hpp`，**不在 `netmech/net.hpp`
> 里 include**。C++17 用户不包含它就不会有任何变化。

## 1. 它解决什么、不解决什么

| | |
|---|---|
| **不解决** | 底层吞吐/延迟：还是同一套 Asio io_context、同一套 syscall、同一套「1 context = 1 线程」。协程是用户态调度，不会让内核变快。 |
| **解决** | 应用层「一条连接的状态机」写法：`on_open → 发 → on_write → 读 → on_read → …` 变成顺序的 `co_await read/write`。 |
| **性能上可能的变化** | 每连接一个协程帧（一次分配）代替若干手写状态对象/队列节点；写序列化后不再需要发送队列与「write false 是反压还是断开」的分支。具体数字见 §5，**基本持平**。 |
| **兼容性代价** | 使用方编译单元需要 C++20；需要一层 `ConnHandler` 适配（`CoroConn`）。库本体不引入 C++20 依赖。 |

## 2. 用法

```cpp
#include <netmech/coro.hpp>
using netmech::coro::task;   // task<> = task<void>
using netmech::coro::CoroConn;

task<> echo_loop(CoroConn& c) {
    std::array<std::uint8_t, 4096> buf{};
    for (;;) {
        auto r = co_await c.read({nullptr, buf.data(), buf.size()});
        if (r.ec) break;                                  // 对端断开 / close / 超时
        auto w = co_await c.write({nullptr, buf.data(), r.n});
        if (w.ec) break;
    }
    // 返回 = 关闭连接（若还开着）
}

// 服务端
auto link = std::make_shared<netmech::coro::CoroLinkable>(echo_loop);
mech->listen({"127.0.0.1", 0}, std::weak_ptr<netmech::Linkable>(link));

// 客户端（同一套 CoroLinkable）
auto cli = std::make_shared<netmech::coro::CoroLinkable>(
    [](CoroConn& c) -> task<> {
        const std::string req = "ping";
        auto w = co_await c.write({nullptr, req.data(), req.size()});
        std::array<std::uint8_t, 64> rx{};
        auto r = co_await c.read({nullptr, rx.data(), rx.size()});
        (void)w; (void)r;
        co_return;
    },
    netmech::coro::CoroLinkOptions{/*on_fail=*/...});
mech->connect(addr, std::weak_ptr<netmech::Linkable>(cli), 3000);
```

- `CoroLinkable` 同时实现 `on_accept` / `on_linkup`；每个新连接创建一个独立的
  `CoroConn`（**不要**复用 handler 实例）。
- `CoroConn` 本身就是 `ConnHandler`：`on_open` 里启动 body，`on_read/on_write`
  恢复对应的 awaiter，`on_close` 释放 `shared_ptr<Conn>`（防 handler ↔ Conn 成环）。
- **body 返回 = 关闭连接**；**body 抛异常**由 promise 捕获，交给
  `CoroLinkOptions::on_exception`，然后关闭连接（不会 terminate、不写 stderr）。
- `co_await c.read(buf)` → `read_result{ec, n}`；`co_await c.write(buf)` →
  `write_result{ec, n}`。`buf` 的 `owner` 语义与回调 API 完全一致。
- 取消/超时：netmech 的取消粒度是「连接」——`close()` / 保活超时 / 对端断开会让
  在途 read/write 以错误完成，对应 `co_await` 返回非空 `ec`。本层不内置定时器；
  需要超时时用连接级保活或外部投递 `close()`，不要在协程里阻塞等待。

## 3. 契约对齐（与回调 API 的对应）

| netmech 回调契约 | CoroConn 的对应 |
|---|---|
| 同一时刻只允许一笔 read 在途 | 同时只允许一个 `read` awaiter；第二笔立即返回 `std::errc::operation_in_progress` |
| 多次 write 按受理顺序 FIFO 完成 | write 序列化（一次只挂一笔），`co_await write` 返回时该帧已落地或出错 |
| `write()==false` 是「未受理」，不回调、不断链 | 连接已关闭 → `NetErrc::link_closed`；发送队列满 → `NetErrc::buffer_full`（连接仍活着，可退避重试）。因为写被序列化在单连接上，正常使用碰不到 buffer_full |
| 关闭时在途 read/write 以错误恰好一次回调，然后 `on_close` | `on_read/on_write` 恢复 awaiter（ec 非空）；`on_close` 兜底恢复仍未完成的 awaiter 并销毁帧 |
| `on_close` 后 handler 若持有 `Conn` 必须释放 | `on_close` 里 `m_conn.reset()`；body 里不要长期持有 `shared_ptr<CoroConn>` |
| 回调在该连接的 io 线程串行 | body 在 `on_open` 的 io 线程启动，所有恢复都在同一 io 线程；协程里不要阻塞 |

## 4. 不是「零开销」的地方

- `co_spawn` 语义的帧分配：每个连接一个协程帧（由 `CoroConn` 持有，连接结束销毁）；
  不与手写状态对象做精确大小对比，但不会出现「每消息一次帧分配」；
- `co_await` 恢复经过一次间接调用（协程 resume），量级几十 ns，相对网络 RTT 可忽略；
- 不要在协程里放**大**局部数组：它们会进入协程帧，每连接常驻。大缓冲请用
  `std::shared_ptr<std::vector<...>>` 或连接对象成员。

## 5. 基准数据（bench/coro/bench_coro.cpp）

环境：WSL2 / Linux，gcc 15.2 `-O3`，同一进程、同一 Runtime、同一回调 echo 服务端；
客户端分别用回调状态机与协程做「写 32 字节 → 读完 echo → 下一条」，顺序 1 笔在途。
每模式 3 轮 × 20000 条，取中位数（中位数定义见程序输出）。

`io_threads=1`（两端必然同线程；用于测适配层本身的代价）：

| 模式 | mean | p50 | p99 | 吞吐 | allocs/op（客户端+服务端） |
|---|---|---|---|---|---|
| callback | 19.6 µs | 17.62 µs | 49.0 µs | ~51.0k msg/s | 6.20 |
| coroutine | 19.6 µs | 17.70 µs | 48.9 µs | ~51.0k msg/s | 6.20 |

结论：单连接顺序 echo 下两者**基本持平**（mean 19.6µs vs 19.6µs，p50 17.6µs vs 17.7µs，
差异在运行间噪声内；多次运行看到 ±1–2% 波动）；每消息分配次数相同（6.20/op，主要来自
底层 Asio 操作与 socket 路径，两种写法对称）。Windows/MSVC `/std:c++20` 下也跑通
`netmech_coro_ut`（7 用例/54 断言）与 `bench_coro` 冒烟（2000 条：回调 ~30µs、协程 ~28µs，
单轮样本，只作跨平台可用性确认）。

`io_threads=2` 的注意事项：新连接轮流落到不同 io 线程上；客户端与服务端落在同一
线程 vs 不同线程，单次往返会从 ~19µs 跳到 ~110µs（跨线程唤醒/调度）。两种客户端
模式交替运行时这种「落点」会系统性地偏向其中一方（本轮观察到 110µs 总落在每轮
第一个连接上，与模式无关）。**不要用这个模式比较两种写法**；要比较多线程吞吐请
给两种模式各跑独立进程并多取几轮中位数。

复现：

```bash
cmake -S . -B build-coro -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DNETMECH_COROUTINES=ON -DNETMECH_BUILD_BENCH=ON
cmake --build build-coro --target bench_coro netmech_coro_ut --parallel
./build-coro/bin/netmech_coro_ut
./build-coro/bin/bench_coro 20000 3 32 1
```

## 6. 什么时候值得用

- **值得**：多步协议/请求-响应客户端/握手流程（RTSP 的 DESCRIBE→SETUP→PLAY、
  HTTP 客户端串行请求队列、Modbus 事务、WebSocket 分片状态机）——线性代码替代
  状态变量 + 队列 + 超时判断，减少「关闭竞态 / 回调重入 / 队列泄漏」类 bug。
- **不值得**：纯转发/echo 服务端为了吞吐改用协程——底层不变，收益接近 0，
  还多了 C++20 工具链要求。
- 结论：把协程当作**应用层状态机写法升级**，按需（客户端/复杂流程）引入；
  netmech 核心保持 C++17 回调 API 不变。

## 7. 测试

`test/coro/test_coro.cpp`（`netmech_coro_ut`，7 用例 / 54 断言）：

1. `coro_echo_roundtrip`：分片读、多消息、协程局部 buffer 跨 `co_await` 存活；
2. `coro_body_return_closes_connection`：body 返回后自动关闭，对端 `co_await read`
   得到非空 `ec` 而不是挂死；
3. `coro_exception_reports_and_closes`：body 抛异常 → `on_exception` 收到原文，
   对端读到错误；
4. `coro_linkfail_callback`：连接被拒 → `on_fail` 收到，不启动协程；
5. `coro_multiple_connections`：4 条连接各自独立协程并发 echo；
6. `coro_value_task_awaited`：`task<T>` 带返回值的子协程被 body `co_await`；
7. `coro_value_task_exception_propagates`：子协程抛异常在 `await_resume` 重抛，
   被 body 的 promise 捕获并交给 `on_exception`。

## 8. 应用层协程辅助（参考实现）

三个协议库各自提供了一个 **header-only、C++20、可选** 的协程辅助头（不改变原有回调 API），
都可以直接配 `netmech::coro::CoroConn` 使用：

| 库 | 头文件 | 提供的 `co_await` | 端到端测试（CMake 选项，默认 OFF） |
|---|---|---|---|
| modbusmech | `modbusmech/coro_master.hpp` | `read_coils/read_discrete_inputs/read_holding_registers/read_input_registers/write_single_coil/write_single_register/write_multiple_coils/write_multiple_registers`（Modbus TCP，MBAP 事务匹配） | `modbusmech_coro_ut`（真实 Slave，01/03/04/05/06/0F/10 + 异常响应） |
| httpmech | `httpmech/coro_client.hpp` | `httpmech::coro::request(conn, RequestSpec, RequestOptions)`（Content-Length / chunked / HEAD / keep-alive） | `httpmech_coro_ut`（真实 HttpServer：GET/POST/chunked 流式/HEAD/404） |
| rtspmech | `rtspmech/coro_client.hpp` | `rtspmech::coro::request(conn, RequestBuilder)`（RTSP 控制面；解析 `$` 帧仍走 RtspClient） | `rtspmech_coro_ut`（真实 RtspServer：OPTIONS/DESCRIBE/SETUP/PLAY/404） |

共同边界：顺序一笔在途（不做流水线）、不内置超时/重试/认证重放、只覆盖各自的
客户端请求-响应路径；现有回调/阻塞 API（`Master`/`AsyncMaster`、`HttpClient`、
`RtspClient`）保持原样，可按场景逐段替换。
