#include "unique_fd.hpp"

#include <cassert>
#include <cerrno>
#include <fcntl.h>
#include <iostream>
#include <type_traits>
#include <unistd.h>
#include <utility>

// 编译期硬性校验：必须禁止拷贝，必须允许移动
static_assert(!std::is_copy_constructible_v<UniqueFd>, "UniqueFd must not be copyable");
static_assert(!std::is_copy_assignable_v<UniqueFd>, "UniqueFd must not be copy-assignable");
static_assert(std::is_move_constructible_v<UniqueFd>, "UniqueFd must be movable");
static_assert(std::is_move_assignable_v<UniqueFd>, "UniqueFd must be move-assignable");

static bool is_fd_open(int fd) {
    return ::fcntl(fd, F_GETFD) != -1 || errno != EBADF;
}

int main() {
    // 1. 默认构造
    {
        UniqueFd empty;
        assert(!empty.valid());
        assert(empty.get() == -1);
    }

    // 2. RAII 作用域结束自动 close
    int raw_r = -1, raw_w = -1;
    {
        int fds[2];
        assert(::pipe(fds) == 0);
        raw_r = fds[0];
        raw_w = fds[1];
        UniqueFd r(raw_r);
        UniqueFd w(raw_w);
        assert(r.valid() && w.valid());
        assert(is_fd_open(raw_r) && is_fd_open(raw_w));
    }
    assert(!is_fd_open(raw_r));
    assert(!is_fd_open(raw_w));

    // 3. 移动构造
    {
        int fds[2];
        assert(::pipe(fds) == 0);
        UniqueFd a(fds[0]);
        UniqueFd w(fds[1]);
        int target_fd = a.get();

        UniqueFd b(std::move(a));
        assert(!a.valid() && a.get() == -1);
        assert(b.valid() && b.get() == target_fd);
        assert(is_fd_open(target_fd));
    }

    // 4. 移动赋值（应自动关闭左侧旧 fd）
    {
        int fds1[2], fds2[2];
        assert(::pipe(fds1) == 0);
        assert(::pipe(fds2) == 0);
        UniqueFd dst(fds1[0]);
        UniqueFd w1(fds1[1]);
        UniqueFd src(fds2[0]);
        UniqueFd w2(fds2[1]);

        int old_dst_fd = dst.get();
        int new_src_fd = src.get();

        dst = std::move(src);
        assert(!is_fd_open(old_dst_fd));  // 旧 fd 必须已被关闭
        assert(!src.valid() && src.get() == -1);
        assert(dst.valid() && dst.get() == new_src_fd);
        assert(is_fd_open(new_src_fd));
    }

    // 5. 自移动赋值（不能把自己置为 -1 导致泄漏）
    {
        int fds[2];
        assert(::pipe(fds) == 0);
        UniqueFd u(fds[0]);
        UniqueFd w(fds[1]);
        int orig = u.get();

        UniqueFd& alias = u;
        u = std::move(alias);
        assert(u.valid() && u.get() == orig);
        assert(is_fd_open(orig));
    }

    // 6. reset 与 release
    {
        int fds[2];
        assert(::pipe(fds) == 0);
        UniqueFd r(fds[0]);
        UniqueFd w(fds[1]);
        int r_fd = r.get();
        int w_fd = w.get();

        // reset 相同 fd 不应误关
        r.reset(r_fd);
        assert(r.valid() && is_fd_open(r_fd));

        // reset() 应关闭
        r.reset();
        assert(!r.valid() && !is_fd_open(r_fd));

        // release() 交出所有权但不关闭
        int released = w.release();
        assert(released == w_fd);
        assert(!w.valid() && w.get() == -1);
        assert(is_fd_open(released));
        ::close(released);
        assert(!is_fd_open(released));
    }

    std::cout << "[PASS] All UniqueFd tests passed!" << std::endl;
    return 0;
}
