# netmech

English | [简体中文](README.md)

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue.svg)](https://en.cppreference.com/w/cpp/17)
[![Platform](https://img.shields.io/badge/platform-Windows%20%7C%20Linux-lightgrey.svg)](#build)

> A TCP / UDP communication library built on **C++17 + standalone Asio**.
> **Zero third-party dependencies by default**: Asio ships with the repository, so `git clone` and build; the artifacts link against no third-party DLLs.
> **Public headers do not depend on Asio** — the installed package contains only this library's own headers; consumers do not need to provide Asio.
> **TLS is an optional capability** (since v0.91): **not built by default**; only an explicit `-DNETMECH_TLS=ON` pulls in
> OpenSSL, providing **in-process TLS termination**. When disabled, plaintext functionality and artifacts are completely unchanged.

---

## Features

| | |
|---|---|
| **Zero Dependencies** | Standalone Asio (header-only) ships with the repository; no Boost, no vcpkg; **it is used only when building this repo and is not installed with the package**. TLS is **optional** (the only external library it can introduce is OpenSSL) |
| **One Object, One Connection** | TCP uses `Conn`, UDP uses `UdpEndpoint`; there is no hidden "session table" to maintain |
| **Callbacks Are Naturally Serialized** | Each connection is bound to one `io_context`, **1 context = 1 thread**; callbacks for the same connection never run concurrently |
| **Explicit Backpressure Semantics** | `write()` returning `false` means "not accepted", not an error, and **will not drop the connection** |
| **Failures Are Attributable** | Every operation's completion callback fires exactly once and returns the buffer unchanged; nothing is silently dropped |
| **Verified on Two Platforms** | Full test suite passes with zero warnings under MSVC and GCC |

---

## 30-Second Quick Start

A working echo server + client. For the full version, see `example/echo_main.cpp`.

```cpp
#include <netmech/net.hpp>

#include <array>
#include <cstdio>

using namespace netmech;

// 1) One handler per connection: read and write completions both callback into it
class Echo : public ConnHandler {
public:
    bool on_open(std::shared_ptr<Conn> ep) override {
        m_ep = ep;
        return ep->read({nullptr, m_rx.data(), m_rx.size()});   // a read must be in flight
    }
    void on_read(std::error_code ec, Buf buf, std::size_t n) override {
        if (ec) return;                                  // disconnected / keepalive timeout
        m_ep->write({nullptr, buf.data, n});             // echo back as-is
    }
    void on_write(std::error_code ec, ConstBuf, std::size_t) override {
        if (!ec) m_ep->read({nullptr, m_rx.data(), m_rx.size()});   // read again after writing
    }
    void on_close() override { m_ep.reset(); }
private:
    std::shared_ptr<Conn>          m_ep;
    std::array<std::uint8_t, 4096> m_rx{};
};

// 2) Linkable decides "who receives new connections"
class Server : public Linkable {
public:
    std::shared_ptr<ConnHandler> on_accept(Conn&) override {
        return std::make_shared<Echo>();
    }
};

int main() {
    if (!initialize(4)) return 1;          // process-wide io thread count; must be called first

    auto mech = Mechanism::create();
    auto srv  = std::make_shared<Server>();

    if (auto ec = mech->listen(Address::any(9000), std::weak_ptr<Linkable>(srv))) {
        std::fprintf(stderr, "listen: %s\n", ec.message().c_str());
        return 1;
    }
    std::printf("listening on 9000\n");
    std::getchar();                        // press Enter to exit

    mech->close_all();
    return 0;
}
```

UDP is even simpler — **there is no concept of a connection**; a `UdpEndpoint` is just a local port:

```cpp
struct Echo : UdpHandler {
    void on_read(UdpEndpoint& ep, std::error_code ec, Buf buf, std::size_t n,
                 const Address& from) override {
        if (!ec) ep.send_to(from, {nullptr, buf.data, n});   // reply to `from`
    }
};

UdpConfig cfg;
cfg.bind = Address::any(9001);
std::error_code ec;
auto ep = create_udp_endpoint(cfg, std::make_shared<Echo>(), nullptr, ec);
```

---

## Multi-Library Deployment in One Process (Must Read)

If **more than one module** in a process uses netmech (directly, or indirectly via modbusmech / httpmech / rtspmech / rtpmech), the deployment mode directly determines how many sets of io thread pools exist:

| Scenario | Requirement |
|---|---|
| Single exe, netmech used in only one place | Either static or shared library works |
| **Multiple modules** in the same process use netmech (including downstream protocol libraries) | **Must use the shared library**: netmech `-DNETMECH_LIBRARY_TYPE=SHARED`, downstream libraries `-DBUILD_SHARED_LIBS=ON` and **link** the shared netmech (do not link statically) |
| Whole application shares **one** io pool, thread count decided by the app | Shared library + `netmech::initialize(N)` (process-wide default pool; must be called **before** any library creates objects) |
| Want **multiple** independent pools (control-plane / media-plane isolation) | App creates a pool with `netmech::Runtime::create(Options{io_threads = M})` and injects it via each library's `create_*`; netmech's `Mechanism`/`SerialPort`/UDP factories already support this, modbusmech supports it, and other downstream libraries will follow |

**Why you can't statically link into multiple .so files**: a static library duplicates netmech's code and static data (io pools,
asio's thread-local state, …) into every module — one thread pool per module, and injecting one module's
`Runtime` into another static copy crashes inside asio (observed as SIGSEGV). Only a shared library can achieve
"one copy of code, one pool".

```cpp
int main() {
    // (1) Share one pool: thread count decided by the app (must precede any library object creation)
    (void)netmech::initialize(4);

    // (2) Or multiple pools: the app creates and injects each one
    // netmech::Runtime::Options o; o.io_threads = 2;
    // auto rt = netmech::Runtime::create(o);
    // auto mech = netmech::Mechanism::create(netmech::Mechanism::Config{}, rt);

    // ... use the protocol libraries (internally they use the same default pool / injected pool) ...

    // Shutdown: close each library's objects first, then stop the runtime
    // netmech::shutdown();
}
```

For details and verification data, see the "Sharing netmech Across Multiple Libraries" (`多库共享 netmech`) section of [`docs/packaging.md`](docs/packaging.md).

## TLS (In-Process Termination, v0.91)

Pass a `TlsConfig` to `listen()` / `connect()`, and the `Conn` your code receives is **already a plaintext stream** —
not a single line of `ConnHandler` needs to change. Plaintext and TLS can coexist on the same `Mechanism`.

```cpp
TlsConfig tls;
tls.cert_chain_file  = "server.crt";       // required on server (PEM, may include intermediate certs)
tls.private_key_file = "server.key";
tls.pinned_sha256    = "AB:CD:...";        // client: SHA-256 of peer certificate (self-signed scenarios)

ListenOptions  lo;  lo.tls  = tls;         // server
ConnectOptions co;  co.tls  = tls;         // client
mech->listen (Address::any(8443), link, lo);
mech->connect(Address{"10.0.0.5", 8443}, link, co);
```

Three things to know:

1. **`on_accept` / `on_linkup` fire only after the handshake succeeds**; handshake failure goes to
   `Linkable::on_accept_failed()` (server) / `on_linkfail()` (client), and there is **never** an `on_linkdown`.
2. **The client must pin or enable chain verification**; with neither, `connect()` rejects outright —
   "thinking it's encrypted while anyone can MITM" is not allowed. The default is **self-signed + fingerprint pin**.
3. **`close_notify` is best-effort** (`close()` is synchronous and non-blocking); conversely, an EOF without
   `close_notify` maps to `NetErrc::tls_truncated` rather than being silently treated as a normal EOF.
4. **The ALPN negotiation result** is in `Conn::alpn_protocol()` (`"h2"` / `"http/1.1"` / empty string for plaintext),
   so you can pick a handler directly in `on_accept` / `on_linkup` — the protocols themselves (h2 frames/streams) are not in this library.

Build: TLS is **not built by default** (zero third-party dependencies); it is built only with an explicit `-DNETMECH_TLS=ON`, and
**you must install OpenSSL first** (same behavior on Windows / Linux); if it is missing, configuration fails immediately with an error:

```bash
# Linux
sudo apt install -y libssl-dev
cmake -S . -B build -DNETMECH_TLS=ON

# Windows (vcpkg / official installer both work), tell CMake the path
cmake -S . -B build -DNETMECH_TLS=ON -DOPENSSL_ROOT_DIR=<OpenSSL prefix>
```

The default is **dynamic linking**, consistent on both platforms: **we ship only our own libraries** (`netmech.dll` /
`libnetmech.so`), and the OpenSSL runtime is provided by the consumer — on Windows that is
`libssl-3-x64.dll` + `libcrypto-3-x64.dll` (on PATH or in the exe's directory),
on Linux it is the system `libssl.so.3`. For single-file delivery, link OpenSSL statically
(`-DOPENSSL_USE_STATIC_LIBS=TRUE`; note that the CRT must also be `/MD`).
For full details (how fingerprints are computed, how failures are observed, known trade-offs, manual verification), see
[`docs/TLS.md`](docs/TLS.md).

## Three Must-Know Constraints

### ① Always Keep One Read in Flight

A TCP FIN **is only noticed on the next `read`**. If you don't start a read in `on_open` and never read again,
you receive no notification when the peer closes, and the connection hangs silently.

```cpp
bool on_open(std::shared_ptr<Conn> ep) override {
    return ep->read({nullptr, m_rx.data(), m_rx.size()});   // ← don't omit this line
}
```

### ② `write()` Returning `false` Is Not an Error

| Return value | Meaning | What to do next |
|---|---|---|
| `true` | Accepted; `on_write` will **definitely** be called once | Wait for the callback |
| `false` | **Not accepted**; no callback, buffer returned immediately | Three possible reasons: connection already closed / invalid argument / send queue full |

The third is **backpressure** — the correct reaction is to wait for the next `on_write` and try again, not to give up or drop the connection.
`Conn::set_send_queue_limit()` adjusts the threshold (default 2 MiB / 256 operations).

### ③ `close()` Behavior Is Determined by `Config::linger_zero`

| Value | Close method | Suitable for |
|---|---|---|
| `false` (default) | Normal four-way handshake; queued data guaranteed to be delivered | Request-response protocols (Modbus, etc.) |
| `true` | `SO_LINGER{1,0}` immediate RST, discards unsent data | High-frequency short connections, to avoid TIME_WAIT buildup |

> Note: with `linger_zero = false`, the actively closing side enters TIME_WAIT (about 2 minutes).
> If the connection establishment rate exceeds **~136 per second**, Windows's 16384 dynamic ports will be exhausted.

---

## Serial Ports

Asio's `serial_port` already handles platform differences internally (WaitCommEvent on Windows, termios on Linux),
so serial ports sit on the same `io_context` as sockets — **the threading model is completely identical**.

```cpp
#include <netmech/net.hpp>

class Sink : public netmech::SerialHandler {
public:
    void on_read(std::error_code ec, netmech::Buf buf, std::size_t n) override {
        if (ec) { return; }
        handle(static_cast<std::uint8_t*>(buf.data), n);
        port->read(netmech::Buf{nullptr, chunk, sizeof(chunk)});   // continue reading
    }
    netmech::SerialPort* port = nullptr;
    std::uint8_t chunk[1024];
};

netmech::SerialConfig cfg;
cfg.device    = "COM5";      // or "/dev/ttyUSB0"
cfg.baud_rate = 9600;
cfg.data_bits = 8;

std::error_code ec;
auto port = netmech::SerialPort::create(cfg, sink, ec);
port->read(netmech::Buf{nullptr, buf, sizeof(buf)});
port->write(netmech::ConstBuf{nullptr, data, len});
```

The interface is deliberately consistent with `Conn` (pull-mode reads + queued writes), with only two differences:

| | `Conn` | `SerialPort` |
|---|---|---|
| Address | `local_address()` / `remote_address()` | None (serial is point-to-point) |
| Keepalive | `enable_recv_keepalive` | None (unplugging only yields a read error; there is no FIN) |

**Serial ports are raw byte streams with no message boundaries.** `on_read` tells you "how much was read this time",
which may be half a frame or several frames coalesced together. Frame boundaries (Modbus RTU's 3.5-character silence) are decided by the upper layer.

### `drain()`

For RS-485 half-duplex, after sending you must "wait for the last byte to physically shift out" before releasing direction control. `on_write`
only means "it entered the kernel buffer", not "it has been sent".

Asio **does not expose `tcdrain` / `FlushFileBuffers`**, so `drain()` **estimates** based on baud rate:

```cpp
// 9600bps, 8N1 → 10 bits/char → 1.04ms → wait 2ms
```

This is good enough for USB-to-485 (converters that auto-control direction); for precision, call the platform's `tcdrain` at the application layer.

**It is a blocking call; do not call it from an io thread.**

### Verification

```bash
# Windows (create a pair with com0com)
./serial_check.exe COM5 COM6 9600

# Linux (create a pty pair with socat)
socat pty,raw,echo=0,link=/tmp/ttyV0 pty,raw,echo=0,link=/tmp/ttyV1 &
./serial_check /tmp/ttyV0 /tmp/ttyV1 9600
```

Does bidirectional send/receive + 256-byte loopback + drain; exit code 0 means everything passed.

---

## Build

### Windows (MSVC)

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

### Linux / WSL

```bash
sudo apt install -y build-essential cmake     # one-time
./build_linux.sh                              # configure + build + ctest
```

Requirements: CMake ≥ 3.16 and a C++17-capable compiler (MSVC 2019+ / GCC 9+).

### aarch64 Cross-Compilation

Use the Arm GNU Toolchain (`aarch64-none-linux-gnu-`, verified with 10.2-2020.11):

```bash
cmake -S . -B build-aarch64 \
      -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-linux-gnu.cmake \
      -DCMAKE_BUILD_TYPE=Release
cmake --build build-aarch64 -j$(nproc)
```

If the toolchain is installed elsewhere, override with `-DTOOLCHAIN_ROOT=/path/to/gcc-arm-...`.

The output is a standard aarch64 ELF, **minimum glibc 2.17**. For stripped-down target boards (missing libstdc++.so), link statically:

```bash
cmake -S . -B build-aarch64 \
      -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-linux-gnu.cmake \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_EXE_LINKER_FLAGS="-static -static-libstdc++ -static-libgcc"
```

#### Verifying the Artifacts with qemu on x86

Without a board, you can do a test run with qemu user-mode emulation first:

```bash
sudo apt install -y qemu-user          # note the package name is qemu-user (newer versions include the static binary)
export QEMU_LD_PREFIX=/opt/gcc-arm-10.2-2020.11-x86_64-aarch64-none-linux-gnu/aarch64-none-linux-gnu/libc
./build-aarch64/bin/netmech_ut         # binfmt invokes qemu automatically
```

`QEMU_LD_PREFIX` must point to the toolchain's bundled sysroot, otherwise you'll get
`Could not open '/lib/ld-linux-aarch64.so.1'`.

> ⚠️ qemu only counts as "quasi-real hardware": it can catch logic errors and missing dependencies, but **cannot catch**
> timing differences of real hardware (NIC interrupt coalescing, CPU scheduling, cache effects). In the end you still need to run once on the board.

### Build Options

| Option | Default | Description |
|---|---|---|
| `NETMECH_BUILD_TESTS` | ON | Build unit tests |
| `NETMECH_BUILD_EXAMPLES` | ON | Build the `echo` / `udp_echo` examples |
| `NETMECH_BUILD_BENCH` | OFF | Build stress and soak tools under `bench/` |
| `NETMECH_WARNINGS_AS_ERRORS` | OFF | Treat warnings in the **library and examples** as errors (used by CI); `test/` is exempt — tests just need to pass |

---

## Directory Structure

```
include/netmech/    Public headers
  common.hpp          initialize/shutdown, Address, Buf/ConstBuf, NetErrc
  conn.hpp            Conn (TCP connection), ReadMode, IdleInfo
  iohandler.hpp       ConnHandler (per-connection protocol handler)
  linkable.hpp        Linkable (who receives new connections)
  mechanism.hpp       Mechanism (runtime: listen / connect / operate by id)
  udp.hpp             UdpEndpoint / UdpHandler / UdpConfig
                      (including endpoint-level timer callbacks set_timer and port probing)
  net.hpp             Umbrella header; application code only needs to include this

src/                Implementation (8 .cpp files + internal headers)
test/               Unit tests
bench/              stress (concurrency/throughput), soak (long-running), bench_strand (overhead benchmark)
example/            TCP and UDP echo examples
docs/               Design documents and API documentation
```

---

## Documentation

| Document | Contents |
|---|---|
| [`docs/API.md`](docs/API.md) | Semantics, return values, and failure reasons for each interface |
| [`docs/TLS.md`](docs/TLS.md) | In-process TLS: configuration, fingerprint pinning, handshake semantics, known trade-offs, manual verification |
| [`docs/design/overview-design.md`](docs/design/overview-design.md) | Design trade-offs, threading model, stress-test data, implementation notes |

---

## Platform Support

| Platform | Compiler | Status |
|---|---|---|
| Windows 10/11 x64 | MSVC 2019 / 2022 | ✅ Verified |
| Linux x86_64 | GCC 15 (WSL2 Ubuntu) | ✅ Verified |
| Linux aarch64 | Arm GNU 10.2 (cross) | ✅ Cross-compilation passes (runtime verification pending on board) |

---

## Using in Other Projects (find_package)

Install first (default prefixes: Linux `/usr/local`, Windows `C:/Program Files/netmech`):

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
cmake --install build                  # add --prefix <path> to change the location
```

Then in your own project:

```cmake
find_package(netmech REQUIRED)
target_link_libraries(app PRIVATE netmech::netmech)
```

No need to hand-write `-I` / `-L` / `-l`: **headers and `Threads` (`ws2_32` / `mswsock` on Windows) come with the imported target**. The installed layout is:

```
<prefix>/include/netmech/*.hpp                           # only this library's headers
<prefix>/lib/libnetmech.a
<prefix>/lib/cmake/netmech/netmech{Config,ConfigVersion,Targets}.cmake
```

> **There is no Asio in the package.** Not a single line of `#include <asio/...>` appears in the public headers — Asio is used only in
> the `src/` implementation and is already compiled into the static library. To confirm: after installing, just write a consumer that only gets
> `-I <prefix>/include` and no Asio; if it compiles and links, it's correct.
> CI's `quality` job has a check guarding this boundary (it turns red if asio appears under `include/`).

When the install prefix is not in a default location, pass `-DCMAKE_PREFIX_PATH=<install prefix>` at configure time.

---

## Acknowledgements

This project's implementation and documentation were completed with the assistance of **DeepSeek-V4.1** — architecture decisions and acceptance are the author's responsibility;
see [AUTHORS.md](AUTHORS.md) for details.

---

## License

MIT, see [LICENSE](LICENSE).
