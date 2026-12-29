# netmech 对外契约（契约测试索引）

本文件把公共头里"写明的承诺"集中列出，并指向**钉住它的测试**。
实现改动导致契约变化时，必须同时改这里和测试，否则 CI 会红。

> 原则：凡是 `include/netmech/*.hpp` 里写成"保证 / 恰好一次 / 不会 / 必定"
> 的句子，都应该在这里有一条。

## 1. 回调与线程模型

| # | 契约 | 测试 |
|---|---|---|
| 1.1 | 同一连接的所有回调在该连接所在的 io 线程上串行执行 | `test_conn_basic.cpp` |
| 1.2 | 不同连接可能在不同 io 线程上并发（跨连接共享状态需自行加锁） | `test_conn_*.cpp`、`test_lifecycle.cpp` |
| 1.3 | 回调内不得阻塞、不得抛异常（库内会兜底异常，不让它穿过 io 线程） | `test_conn_*` |

## 2. 连接生命周期（`ConnHandler`）

| # | 契约 | 测试 |
|---|---|---|
| 2.1 | `on_open` 返回 true ⇒ 关闭时 `on_close` **恰好一次** | `test_conn_basic.cpp`、`test_contracts.cpp` |
| 2.2 | `on_open` 返回 false ⇒ **不**调用 `on_close`；但 on_open 里**已受理**的 read/write 必须各回调一次（带错误） | `test_contracts.cpp` |
| 2.3 | 连接关闭：在途 read/write 以错误各归还一次，且先于 `on_close` | `test_contracts.cpp`、`test_conn_flow.cpp` |
| 2.4 | `on_linkdown` 只对"曾交给 Linkable 的连接"调用，且恰好一次 | `test_conn_basic.cpp` |
| 2.5 | `on_idle`：保活**每次**未通过都回调一次（不是只在超时时调一次） | `test_conn_flow.cpp` |
| 2.6 | connect 已受理但端点创建失败（id 耗尽等）：`on_linkfail` 仍恰好一次（不被幂等守卫吞掉） | `test_conn_regress.cpp` |

## 3. 读写与缓冲（`Conn`）

| # | 契约 | 测试 |
|---|---|---|
| 3.1 | `read` 同一时刻只允许一笔在途；第二笔返回 false | `test_conn_basic.cpp` |
| 3.2 | `write` 成功受理后 `buf` 内容不得修改、内存必须有效直到 `on_write` 返回 | `test_conn_write.cpp` |
| 3.3 | `write` 完成回调顺序与受理顺序严格一致（FIFO），出错时剩余请求也按序各回调一次 | `test_conn_write.cpp` |
| 3.4 | `buf.owner` 非空时库持有它直到完成回调（调用方可立即释放源数据） | `test_conn_write.cpp` |
| 3.5 | 串口写投递失败回滚不搁浅并发入队的后续写：已受理的写仍恰好一次 `on_write` | `test_serial.cpp` |

## 4. 关闭与关停

| # | 契约 | 测试 |
|---|---|---|
| 4.1 | `Conn::close()` 幂等；`on_close` / `on_linkdown` 恰好一次 | `test_conn_basic.cpp` |
| 4.2 | `Mechanism::close_all()` 只断链、不销毁线程池；之后仍可 listen/connect | `test_mechanism_listeners.cpp` |
| 4.3 | `netmech::shutdown()` 后再 `listen()` / `connect()` 返回 `not_initialized`；在途回调不再执行 | `test_lifecycle.cpp` |
| 4.4 | `UdpEndpoint::close()` 触发 `on_close`；**仅** shared_ptr 析构不触发 | `test_udp_endpoint.cpp` |
| 4.5 | `SerialPort::close()` 幂等；在途读先以 `on_read(ec)` 兑现、后 `on_close` | `test_serial.cpp` |
| 4.6 | `SerialPort::drain()` 先带超时等发送队列排空（返回时已受理的写都完成 `on_write`），再按累计字节数估算移出时间；关闭后返回 `link_closed` | `test_serial.cpp` |
| 4.7 | 运行时 shutdown 后：UDP 工厂拒绝（`not_initialized`）、已有端点 `send_to` 返回 false（与 TCP listen/connect 口径一致） | `test_udp_endpoint.cpp` |

## 5. 处理器生命周期（重要陷阱）

| # | 契约 | 测试 |
|---|---|---|
| 5.1 | 连接关闭后库仍保留 handler 强引用（retired 快照）直到 `Conn` 析构 | `test_contracts.cpp` |
| 5.2 | 因此 handler **不得**长期持有 `shared_ptr<Conn>`；若持有，必须在 `on_close()` 释放 | `test_conn_lifetime.cpp` |
| 5.3 | 违反 5.2 会成环泄漏，但 `endpoint_count()` 会正常归零（从计数看不出来） | 无（文档级说明） |

## 6. 运行时（`Runtime` / `initialize`）

| # | 契约 | 测试 |
|---|---|---|
| 6.1 | `Runtime::create(Options{io_threads})` 的线程数由创建者决定，之后不可更改 | `test_runtime.cpp` |
| 6.2 | `Runtime::shutdown()` 幂等；之后用它建的机制 listen/connect 返回 `not_initialized` | `test_runtime.cpp` |
| 6.3 | Mechanism/SerialPort/UdpEndpoint 持有注入 Runtime 的强引用（宿主先放手也安全） | `test_runtime.cpp` |
| 6.4 | 多 .so 进程必须让 netmech 以共享库形式被共用；跨静态副本注入会崩 | `test/multi_so/`（仅 SHARED） |
| 6.5 | 默认运行时退出兜底：用户没调 `shutdown()` 时，进程退出前 join 线程（不替代 shutdown） | 无（进程级，`/tmp` 手工验证） |
| 6.6 | `Runtime::create(opts, ec)` 线程创建失败时返回 nullptr + `not_initialized`，**不死锁**（start 失败路径先释放 work_guard + stop 再 join） | `test_runtime.cpp` |

## 7. 其它

| # | 契约 | 测试 |
|---|---|---|
| 7.1 | `Address` 解析失败降级为通配地址（不抛异常） | `test_address.cpp` |
| 7.2 | `find_free_port_run` 只探测、不预留；返回后到 bind 之间可能被抢（TOCTOU 是预期行为） | `test_port_allocator.cpp` |
| 7.3 | 公共头不泄漏 Asio 类型；每个头可单独包含 | 质量检查 job |
| 7.4 | 公共非 inline 函数/类都带 `NETMECH_API`（Windows DLL 导出面完整，下游不报 LNK2019） | `test_contracts.cpp` + windows-shared job |
| 7.5 | connect **不去重**：同一 remote 允许多个在途 connect，每笔独立对应一次 on_linkup/on_linkfail；`duplicate_endpoint` 仅用于 listen | `mechanism.cpp` 实现（键带自增序号） |
| 7.6 | WorkerPool 任务抛异常由池兜底：不终止业务线程、不影响后续任务，计数配平（抛异常的任务计入 completed） | `test_worker_pool.cpp` |

## 维护约定

- 新增"保证"类措辞时，同 PR 必须补对应测试与本表条目；
- 本表条目被实现改动破坏时，CI 会红（对应测试失败），不要靠改文档"修复"。

## 8. 错误与异常语义（明确）

| # | 契约 | 依据 |
|---|---|---|
| 8.1 | **回调内不抛异常**；库内所有用户回调都经 `invoke_void` 包裹，异常不会穿过 io 线程 | `socket_ops`/`conn.cpp` 实现 + 契约测试 |
| 8.2 | 工厂函数失败**返回 nullptr + 填 `ec`**（`Mechanism`/`SerialPort`/`UdpEndpoint`/`WorkerPool`/`Runtime::create(opts,ec)`） | `test_runtime.cpp` 等 |
| 8.3 | 不提供 `ec` 的重载在线程创建失败等**启动期致命错误**上：`Runtime::create(opts)` 打印诊断后 `std::terminate()`（**不抛异常**）；`Mechanism::create()` 可能抛 `std::bad_alloc`。需要可恢复失败处理用 `Runtime::create(opts, ec)` | `runtime.cpp` 注释 + `runtime.hpp` |
| 8.4 | `NetErrc` 是**唯一**的错误源；`ec == NetErrc::xxx` 可直接比较（std::error_code 的 ADL 比较） | `common.hpp` |
| 8.5 | `make_boost_error_code()` / `from_boost_error_code()` 是**兼容层（legacy）**：仅为既有调用方保留，新代码请用 `std::error_code` + `NetErrc` | `common.hpp` |

> 结论：本库的错误处理是**两套 API 一个源头** —— `std::error_code` 是主接口，
> boost 兼容层只是历史包袱；不要在库内混合抛出异常来表达可恢复错误。

## 9. 测试去时序化约定

| # | 约定 | 执行方式 |
|---|---|---|
| 9.1 | 等待**正事件**（回调到达、连接建立、计数增长）必须用 `wait_for` / `wait_until` 条件等待，**禁止**用 `sleep_for` 猜时间 | 评审 + 本表 |
| 9.2 | `sleep_for` 只允许用于**负断言观察窗**（"之后不应再发生"，如"不会出现第二个 on_close"），且 ≤ 150ms | 评审 |
| 9.3 | 定时器类用例（`test_udp_timer.cpp`）需要用真实时间流逝，属例外 | 用例注释说明 |
| 9.4 | 测试夹具跨线程共享状态必须加锁/快照（TSan job 会抓） | CI TSan |
| 9.5 | CI 质量检查：`test/` 下出现 `sleep_for(≥200ms)` 直接判失败 | quality job |

## 10. 散集写、调度与 socket 扩展（v0.92）

| # | 契约 | 测试 |
|---|---|---|
| 10.1 | 一笔 `write_parts()` 对应恰好一次 `on_write_parts()`；跨多个系统调用/batch 也不拆成多次、不重复 | `test_conn_parts.cpp` |
| 10.2 | 散集写与单缓冲写共用 FIFO：受理顺序 = 流上字节顺序 = 完成回调顺序 | `test_conn_parts.cpp` |
| 10.3 | 散集写关闭时，未完成请求的 `on_write_parts()` 以非空错误、原 part 列表各回调一次，且先于 `on_close()` | `test_conn_parts.cpp` |
| 10.4 | 队列满只让本次写返回 `buffer_full`/`false`，连接不断；`queue_full_rejections` 仅统计这类拒绝 | `test_conn_parts.cpp` |
| 10.5 | `write_queue_stats()` 的当前量与峰值按"逻辑写请求"和总字节计；峰值/拒绝数不在队列清空后复位 | `test_conn_parts.cpp` |
| 10.6 | `Runtime::post()` 在目标 io 线程执行；`io_index` 取模；异常吞掉 | `test_runtime_sched.cpp` |
| 10.7 | `on_thread_start` 每条 io 线程恰好一次；钩子抛异常不影响线程继续运行 | `test_runtime_sched.cpp` |
| 10.8 | `after()` 一次性、`every()` 周期；`cancel()` 后不再回调（已开始的回调可能跑完）；释放句柄不取消 | `test_runtime_sched.cpp` |
| 10.9 | `Runtime::shutdown()` 后 `post()` 返回 false、新定时返回无效句柄、未触发定时不再回调 | `test_runtime_sched.cpp` |
| 10.10 | `socket_option_hook` 对 listener / accepted / connecting 均以对应角色、有效原生句柄调用 | `test_socket_hook.cpp` |
| 10.11 | 钩子失败：listener → `listen()` 返回该错误且不留监听器；connecting → `connect()` 返回该错误且无 linkup/linkfail；accepted → `on_accept_failed()` 且不进 `on_accept()` | `test_socket_hook.cpp` |
| 10.12 | 钩子抛出异常按 `invalid_argument` 处理，不留半个监听器 | `test_socket_hook.cpp` |
