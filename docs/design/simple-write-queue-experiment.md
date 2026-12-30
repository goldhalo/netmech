# 简单发送队列实验（main + quota_mutex，2026-12-30）

> 状态：已合入 `main`（2026-12-30，基于 d394ef5）；开发分支为 `exp/simple-write-queue`。
>
> 目标：保持 main 的 `quota_mutex` 和全局 FIFO 语义不变，只把“每笔 `write` 一次
> `asio::post`”改成“写请求先入发送队列，同批共享一次 `on_write_wake`”，看性能能
> 否达到 moody 版本的水平，同时不引入第三方队列/无锁复杂度。

## 1. 改动

- `Conn::Impl` 增加 `std::deque<WriteQueue::Request> write_inbox` 与
  `bool write_pump_scheduled`，两者与配额一起受既有 `quota_mutex` 保护。
- `enqueue_write_request()`（[conn.cpp](../../src/conn.cpp)）：
  1. 仍在 `quota_mutex` 内完成 closing 复查、配额检查/预留（与 main 完全一致）；
  2. 若当前没有唤醒任务，先在锁内 `post` 一次 `on_write_wake` 并置位；随后
     `write_inbox.push_back(req)`。先 post 后入队 + `on_write_wake` 也要拿
     `quota_mutex`，保证唤醒不会在入队前空跑；post 抛异常时请求尚未入队，仍可按
     未受理回滚配额；
  3. 其余生产者看到 `write_pump_scheduled == true`，不再 post，只入队。
- `on_write_wake()`：在 `quota_mutex` 内 `swap` 出 inbox、清 `write_pump_scheduled`，
  释放锁后把批次逐笔交给既有 `do_accept_write()`（进入 `writes.pending` → 原有
  16 笔/64KB 批量提交）。
- `do_close()`：先建立 `retired_handler` 快照（覆盖 `on_open` 返回 false 路径），
  再在 `quota_mutex` 内把 inbox 追加到 `writes.drain()` 队尾，按 FIFO 冲刷。
- 新增 `test/test_conn_write_close_race.cpp`（100 轮 × 4 写线程并发 `write()` +
  `close()`），验证“受理 ⇒ 恰好一次 on_write”、关闭后写全部失败且无额外回调。

**没有改动**：`quota_mutex`、配额/统计口径、`pump_write` 批量提交、读路径、保活；
没有引入 moody、ProducerToken 或任何第三方位。

## 2. 四路对比

四路（`moody_mutex` / `moody_lf` 仅作实验对照，均未合入 main）：
- `base`：main（d394ef5），每笔 write 一次 `asio::post`；
- `simple`：已合入 main 的简单发送队列（锁内 `std::deque` inbox + 单次唤醒）；
- `moody_mutex`：`exp/moodycamel-write`（c291f02，moody inbox + 同一个 `quota_mutex`）；
- `moody_lf`：`exp/moodycamel-lockfree`（4e939d0，去 `quota_mutex`，原子配额 + `write_admitting` 门）。

### 2.1 netmech `stress` 单向 sink（100×20000×64B，4 io 线程）

同一轮内四臂交替，取中位；Windows 跑 2 组 × 8 轮，Linux/WSL 跑 2 组 × 10 轮：

| 平台 | 组 | base | simple | moody_mutex | moody_lf |
|---|---:|---:|---:|---:|---:|
| Windows | 1 | 844,395 | 1,114,521 | 1,079,877 | 1,088,712 |
| Windows | 2 | 832,319 | 1,116,604 | 1,043,890 | 1,081,375 |
| Linux/WSL | 1 | 1,737,067 | 1,997,273 | 1,813,956 | 1,931,329 |
| Linux/WSL | 2 | 1,739,469 | 1,957,671 | 1,870,795 | 1,902,226 |

相对同组 base：
- `simple`：Windows **+32.0% ~ +34.2%**；Linux **+12.5% ~ +15.0%**；
- `moody_mutex`：Windows +25.4% ~ +27.9%；Linux +4.4% ~ +7.6%；
- `moody_lf`：Windows +28.9% ~ +29.9%；Linux +9.4% ~ +11.2%。

同组内 `simple` 比 moody_mutex 高约 3%~10%，比 moody_lf 高约 2%~7%。
所有轮次 `PASS`，`tx=2,000,000`、`bad_content=0`、连接表收敛。

### 2.2 RIMI 机制层 perf（5 轮交替中位）

只替换 `rimimech/build/bin/netmech.dll`（四臂由同一 baseline 构建树/配置生成），
`threads=2 seconds=2 parallel=4 depth=1`：

| 模式 | base client/server | simple client/server | moody_mutex client/server | moody_lf client/server |
|---|---:|---:|---:|---:|
| sync | 17,728 / 35,660 | 17,643 / 35,489 | 17,432 / 35,067 | 17,259 / 34,721 |
| closure | 15,745 / 31,693 | 15,381 / 30,964 | 15,320 / 30,841 | 15,378 / 30,958 |
| oneway | 857,253 / 391,457 | 925,955 / 464,154 | 917,761 / 404,177 | 1,039,871 / 430,305 |

相对 base：
- sync：simple -0.5%，moody_mutex -1.7%，moody_lf -2.6%；
- closure：simple -2.3%，moody_mutex -2.7%，moody_lf -2.3%（三者接近，测量波动）；
- oneway 客户端：simple **+8.0%**，moody_mutex +7.1%，moody_lf **+21.3%**；
- oneway 服务端处理量：simple +18.6%，moody_mutex +3.2%，moody_lf +9.9%
  （oneway 服务端随调度波动较大，客户端 initiation 更稳定）。

## 3. 验证

| 项 | 结果 |
|---|---|
| `netmech_ut` Windows | 114 用例 / 2323 断言，全过（含新并发 close/write 用例） |
| `netmech_ut` Linux | 114 用例 / 2379 断言，全过 |
| `soak` Windows（8s/20/10） | 45 轮、9000 条、0 失败，PASS；RSS 5.23→5.77MB |
| `soak` Linux（8s/20/10） | 51 轮、10200 条、0 失败，PASS；RSS 3.98→4.46MB |
| `write_close_race_accepted_writes_all_callback` | 100 轮 × 4 写线程通过 |

（对比：此前 moody 两版同参数 Linux soak 的 RSS 由约 4MB 升到 10.5~11.5MB；
simple 为 4.46MB。可能与 moody 每连接块池/分配模式有关，但不同时段运行，仅作参考。）

## 4. 结论

1. **在保留 `quota_mutex` 的前提下，简单 `std::deque` inbox + 单次唤醒已经拿到
   全部（甚至更多）收益**：sink 场景比 moody 两版都快约 3%~10%，sync/closure 的
   回退比 moody 版更小（sync 仅 -0.5%），oneway 也高于 baseline。
2. 这说明 moody 的净收益主要来自“合并唤醒”，而不是队列本身；当 `quota_mutex`
   仍承担同步配额/全局 FIFO 时，moody 的 ProducerToken/无锁块分配反而成了额外成本。
3. **保留锁和现有契约时，采用已合入 main 的简单发送队列**：无第三方位、无无锁
   关闭竞态、FIFO 与配额语义不变、代码量小。
4. **只有在确实要服务“多线程共享同一连接的高频 oneway”时，才值得评估去掉
   `quota_mutex`**：`moody_lf` 的 RIMI oneway 客户端 throughput 明显高于其余三臂
   （1.04M vs simple 0.93M / base 0.86M），但要接受跨生产者严格全局 FIFO 弱化
   与额外的原子门/竞态处理成本。

## 5. 复现

```powershell
# 本分支（simple）
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DNETMECH_BUILD_BENCH=ON
cmake --build build --target stress netmech_ut soak
.\build\bin\stress.exe 100 20000 64 0 0 1
```

四路对比分别从各分支构建 `stress`，同轮交替运行；RIMI 层对比只替换
`rimimech/build/bin/netmech.dll`，运行 `rimimech_m3_perf_server/client`。
