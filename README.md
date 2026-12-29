# netmech

简体中文 | [English](README.en.md)

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue.svg)](https://en.cppreference.com/w/cpp/17)
[![Platform](https://img.shields.io/badge/platform-Windows%20%7C%20Linux-lightgrey.svg)](#构建)

> 基于 **C++17 + 独立 Asio** 的 TCP / UDP 通信库。
> **默认零第三方依赖**：Asio 随仓库提供，`git clone` 即可构建，产物不链接任何第三方 DLL。
> **对外头文件不依赖 Asio** —— 装出去的包只有本库自己的头，使用者不需要自备 Asio。
> **TLS 是可选能力**（v0.91 起）：**默认不编**；显式 `-DNETMECH_TLS=ON` 才引入
> OpenSSL，提供**进程内 TLS 终结**。不编时明文功能与产物完全不变。

---

## 特性

| | |
|---|---|
| **零依赖** | 独立 Asio（header-only）随仓库提供，不需要 Boost，不需要 vcpkg；**它只在本仓编译时用，不随包安装**。TLS 是**可选**项（唯一会引入的外部库是 OpenSSL） |
| **一个对象一条连接** | TCP 是 `Conn`，UDP 是 `UdpEndpoint`，没有隐藏的"会话表"要维护 |
| **回调天然串行** | 每条连接绑定一个 `io_context`，**1 context = 1 线程**，同一连接的回调不会并发 |
| **反压语义明确** | `write()` 返回 `false` 表示"没受理"，不是出错，也**不会断链** |
| **散集写一帧一笔** | `write_parts()` 把"头 + 多个消息块"作为一笔请求：整体受理、只回调一次，底层仍可批写 |
| **写结果可归因** | `try_write*()` 区分 `buffer_full` / `link_closed` / `invalid_argument`；`write_queue_stats()` 给出当前量、峰值与拒绝数 |
| **失败可归因** | 每笔操作的完成回调恰好一次，带缓冲区原样归还；不会静默丢弃 |
| **可注入的调度底座** | `Runtime::post/after/every` 把定时与投递放在指定 io 线程，不需要上层再维护一套 `io_context` |
| **原生 socket 逃生口** | `Config::socket_option_hook` 按监听 / 接受 / 主动连接三种角色交出原始句柄，可设 `SO_KEEPALIVE` 等平台选项 |
| **双平台验证** | MSVC 与 GCC 下全量用例通过、零警告 |

---

## 30 秒上手

一个能跑的 echo 服务端 + 客户端。完整版见 `example/echo_main.cpp`。

```cpp
#include <netmech/net.hpp>

#include <array>
#include <cstdio>

using namespace netmech;

// 1) 每条连接一个 handler：读写完成都回调到它
class Echo : public ConnHandler {
public:
    bool on_open(std::shared_ptr<Conn> ep) override {
        m_ep = ep;
        return ep->read({nullptr, m_rx.data(), m_rx.size()});   // 必须有读在途
    }
    void on_read(std::error_code ec, Buf buf, std::size_t n) override {
        if (ec) return;                                  // 断开 / 保活超时
        m_ep->write({nullptr, buf.data, n});             // 原样回写
    }
    void on_write(std::error_code ec, ConstBuf, std::size_t) override {
        if (!ec) m_ep->read({nullptr, m_rx.data(), m_rx.size()});   // 写完再读
    }
    void on_close() override { m_ep.reset(); }
private:
    std::shared_ptr<Conn>          m_ep;
    std::array<std::uint8_t, 4096> m_rx{};
};

// 2) Linkable 决定"新连接交给谁"
class Server : public Linkable {
public:
    std::shared_ptr<ConnHandler> on_accept(Conn&) override {
        return std::make_shared<Echo>();
    }
};

int main() {
    if (!initialize(4)) return 1;          // 进程级 io 线程数，必须最先调用

    auto mech = Mechanism::create();
    auto srv  = std::make_shared<Server>();

    if (auto ec = mech->listen(Address::any(9000), std::weak_ptr<Linkable>(srv))) {
        std::fprintf(stderr, "listen: %s\n", ec.message().c_str());
        return 1;
    }
    std::printf("listening on 9000\n");
    std::getchar();                        // 按回车退出

    mech->close_all();
    return 0;
}
```

UDP 更简单——**没有连接概念**，一个 `UdpEndpoint` 就是一个本地端口：

```cpp
struct Echo : UdpHandler {
    void on_read(UdpEndpoint& ep, std::error_code ec, Buf buf, std::size_t n,
                 const Address& from) override {
        if (!ec) ep.send_to(from, {nullptr, buf.data, n});   // 用 from 回包
    }
};

UdpConfig cfg;
cfg.bind = Address::any(9001);
std::error_code ec;
auto ep = create_udp_endpoint(cfg, std::make_shared<Echo>(), nullptr, ec);
```

---

## 同进程多库部署（必读）

一个进程里如果**不止一个模块**使用 netmech（直接使用，或通过 modbusmech /
httpmech / rtspmech / rtpmech 间接使用），部署形态直接决定 io 线程池有几套：

| 场景 | 要求 |
|---|---|
| 单 exe、只有一处使用 netmech | 静态库/动态库都可以 |
| 同进程**多个模块**使用 netmech（含下游协议库） | **必须用共享库**：netmech `-DNETMECH_LIBRARY_TYPE=SHARED`，下游库 `-DBUILD_SHARED_LIBS=ON` 且**链接**共享 netmech（不要静态链） |
| 全应用共用**一套** io 池，线程数由应用决定 | 共享库 + `netmech::initialize(N)`（进程级默认池；必须在任何库创建对象**之前**调用） |
| 想要**多套**互不干扰的池（控制面/媒体面隔离） | 应用 `netmech::Runtime::create(Options{io_threads = M})` 建池，通过各库的 `create_*` 注入；netmech 的 `Mechanism`/`SerialPort`/UDP 工厂已支持，modbusmech 已支持，其余下游库陆续 |

**为什么不能静态链接进多个 .so**：静态库会把 netmech 的代码和静态数据（io 池、
asio 的线程局部状态…）复制进每个模块 —— 每个模块一套线程池，而且把一个模块的
`Runtime` 注入另一个静态副本会在 asio 内部崩溃（实测 SIGSEGV）。共享库才能做到
"一份代码、一份池"。

```cpp
int main() {
    // ① 共用一套池：线程数由应用定（必须早于任何库创建对象）
    (void)netmech::initialize(4);

    // ② 或多套池：应用各自创建并注入
    // netmech::Runtime::Options o; o.io_threads = 2;
    // auto rt = netmech::Runtime::create(o);
    // auto mech = netmech::Mechanism::create(netmech::Mechanism::Config{}, rt);

    // ... 使用各协议库（它们内部用同一个默认池 / 注入的池）...

    // 退出：先 close 各库对象，再停运行时
    // netmech::shutdown();
}
```

详细说明与验证数据见 [`docs/packaging.md`](docs/packaging.md) 的「多库共享 netmech」一节。

## TLS（进程内终结，v0.91）

`listen()` / `connect()` 传一个 `TlsConfig`，业务拿到的 `Conn` 就**已经是明文流** ——
`ConnHandler` 一行都不用改。同一个 `Mechanism` 上明文与 TLS 可以共存。

```cpp
TlsConfig tls;
tls.cert_chain_file  = "server.crt";       // 服务端必需（PEM，可含中间证书）
tls.private_key_file = "server.key";
tls.pinned_sha256    = "AB:CD:...";        // 客户端：对端证书的 SHA-256（自签场景）

ListenOptions  lo;  lo.tls  = tls;         // 服务端
ConnectOptions co;  co.tls  = tls;         // 客户端
mech->listen (Address::any(8443), link, lo);
mech->connect(Address{"10.0.0.5", 8443}, link, co);
```

三条要知道的：

1. **`on_accept` / `on_linkup` 在握手成功之后才触发**；握手失败走
   `Linkable::on_accept_failed()`（服务端）/ `on_linkfail()`（客户端），
   **不会**有 `on_linkdown`。
2. **客户端必须 pin 或开链校验**，两者都没有会被 `connect()` 直接拒绝 ——
   不允许"以为加密了其实谁都能中间人"。默认走**自签 + 指纹 pin**。
3. **`close_notify` 是尽力而为**（`close()` 同步、不阻塞）；反过来，收到不带
   `close_notify` 的 EOF 会映射成 `NetErrc::tls_truncated`，不会静默当普通 EOF。
4. **ALPN 协商结果**在 `Conn::alpn_protocol()` 里（`"h2"` / `"http/1.1"` / 明文为空串），
   在 `on_accept` / `on_linkup` 里可直接据此选 handler —— 协议本身（h2 帧/流）不在本库。

构建：**默认不编** TLS（零第三方依赖）；显式 `-DNETMECH_TLS=ON` 才编，
**OpenSSL 必须由你先装好**（Windows / Linux 行为一致），缺了直接报错：

```bash
# Linux
sudo apt install -y libssl-dev
cmake -S . -B build -DNETMECH_TLS=ON

# Windows（vcpkg / 官方安装包皆可），路径告诉 CMake
cmake -S . -B build -DNETMECH_TLS=ON -DOPENSSL_ROOT_DIR=<OpenSSL 前缀>
```

默认是**动态链接**，两个平台对等：**我们只发自己的库**（`netmech.dll` /
`libnetmech.so`），OpenSSL 运行时由使用方提供 —— Windows 是
`libssl-3-x64.dll` + `libcrypto-3-x64.dll`（PATH 或 exe 同目录），
Linux 是系统的 `libssl.so.3`。想要单文件交付就把 OpenSSL 静态链进去
（`-DOPENSSL_USE_STATIC_LIBS=TRUE`，注意 CRT 必须同为 `/MD`）。
完整说明（指纹怎么算、失败怎么观察、已知取舍、手工验证）见
[`docs/TLS.md`](docs/TLS.md)。

## 协程（可选，C++20）

库本体仍是 **C++17**、回调式 API；`include/netmech/coro.hpp` 是一个**可选的 header-only
C++20 协程适配层**（不在 `netmech/net.hpp` 里 include，C++17 用户完全不受影响）：

```cpp
#include <netmech/coro.hpp>
using netmech::coro::task;   // task<> = task<void>

task<> echo_loop(netmech::coro::CoroConn& c) {
    std::array<std::uint8_t, 4096> buf{};
    for (;;) {
        auto r = co_await c.read({nullptr, buf.data(), buf.size()});
        if (r.ec) break;
        auto w = co_await c.write({nullptr, buf.data(), r.n});
        if (w.ec) break;
    }
}

auto link = std::make_shared<netmech::coro::CoroLinkable>(echo_loop);
mech->listen({"127.0.0.1", 0}, link);          // 每条连接一个协程
```

- 它**不提升底层网络吞吐**（仍是同一套 Asio io_context / 同一套 syscall）；
  收益是状态机写法：读写序列、关闭/错误路径、多步协议写成线性代码，
  每连接一个协程帧代替手写状态变量 + 回调链；
- 构建选项 `-DNETMECH_COROUTINES=ON` 才会构建协程回归与基准（默认 OFF）；
  使用方需要 C++20（`/std:c++20` 或 `-std=c++20`）；
- 详细契约、生命周期、基准数据见 [`docs/coroutines.md`](docs/coroutines.md)。

## 三个必须知道的约束

### ① 必须保持一笔读在途

TCP 的 FIN **只有在下一次 `read` 时才会被感知**。如果 `on_open` 里不发起读、之后也不再读，
对端关闭时你收不到任何通知，连接会静默挂着。

```cpp
bool on_open(std::shared_ptr<Conn> ep) override {
    return ep->read({nullptr, m_rx.data(), m_rx.size()});   // ← 别省这一行
}
```

### ② `write()` 返回 `false` 不是错误

| 返回值 | 含义 | 后续 |
|---|---|---|
| `true` | 已受理，**必定**回调一次 `on_write` | 等回调 |
| `false` | **未受理**，不会回调，缓冲立即归还 | 原因有三种：连接已关 / 参数非法 / 发送队列满 |

第三种是**反压**——正确反应是等下一个 `on_write` 之后再试，而不是放弃或断链。
`Conn::set_send_queue_limit()` 可调阈值（默认 2 MiB / 256 笔）。
需要区分"队列满"与"连接已断"时用 `try_write()`（返回 `buffer_full` /
`link_closed` / `invalid_argument`）；`write_queue_stats()` 可读到当前排队量、
历史峰值和满队列拒绝次数。

### ③ `close()` 的行为由 `Config::linger_zero` 决定

| 取值 | 关闭方式 | 适用 |
|---|---|---|
| `false`（默认） | 正常四次挥手，已入队数据保证送达 | 请求-应答协议（Modbus 等） |
| `true` | `SO_LINGER{1,0}` 立即 RST，丢弃未发数据 | 高频短连接，避免 TIME_WAIT 堆积 |

> 注意：`linger_zero = false` 时主动关闭方会进入 TIME_WAIT（约 2 分钟）。
> 如果连接建立速率超过 **~136 次/秒**，Windows 的 16384 个动态端口会被耗尽。

## 散集写、Runtime 调度与 socket 选项（v0.92 新增）

### 一帧一笔：`write_parts`

协议帧常常是"固定帧头 + 多个消息块"。逐块 `write()` 会把一帧拆成多笔请求，队列满时
还可能只发出去半帧。`write_parts()` 把整组缓冲区作为**一笔**请求：

```cpp
class Framer : public ConnHandler, public WritePartsHandler {
    WritePartsHandler* write_parts_handler() noexcept override { return this; }

    void on_write_parts(std::error_code ec, WriteView bufs, std::size_t n) override {
        // 整帧完成或失败才回调一次；bufs.parts[0..bufs.count) 原样归还。
    }
};

const ConstBuf parts[3] = {
    {nullptr, &header, sizeof(header)},
    {nullptr, body.data(), body.size()},
    {nullptr, trailer.data(), trailer.size()},
};
const std::error_code ec = conn->try_write_parts(parts, 3);
// 空 = 已受理；buffer_full = 等 on_write_parts 后重试；link_closed = 连接已断。
```

底层仍会把多个请求合并成一次 `writev/WSASend`，也会把一笔大请求拆成多次系统调用，
但**完成回调永远按"逻辑请求"恰好一次**。发送队列按笔计数，不按缓冲区个数。

### Runtime 定时 / 投递

上层协议栈需要自己的时间轮 tick、定时清扫或"回到某个 io 线程"时，不必再维护第二套
`io_context`：

```cpp
Runtime::Options opt;
opt.io_threads = 4;
opt.on_thread_start = [](std::size_t index) { /* set thread name / tls guard */ };
auto rt = Runtime::create(opt);

rt->post(0, [] { /* 在 0 号 io 线程执行 */ });

RuntimeTimer tick = rt->every(0, 10ms, [&] { advance_wheel(); });
tick.cancel();          // 周期任务必须显式取消；释放句柄不会取消
rt->shutdown();
```

`after()` 是一次性定时；`cancel()` 线程安全且幂等；`RuntimeTimer` 句柄只是令牌，
**不拥有**定时器。详见 [`docs/API.md`](docs/API.md) 第 8 节。

### socket 选项钩子

跨平台选项之外还想设置 `SO_KEEPALIVE`、`SO_RCVTIMEO` 等平台选项时，用
`Mechanism::Config::socket_option_hook`：

```cpp
Mechanism::Config cfg;
cfg.socket_option_hook = [](std::uintptr_t handle, SocketRole role) -> std::error_code {
#if defined(_WIN32)
    SOCKET s = static_cast<SOCKET>(handle);
    int on = 1;
    if (::setsockopt(s, SOL_SOCKET, SO_KEEPALIVE,
                     reinterpret_cast<const char*>(&on), sizeof(on)) != 0) {
        return {WSAGetLastError(), std::system_category()};
    }
#else
    int s = static_cast<int>(handle);
    int on = 1;
    if (::setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on)) != 0) {
        return {errno, std::generic_category()};
    }
#endif
    (void)role;    // listener / accepted / connecting
    return {};
};
auto mech = Mechanism::create(cfg);
```

`role` 用来区分监听 socket、已 accept 的连接和主动连接。回调在 netmech 自己的选项
之后、业务接管之前执行；失败时 `listen()` / `connect()` 同步返回错误，accepted
路径则走 `Linkable::on_accept_failed()`。回调可能并发执行，必须线程安全。

---

## 串口

Asio 的 `serial_port` 内部已处理平台差异（Windows 用 WaitCommEvent、Linux 用 termios），
所以串口和 socket 一样挂在同一个 `io_context` 上——**线程模型完全一致**。

```cpp
#include <netmech/net.hpp>

class Sink : public netmech::SerialHandler {
public:
    void on_read(std::error_code ec, netmech::Buf buf, std::size_t n) override {
        if (ec) { return; }
        handle(static_cast<std::uint8_t*>(buf.data), n);
        port->read(netmech::Buf{nullptr, chunk, sizeof(chunk)});   // 继续读
    }
    netmech::SerialPort* port = nullptr;
    std::uint8_t chunk[1024];
};

netmech::SerialConfig cfg;
cfg.device    = "COM5";      // 或 "/dev/ttyUSB0"
cfg.baud_rate = 9600;
cfg.data_bits = 8;

std::error_code ec;
auto port = netmech::SerialPort::create(cfg, sink, ec);
port->read(netmech::Buf{nullptr, buf, sizeof(buf)});
port->write(netmech::ConstBuf{nullptr, data, len});
```

和 `Conn` 的接口刻意保持一致（拉模式读 + 队列写），区别只有两点：

| | `Conn` | `SerialPort` |
|---|---|---|
| 地址 | `local_address()` / `remote_address()` | 没有（串口是点对点） |
| 保活 | `enable_recv_keepalive` | 没有（拔线只会读到错误，没有 FIN） |

**串口是纯字节流，没有报文边界**。`on_read` 告诉你"当前读到多少"，
可能是半个帧、也可能几帧粘一起。帧边界（Modbus RTU 的 3.5 字符静默）由上层判断。

### `drain()`

RS-485 半双工发完要"等最后一个字节真正移出"才能放开方向控制。`on_write`
只代表"进了内核缓冲"，不等于"发出去了"。

Asio **没有暴露 `tcdrain` / `FlushFileBuffers`**，所以 `drain()` 是按波特率**估算**的：

```cpp
// 9600bps、8N1 → 10 bit/字符 → 1.04ms → 等 2ms
```

对 USB 转 485（转换器自动控制方向）够用；要精确就在应用层调平台的 `tcdrain`。

**它是阻塞调用，不要在 io 线程里调。**

### 验证

```bash
# Windows（com0com 建一对）
./serial_check.exe COM5 COM6 9600

# Linux（socat 建一对 pty）
socat pty,raw,echo=0,link=/tmp/ttyV0 pty,raw,echo=0,link=/tmp/ttyV1 &
./serial_check /tmp/ttyV0 /tmp/ttyV1 9600
```

做双向收发 + 256 字节对拷 + drain，退出码 0 表示全通过。

---

## 构建

### Windows（MSVC）

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

### Linux / WSL

```bash
sudo apt install -y build-essential cmake     # 一次性
./build_linux.sh                              # 配置 + 编译 + ctest
```

要求：CMake ≥ 3.16、支持 C++17 的编译器（MSVC 2019+ / GCC 9+）。

### aarch64 交叉编译

工具链用 Arm GNU Toolchain（`aarch64-none-linux-gnu-`，10.2-2020.11 验证过）：

```bash
cmake -S . -B build-aarch64 \
      -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-linux-gnu.cmake \
      -DCMAKE_BUILD_TYPE=Release
cmake --build build-aarch64 -j$(nproc)
```

工具链装在别处时用 `-DTOOLCHAIN_ROOT=/path/to/gcc-arm-...` 覆盖。

产物是标准 aarch64 ELF，**最低 glibc 2.17**。目标板是精简系统（缺 libstdc++.so）时静态链接：

```bash
cmake -S . -B build-aarch64 \
      -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-linux-gnu.cmake \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_EXE_LINKER_FLAGS="-static -static-libstdc++ -static-libgcc"
```

#### 在 x86 上用 qemu 验证产物

没板子时可以用 qemu 的 user-mode 模拟先跑一遍：

```bash
sudo apt install -y qemu-user          # 注意包名是 qemu-user（新版已含 static 二进制）
export QEMU_LD_PREFIX=/opt/gcc-arm-10.2-2020.11-x86_64-aarch64-none-linux-gnu/aarch64-none-linux-gnu/libc
./build-aarch64/bin/netmech_ut         # binfmt 会自动调起 qemu
```

`QEMU_LD_PREFIX` 必须指向工具链自带的 sysroot，否则会报
`Could not open '/lib/ld-linux-aarch64.so.1'`。

> ⚠️ qemu 只算"准真机"：它能验出逻辑错误和依赖缺失，但**验不出**真实硬件的
> 时序差异（网卡中断合并、CPU 调度、缓存效应）。最终仍要在板子上跑一遍。

### 构建选项

| 选项 | 默认 | 说明 |
|---|---|---|
| `NETMECH_BUILD_TESTS` | ON | 编译单元测试 |
| `NETMECH_BUILD_EXAMPLES` | ON | 编译 `echo` / `udp_echo` 示例 |
| `NETMECH_BUILD_BENCH` | OFF | 编译 `bench/` 下的压测与长跑工具 |
| `NETMECH_WARNINGS_AS_ERRORS` | OFF | 把**库与示例**的警告当错误（CI 用）；`test/` 不受此约束 —— 用例能过就行 |

---

## 目录结构

```
include/netmech/    公共头
  common.hpp          initialize/shutdown、Address、Buf/ConstBuf、NetErrc
  conn.hpp            Conn（TCP 连接）、ReadMode、IdleInfo
  iohandler.hpp       ConnHandler（单连接协议处理器）
  linkable.hpp        Linkable（新连接交给谁）
  mechanism.hpp       Mechanism（运行时：listen / connect / 按 id 操作）
  runtime.hpp         Runtime（可注入 io 运行时）、post / 定时 / 线程启动钩子
  socket_options.hpp  SocketRole / SocketOptionHook（原生 socket 选项扩展）
  udp.hpp             UdpEndpoint / UdpHandler / UdpConfig
                      （含端点级定时回调 set_timer 与端口探测）
  net.hpp             汇总头，业务代码只需要包含它

src/                实现（8 个 .cpp + 内部头）
test/               单元测试
bench/              stress（并发/吞吐）、soak（长跑）、bench_strand（开销基准）
example/            TCP 与 UDP 的 echo 示例
docs/               设计文档与 API 说明
```

---

## 文档

| 文档 | 内容 |
|---|---|
| [`docs/API.md`](docs/API.md) | 逐个接口的语义、返回值、失败原因 |
| [`docs/TLS.md`](docs/TLS.md) | 进程内 TLS：配置、指纹 pin、握手语义、已知取舍、手工验证 |
| [`docs/coroutines.md`](docs/coroutines.md) | 可选 C++20 协程适配层：用法、契约对齐、基准数据、适用范围 |
| [`docs/design/overview-design.md`](docs/design/overview-design.md) | 设计取舍、线程模型、压测数据、实施记录 |

---

## 平台支持

| 平台 | 编译器 | 状态 |
|---|---|---|
| Windows 10/11 x64 | MSVC 2019 / 2022 | ✅ 已验证 |
| Linux x86_64 | GCC 15（WSL2 Ubuntu） | ✅ 已验证 |
| Linux aarch64 | Arm GNU 10.2（交叉） | ✅ 交叉编译通过（运行时待板子验证） |

---

## 在其他项目里使用（find_package）

先安装（默认前缀：Linux `/usr/local`，Windows `C:/Program Files/netmech`）：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
cmake --install build                  # 加 --prefix <路径> 可改位置
```

然后在自己的工程里：

```cmake
find_package(netmech REQUIRED)
target_link_libraries(app PRIVATE netmech::netmech)
```

不需要手写 `-I` / `-L` / `-l`：**头文件与 `Threads`（Windows 上是 `ws2_32` /
`mswsock`）都由导入的 target 带着走**。装出去的结构是：

```
<prefix>/include/netmech/*.hpp                           # 只有本库的头
<prefix>/lib/libnetmech.a
<prefix>/lib/cmake/netmech/netmech{Config,ConfigVersion,Targets}.cmake
```

> **包里没有 Asio。** 公共头一行 `#include <asio/...>` 都没有 —— Asio 只用在
> `src/` 的实现里，静态库里已经编好了。想确认的话：装完之后随便写个只给
> `<prefix>/include` 的 `-I`、不给 Asio 的消费者，能编过、能链上就是对的。
> CI 的 `quality` 里有一条检查守着这个边界（`include/` 下出现 asio 就红）。

安装前缀不在默认位置时，configure 阶段给 `-DCMAKE_PREFIX_PATH=<安装前缀>`。

---

## 致谢

本项目的实现与文档在 **DeepSeek-V4.1** 的协助下完成 —— 架构决策与验收由作者负责，
详见 [AUTHORS.md](AUTHORS.md)。

---

## License

MIT，见 [LICENSE](LICENSE)。
