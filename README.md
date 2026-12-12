# mini-kv

mini-kv 是基于 C++17 和 Linux epoll 的 TCP 内存键值缓存服务。服务端以单线程、非阻塞方式处理连接，通过二进制协议提供 SET、GET、DEL，容量满时按 LRU 淘汰。服务端使用 C++ 标准库和 Linux 系统接口，测试和压测脚本使用 Python 标准库。构建开启 `-Wall -Wextra`，调试构建通过 ASan 和 UBSan 验证。

## 四层架构

```text
TCP client
    |
kv_server.cpp
    |-- protocol.hpp
    |-- lru_cache.hpp
    +-- unique_fd.hpp
```

- `kv_server.cpp`（网络层）使用 epoll LT 管理非阻塞连接，将请求分派给缓存。每条连接的输入缓冲上限为 2 MiB，输出缓冲上限为 4 MiB，超限时关闭连接。
- `protocol.hpp`（协议层）编码请求和响应，从 TCP 字节流拆帧，处理半包及流水线请求。
- `lru_cache.hpp`（存储层）用哈希表和双向链表实现定容 LRU。读取命中或覆写时更新访问顺序，满容插入时淘汰最久未使用的条目。
- `unique_fd.hpp`（资源层）以 RAII 管理文件描述符。所有权可以移动，析构时关闭仍持有的描述符。

## 二进制协议

请求和响应共用 12 字节（12 B）包头。多字节整数采用网络大端序，包头后依次是 Key 和 Value 的原始字节。

| 字节偏移 | 字段 | 类型 | 取值 |
| --- | --- | --- | --- |
| 0–1 | Magic | uint16 | `0x4B56`（ASCII `KV`） |
| 2 | Op | uint8 | `1 = SET`，`2 = GET`，`3 = DEL` |
| 3 | Status | uint8 | `0 = OK`，`1 = NOT_FOUND`，`2 = BAD_REQUEST` |
| 4–7 | KeyLen | uint32 | Key 字节数，上限 1,024 B（1 KiB） |
| 8–11 | ValLen | uint32 | Value 字节数，上限 1,048,576 B（1 MiB） |

请求将 Status 填为 0，KeyLen 必须大于 0，GET 和 DEL 的 ValLen 必须为 0。响应沿用请求的 Op，KeyLen 为 0，仅 GET 命中时携带缓存中的值。包头或请求字段校验失败时，服务端关闭该连接。

## 构建与运行

在 Linux 或 WSL 的项目目录中使用 GNU Make、支持 C++17 的 g++ 和 Python 3。

```bash
make                      # 构建调试版及三个 C++ 单测
./kv_server               # 默认 127.0.0.1:9001，容量 1024 条
```

用法为 `./kv_server [port] [capacity]`，容量按条目数计。按 Ctrl+C 退出。

```bash
make test                 # 构建调试版，运行 C++ 单测、E2E 和异常回归
make release              # 用 -O2 构建 kv_server_release
make bench                # 构建 release 版并运行压测
make clean                # 删除编译产物
```

从干净目录完整验收可执行 `make clean && make test && make release`。E2E 和异常回归分别在回环端口 19001 和 19002 启动 `./kv_server`。压测在端口 19003 启动 `./kv_server_release`。

## 测试结果

| 测试 | 通过项数 | 覆盖范围 |
| --- | ---: | --- |
| `test_unique_fd` | 6 | 默认构造、析构关闭、移动构造、移动赋值、自移动、reset/release |
| `test_protocol` | 8 | 大端编解码、二进制内容、响应、半包、流水线及非法帧 |
| `test_lru_cache` | 7 | 读写、淘汰、访问刷新、覆写、删除、二进制内容、默认容量 |
| `test_e2e.py` | 6 | SET/GET/DEL、64 KiB 二进制值、逐字节半包、流水线、多连接 LRU、非法帧隔离 |
| `test_chaos.py` | 4 | 输出缓冲上限、超长帧与输入缓冲场景、TCP RST、并发与半包断连 |

异常回归覆盖以下场景。

1. 慢客户端积压大值响应，超过 4 MiB 的 `out_buf` 上限后断连。
2. 包头声明 2 MiB Value 的超长帧被拒绝。另发送约 3.2 MB 的合法帧流水线探测 2 MiB 的 `in_buf` 上限，该分支将收发超时也计为通过。
3. 连续 20 轮 TCP RST 后，服务端仍能处理正常请求，且未因 SIGPIPE 退出。
4. 32 个并发客户端交错执行 SET/GET，其中 11 个按线程编号在发送半包后断开。

调试构建的 C++ 单测、E2E 和异常回归全部通过，退出时 ASan/UBSan 未报告错误或泄漏。

## 压测记录

此前实测使用 WSL2 回环、`-O2` 服务端和 Python 客户端。负载为 50% SET / 50% GET，SET 写入 64 B Value。键空间为 2,000 个，缓存容量为 1,024 条，多连接负载会触发 LRU 淘汰。

| 连接数 | Pipeline | 请求数 | QPS | P50（ms） | P99（ms） |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 1 | 10,000 | 3,610 | 0.218 | 0.861 |
| 16 | 1 | 32,000 | 7,682 | 1.726 | 8.709 |
| 8 | 16 | 128,000 | 17,969 | 6.682 | 13.414 |

P50 和 P99 衡量发送一批请求到收齐该批响应的时间。Python 客户端的多线程执行受 GIL 限制，吞吐量包含客户端开销。

## 设计边界

当前实现为单线程内存缓存，暂不包含持久化、TTL 和集群复制。
