// =============================================================================
//  netmech - 原生 socket 选项扩展点
// =============================================================================
//  文件    : netmech/socket_options.hpp
//  用途    : 让调用方在 netmech 自己的 socket 选项之外，继续对新建的 TCP
//            socket 设置平台特有选项（SO_KEEPALIVE、SO_RCVTIMEO 等）。
//  编码    : UTF-8
//
//  ★ 为什么提供原生句柄而不是再列一堆 bool
//  ---------------------------------------------------------------------------
//  netmech 只承诺跨平台公共选项（NODELAY / LINGER / 收发缓冲）。
//  平台特有选项数量多且语义差异大，逐个包成字段既包不全，也会把
//  平台宏带进公共头。因此这里提供**受控的逃生口**：回调拿到原始
//  socket 句柄和它当前的角色，由调用方自行调用 setsockopt。
//
//  ★ 边界
//  ---------------------------------------------------------------------------
//  * 只在 TCP 的 socket 上调用；不涉及 UDP / 串口。
//  * 回调可能在任意 io 线程上并发执行（listener 的 open 调用线程、
//    accept 线程、connect 调用线程），实现必须线程安全。
//  * 回调不得阻塞、不得抛出。抛出会被视为返回 invalid_argument。
//  * 返回值非空表示失败，netmech 会放弃对应 socket，不继续 bind/connect/
//    交付；具体语义见 `Mechanism::Config::socket_option_hook`。
//  * 原生句柄只在回调执行期间有效，不要保存后延后使用。
// =============================================================================
#pragma once

#include <cstdint>
#include <functional>
#include <system_error>

namespace netmech {

/// 回调被调用时 socket 所处的角色。
enum class SocketRole {
    listener,    ///< 监听 socket：已 open，尚未 bind/listen
    accepted,    ///< 服务端 accept 得到的连接 socket：已建立，尚未交给 Linkable
    connecting,  ///< 客户端主动连接的 socket：已 open，尚未 bind/connect
};

/// 原生 socket 选项回调。
///
/// @param[in] native_handle 原生 socket 句柄：Windows 上是 `SOCKET`，POSIX 上
///                          是文件描述符。分别可直接转换为 `SOCKET` / `int`。
/// @param[in] role          当前 socket 的角色。
/// @return 空 error_code = 成功；非空 = 失败，由 netmech 按角色处理。
using SocketOptionHook =
    std::function<std::error_code(std::uintptr_t native_handle, SocketRole role)>;

} // namespace netmech
