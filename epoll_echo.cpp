#include "unique_fd.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <netinet/in.h>
#include <string>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unordered_map>
#include <vector>

struct Conn {
    UniqueFd fd;
    std::string out_buf;  // 待发送缓冲区（应对非阻塞 send 部分写入 / EAGAIN）
};

// 将 fd 设为非阻塞模式（O_NONBLOCK）
static bool set_nonblocking(int fd) {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags == -1) return false;
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

// 修改 epoll 中某个 fd 关注的事件掩码
static bool mod_epoll(int epfd, int fd, uint32_t events) {
    epoll_event ev{};
    ev.events = events;
    ev.data.fd = fd;  // 铁律：只存 fd 整数，不存裸指针，彻底杜绝悬垂指针
    return ::epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ev) == 0;
}

// 创建非阻塞监听 socket，返回 UniqueFd（失败返回空 UniqueFd）
static UniqueFd create_listen_fd(uint16_t port) {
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
    return lfd;  // 返回局部 UniqueFd，编译器自动移动（NRVO / move）
}

// 统一关闭并清理连接：先从 epoll 摘除，再从 map 抹掉（UniqueFd 析构会自动 ::close）
static void close_conn(int epfd, std::unordered_map<int, Conn>& conns, int fd) {
    ::epoll_ctl(epfd, EPOLL_CTL_DEL, fd, nullptr);
    conns.erase(fd);
    std::cout << "[server] closed fd=" << fd << " (active=" << conns.size() << ")\n";
}

// 尝试把 conn.out_buf 里的数据往内核发送缓冲区写
// 返回 false 表示发生致命错误需要断开连接
static bool flush_out_buf(int epfd, Conn& conn) {
    while (!conn.out_buf.empty()) {
        ssize_t n = ::send(conn.fd.get(), conn.out_buf.data(), conn.out_buf.size(), MSG_NOSIGNAL);
        if (n > 0) {
            conn.out_buf.erase(0, static_cast<size_t>(n));
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            // TODO 4a: 内核发送缓冲区满了，没发完。
            //          需要把该 fd 的 epoll 事件改成 EPOLLIN | EPOLLOUT，然后 return true;
            if(!mod_epoll(epfd, conn.fd.get(), EPOLLIN | EPOLLOUT)){
                return false;
            }
            return true;
        } else {
            return false;  // 对端断开或其它致命错误
        }
    }

    // TODO 4b: 如果能走到这里且 conn.out_buf.empty()，说明全部发完了！
    //          LT 模式下必须立刻取消 EPOLLOUT（改回只关注 EPOLLIN），否则会空转打满 CPU。
    if(!mod_epoll(epfd, conn.fd.get(), EPOLLIN)){
        return false;
    }
    return true;
}

int main() {
    constexpr uint16_t kPort = 9000;
    UniqueFd listen_fd = create_listen_fd(kPort);
    if (!listen_fd.valid()) {
        std::cerr << "create_listen_fd failed: " << std::strerror(errno) << "\n";
        return 1;
    }

    // TODO 1:
    //   (1) 用 UniqueFd 包装 ::epoll_create1(EPOLL_CLOEXEC) 得到 epfd，并检查 epfd.valid()
    //   (2) 构造 epoll_event ev{}，设置 ev.events = EPOLLIN 和 ev.data.fd = listen_fd.get()
    //   (3) 调用 ::epoll_ctl(epfd.get(), EPOLL_CTL_ADD, listen_fd.get(), &ev) 注册监听 fd
    UniqueFd epfd(::epoll_create1(EPOLL_CLOEXEC));
    if(!epfd.valid()){
        std::cerr<<"epoll_createl error!\n";
        return 1;
    }    
    std::unordered_map<int, Conn> conns;
    std::vector<epoll_event> events(64);
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = listen_fd.get();
    if(::epoll_ctl(epfd.get(), EPOLL_CTL_ADD, listen_fd.get(), &ev)){
        std::cerr << "epoll_ctl add listen_fd failed!\n";
        return 1;
    }
    std::cout << "[server] epoll echo listening on 127.0.0.1:" << kPort << "\n";

    while (true) {
        int nfds = ::epoll_wait(epfd.get(), events.data(), static_cast<int>(events.size()), -1);
        if (nfds < 0) {
            if (errno == EINTR) continue;  // 被信号打断，重试
            std::cerr << "epoll_wait failed: " << std::strerror(errno) << "\n";
            break;
        }

        for (int i = 0; i < nfds; ++i) {
            int fd = events[i].data.fd;
            uint32_t ev_mask = events[i].events;

            // 分支 A：有新客户端连入
            if (fd == listen_fd.get()) {
                // TODO 2:
                //   用 while (true) 循环调用 ::accept(listen_fd.get(), nullptr, nullptr)
                //   - 若 cfd < 0：如果是 EAGAIN/EWOULDBLOCK 就 break；否则 break
                //   - 把 cfd 设为非阻塞 set_nonblocking(cfd)
                //   - 用 ::epoll_ctl(..., EPOLL_CTL_ADD, ...) 注册 cfd 关注 EPOLLIN
                //   - 存入哈希表：conns.emplace(cfd, Conn{UniqueFd(cfd), {}});
                //   - 打印一句日志：[server] accepted fd=...
                while (true) {
                    int cfd = ::accept(listen_fd.get(), nullptr, nullptr);
                    if (cfd < 0) break;

                    UniqueFd client_fd(cfd);  // 立刻交给 RAII 托管，下面任何失败分支 continue 都会自动 close
                    if (!set_nonblocking(cfd)) continue;

                    epoll_event cev{};
                    cev.events = EPOLLIN;
                    cev.data.fd = cfd;
                    if (::epoll_ctl(epfd.get(), EPOLL_CTL_ADD, cfd, &cev) != 0) continue;

                    conns.emplace(cfd, Conn{std::move(client_fd), {}});
                    std::cout << "[server] accepted fd=" << cfd << " (active=" << conns.size() << ")\n";
                }
                
            }

            // 分支 B：已有客户端连接触发事件（通过 fd 查表，防止前一个事件已删掉它）
            auto it = conns.find(fd);
            if (it == conns.end()) continue;

            if (ev_mask & (EPOLLERR | EPOLLHUP)) {
                close_conn(epfd.get(), conns, fd);
                continue;
            }

            bool alive = true;
            if (ev_mask & EPOLLIN) {
                char buf[4096];
                // TODO 3:
                //   调用 ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                //   - 若 n > 0：把数据追加到 it->second.out_buf.append(buf, static_cast<size_t>(n))
                //               然后调用 alive = flush_out_buf(epfd.get(), it->second);
                //   - 若 n == 0：对端正常关闭，alive = false;
                //   - 若 n < 0：如果不是 (errno == EAGAIN || errno == EWOULDBLOCK)，则 alive = false;
                (void)buf;
                ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                if(n > 0){
                    it->second.out_buf.append(buf, static_cast<size_t>(n));
                    alive = flush_out_buf(epfd.get(), it->second);
                }
                else if(n == 0){
                    alive = false;
                }
                else if(!(errno == EAGAIN || errno == EWOULDBLOCK)){
                    alive = false;
                }
                
            }

            if (alive && (ev_mask & EPOLLOUT)) {
                alive = flush_out_buf(epfd.get(), it->second);
            }

            if (!alive) {
                close_conn(epfd.get(), conns, fd);
            }
        }
    }

    return 0;
}
