#pragma once

#include <unistd.h>  // ::close

class UniqueFd {
public:
    // 1. 默认构造：持有一个无效 fd (-1)
    UniqueFd() noexcept : fd_(-1) {}

    // 2. 接管一个原始 fd（explicit 防止 int 偷偷隐式转成 UniqueFd）
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}

    // 3. 析构函数：TODO 如果 fd_ >= 0，调用 ::close(fd_)
    ~UniqueFd() noexcept {
        // TODO
        if(fd_ >= 0){
            ::close(fd_);
        }
    }

    // 4. 禁止拷贝构造 & 禁止拷贝赋值
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    // 5. 移动构造：TODO 把 other.fd_ 偷给当前对象的 fd_，再把 other.fd_ 置为 -1
    UniqueFd(UniqueFd&& other) noexcept : fd_(other.fd_) {
        // TODO
        other.fd_ = -1;
    }

    // 6. 移动赋值：TODO
    //    (1) 判断 if (this != &other) 防止自赋值
    //    (2) 调用 reset(other.fd_) 关闭自己原来的旧 fd 并接管新 fd
    //    (3) 把 other.fd_ 置为 -1
    //    (4) 返回 *this
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        // TODO
        if(this != &other){
            reset(other.fd_);
            other.fd_ = -1;
        }
        return *this;
    }

    // 辅助接口：
    // 获取原始 fd（不交出所有权，供 read/write/epoll_ctl 使用）
    int get() const noexcept { return fd_; }

    // 判断当前是否持有有效 fd
    bool valid() const noexcept { return fd_ >= 0; }

    // 释放当前旧 fd，并接管新 fd（默认 -1）
    void reset(int new_fd = -1) noexcept {
        // TODO: 如果 fd_ >= 0，先 ::close(fd_)；然后把 fd_ 设为 new_fd
        if(fd_ == new_fd)return;
        if(fd_ >= 0){
            ::close(fd_);
        }
        fd_ = new_fd;
    }

    // 主动交出所有权（返回当前 fd_，并把 fd_ 置为 -1，不调用 close）
    int release() noexcept {
        // TODO
        int r_fd_ = fd_;
        fd_ = -1;
        return r_fd_;
    }

private:
    int fd_;
};