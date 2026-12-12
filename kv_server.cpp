#include "lru_cache.hpp"
#include "protocol.hpp"
#include "unique_fd.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <netinet/in.h>
#include <string>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unordered_map>
#include <vector>

namespace {

// 单连接缓冲区硬上限：防恶意大包或慢客户端把内存撑爆（OOM）
constexpr size_t kMaxInBufSize  = 2 * 1024 * 1024;  // 2 MB
constexpr size_t kMaxOutBufSize = 4 * 1024 * 1024;  // 4 MB

volatile std::sig_atomic_t g_stop = 0;

void handle_signal(int) {
    g_stop = 1;
}

struct Conn {
    UniqueFd fd;
    std::string in_buf;   // 流式接收缓冲区（应对半包 / 粘包 / Pipeline）
    std::string out_buf;  // 待发送缓冲区（应对非阻塞 send 部分写入 / EAGAIN）
};

bool set_nonblocking(int fd) {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags == -1) return false;
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool mod_epoll(int epfd, int fd, uint32_t events) {
    epoll_event ev{};
    ev.events = events;
    ev.data.fd = fd;  // 铁律：只存 fd 整数，不存裸指针，防悬垂指针
    return ::epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ev) == 0;
}

UniqueFd create_listen_fd(uint16_t port) {
    UniqueFd lfd(::socket(AF_INET, SOCK_STREAM, 0));
    if (!lfd.valid()) return {};

    int opt = 1;
    ::setsockopt(lfd.get(), SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // 127.0.0.1
    addr.sin_port = htons(port);

    if (::bind(lfd.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        return {};
    }
    if (::listen(lfd.get(), 128) != 0) {
        return {};
    }
    if (!set_nonblocking(lfd.get())) {
        return {};
    }
    return lfd;
}

void close_conn(int epfd, std::unordered_map<int, Conn>& conns, int fd) {
    ::epoll_ctl(epfd, EPOLL_CTL_DEL, fd, nullptr);
    conns.erase(fd);
    std::cout << "[kv] closed fd=" << fd << " (active=" << conns.size() << ")\n";
}

bool flush_out_buf(int epfd, Conn& conn) {
    while (!conn.out_buf.empty()) {
        ssize_t n = ::send(conn.fd.get(), conn.out_buf.data(), conn.out_buf.size(), MSG_NOSIGNAL);
        if (n > 0) {
            conn.out_buf.erase(0, static_cast<size_t>(n));
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return mod_epoll(epfd, conn.fd.get(), EPOLLIN | EPOLLOUT);
        } else {
            return false;
        }
    }
    // LT 铁律：out_buf 发空必须立刻取消 EPOLLOUT，防止 CPU 100% 空转
    return mod_epoll(epfd, conn.fd.get(), EPOLLIN);
}

/*
 * TODO 1: 业务分发（将 1 条请求 Frame 交给 LruCache 执行，返回响应 Frame）
 * 约定：
 *   - 响应帧 resp.op 保持等于 req.op，resp.key 留空
 *   - Op::kSet：调用 cache.set(req.key, req.value)，resp.status = Status::kOk
 *   - Op::kGet：调用 cache.get(req.key, resp.value)
 *               命中 -> Status::kOk；未命中 -> Status::kNotFound
 *   - Op::kDel：调用 cache.del(req.key)
 *               删到 -> Status::kOk；未找到 -> Status::kNotFound
 */
minikv::Frame handle_request(minikv::LruCache& cache, const minikv::Frame& req) {
    minikv::Frame resp;
    resp.op = req.op;
    // TODO: 实现 SET / GET / DEL 分支
    if (req.op == minikv::Op::kSet) {
    cache.set(req.key, req.value);
    resp.status = minikv::Status::kOk;
    } else if (req.op == minikv::Op::kGet) {
    if (cache.get(req.key, resp.value)) {
        resp.status = minikv::Status::kOk;
    } else {
        resp.status = minikv::Status::kNotFound;
    }
    } else if (req.op == minikv::Op::kDel) {
    if (cache.del(req.key)) {
        resp.status = minikv::Status::kOk;
    } else {
        resp.status = minikv::Status::kNotFound;
    }
    } else {
    resp.status = minikv::Status::kBadRequest;
    }
    return resp;

}

/*
 * TODO 2: 处理某条连接的可读事件（流式收包 + Pipeline 连续拆包 + 有界缓冲保护）
 * 步骤：
 *   1. 调用 ::recv(conn.fd.get(), buf, sizeof(buf), 0)
 *      - n == 0：对端正常关闭，return false
 *      - n < 0 ：若是 EAGAIN/EWOULDBLOCK 则 return true；否则 return false
 *      - n > 0 ：追加到 conn.in_buf
 *   2. 读缓冲上限检查：若 conn.in_buf.size() > kMaxInBufSize，return false
 *   3. Pipeline 连续拆包循环 while (true)：
 *      - 调用 minikv::try_parse_frame(conn.in_buf, req, true)
 *      - ParseResult::kIncomplete -> break（半包，等后续字节）
 *      - ParseResult::kError      -> return false（非法协议，立刻断连）
 *      - ParseResult::kOk         -> 调 handle_request(cache, req) 得 resp
 *                                    将 minikv::encode_frame(resp) 追加到 conn.out_buf
 *                                    若 conn.out_buf.size() > kMaxOutBufSize，return false（慢客户端断连）
 *   4. 若 !conn.out_buf.empty()，调用 flush_out_buf(epfd, conn) 并返回其结果；否则 return true
 */
bool handle_read(int epfd, Conn& conn, minikv::LruCache& cache) {
    char buf[4096];
    // TODO: 按上面 4 步实现
    ssize_t n = ::recv(conn.fd.get(), buf, sizeof(buf), 0);
    if(n == 0)return false;
    else if(n < 0){
        if(errno == EAGAIN || errno == EWOULDBLOCK)return true;
        else return false;
    }
    else{
        conn.in_buf.append(buf, static_cast<size_t>(n));
    }
    if(conn.in_buf.size() > kMaxInBufSize)return false;
    while(true){
        minikv::Frame req;
        minikv::ParseResult res = minikv::try_parse_frame(conn.in_buf, req, true);

        if(res == minikv::ParseResult::kIncomplete)break;
        if(res == minikv::ParseResult::kError)return false;

        minikv::Frame resp = handle_request(cache, req);
        conn.out_buf.append(minikv::encode_frame(resp));
        if(conn.out_buf.size() > kMaxOutBufSize)return false;
    }
    if(!conn.out_buf.empty()){
        return flush_out_buf(epfd, conn);
    }
    return true;
}

}  // namespace

int main(int argc, char* argv[]) {
    uint16_t port = 9001;
    size_t capacity = minikv::LruCache::kDefaultCapacity;
    if (argc >= 2) port = static_cast<uint16_t>(std::atoi(argv[1]));
    if (argc >= 3) capacity = static_cast<size_t>(std::strtoull(argv[2], nullptr, 10));

    // 注册 SIGINT / SIGTERM，支持 Ctrl+C 优雅退出并触发 ASan 泄漏检测
    struct sigaction sa{};
    sa.sa_handler = handle_signal;
    ::sigemptyset(&sa.sa_mask);
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
    ::signal(SIGPIPE, SIG_IGN);

    UniqueFd listen_fd = create_listen_fd(port);
    if (!listen_fd.valid()) {
        std::cerr << "create_listen_fd failed: " << std::strerror(errno) << "\n";
        return 1;
    }

    UniqueFd epfd(::epoll_create1(EPOLL_CLOEXEC));
    if (!epfd.valid()) {
        std::cerr << "epoll_create1 failed: " << std::strerror(errno) << "\n";
        return 1;
    }

    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = listen_fd.get();
    if (::epoll_ctl(epfd.get(), EPOLL_CTL_ADD, listen_fd.get(), &ev) != 0) {
        std::cerr << "epoll_ctl add listen_fd failed: " << std::strerror(errno) << "\n";
        return 1;
    }

    minikv::LruCache cache(capacity);
    std::unordered_map<int, Conn> conns;
    std::vector<epoll_event> events(64);

    std::cout << "[kv] listening on 127.0.0.1:" << port
              << " (capacity=" << capacity << ")\n";

    while (!g_stop) {
        int nfds = ::epoll_wait(epfd.get(), events.data(), static_cast<int>(events.size()), -1);
        if (nfds < 0) {
            if (errno == EINTR) continue;  // SIGINT 唤醒后回到 while (!g_stop) 优雅退出
            std::cerr << "epoll_wait failed: " << std::strerror(errno) << "\n";
            break;
        }

        for (int i = 0; i < nfds; ++i) {
            int fd = events[i].data.fd;
            uint32_t ev_mask = events[i].events;

            if (fd == listen_fd.get()) {
                while (true) {
                    int cfd = ::accept(listen_fd.get(), nullptr, nullptr);
                    if (cfd < 0) break;

                    UniqueFd client_fd(cfd);
                    if (!set_nonblocking(cfd)) continue;

                    epoll_event cev{};
                    cev.events = EPOLLIN;
                    cev.data.fd = cfd;
                    if (::epoll_ctl(epfd.get(), EPOLL_CTL_ADD, cfd, &cev) != 0) continue;

                    conns.emplace(cfd, Conn{std::move(client_fd), {}, {}});
                    std::cout << "[kv] accepted fd=" << cfd << " (active=" << conns.size() << ")\n";
                }
                continue;
            }

            auto it = conns.find(fd);
            if (it == conns.end()) continue;

            if (ev_mask & (EPOLLERR | EPOLLHUP)) {
                close_conn(epfd.get(), conns, fd);
                continue;
            }

            bool alive = true;
            if (ev_mask & EPOLLIN) {
                alive = handle_read(epfd.get(), it->second, cache);
            }
            if (alive && (ev_mask & EPOLLOUT)) {
                alive = flush_out_buf(epfd.get(), it->second);
            }
            if (!alive) {
                close_conn(epfd.get(), conns, fd);
            }
        }
    }

    std::cout << "[kv] shutting down cleanly (active conns=" << conns.size()
              << ", cached keys=" << cache.size() << ")\n";
    return 0;
}
