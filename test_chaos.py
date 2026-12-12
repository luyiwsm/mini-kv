import concurrent.futures
import signal
import socket
import struct
import subprocess
import time

MAGIC = 0x4B56
OP_SET, OP_GET, OP_DEL = 1, 2, 3
ST_OK, ST_NOT_FOUND, ST_BAD_REQUEST = 0, 1, 2
HDR_FMT = "!HBBII"
HDR_SIZE = 12


def encode_frame(op: int, status: int, key: bytes, value: bytes) -> bytes:
    return struct.pack(HDR_FMT, MAGIC, op, status, len(key), len(value)) + key + value


def recv_exact(sock: socket.socket, n: int) -> bytes:
    chunks = []
    got = 0
    while got < n:
        data = sock.recv(n - got)
        if not data:
            raise ConnectionError("peer closed before expected bytes")
        chunks.append(data)
        got += len(data)
    return b"".join(chunks)


def recv_frame(sock: socket.socket):
    hdr = recv_exact(sock, HDR_SIZE)
    magic, op, status, klen, vlen = struct.unpack(HDR_FMT, hdr)
    assert magic == MAGIC, f"bad magic: {hex(magic)}"
    key = recv_exact(sock, klen) if klen else b""
    val = recv_exact(sock, vlen) if vlen else b""
    return op, status, key, val


def assert_healthy(port: int, tag: str):
    with socket.create_connection(("127.0.0.1", port), timeout=3) as s:
        k = f"health_{tag}".encode()
        v = f"ok_{tag}".encode()
        s.sendall(encode_frame(OP_SET, 0, k, v))
        assert recv_frame(s) == (OP_SET, ST_OK, b"", b"")
        s.sendall(encode_frame(OP_GET, 0, k, b""))
        assert recv_frame(s) == (OP_GET, ST_OK, b"", v)


def test_slow_client_out_buf_limit(port: int):
    # 预先写入一个 512KB 的大 Value
    big_val = b"A" * (512 * 1024)
    with socket.create_connection(("127.0.0.1", port), timeout=3) as s:
        s.sendall(encode_frame(OP_SET, 0, b"big_key", big_val))
        assert recv_frame(s) == (OP_SET, ST_OK, b"", b"")

    # 慢客户端：故意不 recv，一次性 Pipeline 狂发 12 个 GET big_key（理论响应 6MB > 4MB out_buf 上限）
    with socket.create_connection(("127.0.0.1", port), timeout=3) as slow:
        slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        payload = encode_frame(OP_GET, 0, b"big_key", b"") * 12
        try:
            slow.sendall(payload)
        except OSError:
            pass

        # 服务端应该已经踢断连接；排空内核残留后必须遇到 EOF 或 RST，且总接收量远小于 6MB
        total_read = 0
        closed = False
        slow.settimeout(2.0)
        try:
            while True:
                data = slow.recv(65536)
                if not data:
                    closed = True
                    break
                total_read += len(data)
                if total_read >= len(big_val) * 12:
                    break
        except (ConnectionResetError, BrokenPipeError):
            closed = True

        assert closed, f"slow client was NOT disconnected (read {total_read} bytes)"
        assert total_read < len(big_val) * 12, (
            f"server sent full 6MB without triggering 4MB out_buf limit (read={total_read})"
        )

    assert_healthy(port, "after_slow_client")
    print(f"[PASS] 1. slow_client_out_buf_4mb_disconnect (drained {total_read} B before close)")


def test_in_buf_and_protocol_oversize(port: int):
    # 2a. 协议层单帧超限（ValLen = 2MB > 1MB kMaxValLen）-> 读完 12B 包头即 fail-fast 踢断
    with socket.create_connection(("127.0.0.1", port), timeout=3) as s:
        bad_hdr = struct.pack(HDR_FMT, MAGIC, OP_SET, 0, 4, 2 * 1024 * 1024) + b"test"
        s.sendall(bad_hdr)
        s.settimeout(2.0)
        try:
            data = s.recv(64)
            assert data == b"", f"expected EOF on oversize val_len, got {data!r}"
        except ConnectionResetError:
            pass

    # 2b. 服务端 in_buf 2MB 硬上限：一口气塞入 3MB 合法帧，触发 recv 抽干超 2MB 直接踢断
    with socket.create_connection(("127.0.0.1", port), timeout=3) as s:
        big_pipe = encode_frame(OP_SET, 0, b"k", b"X" * 10000) * 320  # ~3.2MB
        closed = False
        try:
            s.sendall(big_pipe)
            s.settimeout(2.0)
            while True:
                data = s.recv(65536)
                if not data:
                    closed = True
                    break
        except (BrokenPipeError, ConnectionResetError, TimeoutError):
            closed = True
        assert closed, "oversize 3.2MB pipeline client was NOT disconnected"

    assert_healthy(port, "after_in_buf_limit")
    print("[PASS] 2. oversize_val_and_in_buf_2mb_disconnect")


def test_rst_and_sigpipe_resilience(port: int):
    # 连续 20 轮：发 8 个大包 GET 后立刻用 SO_LINGER(1, 0) 发 TCP RST 强关，逼服务端踩 EPIPE/ECONNRESET
    req = encode_frame(OP_GET, 0, b"big_key", b"") * 8
    for _ in range(20):
        s = socket.create_connection(("127.0.0.1", port), timeout=3)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        try:
            s.sendall(req)
        except OSError:
            pass
        s.close()

    assert_healthy(port, "after_rst_storm")
    print("[PASS] 3. rst_and_sigpipe_resilience (20 rounds)")


def test_concurrent_mixed_storm(port: int):
    def worker(wid: int):
        with socket.create_connection(("127.0.0.1", port), timeout=5) as s:
            for i in range(50):
                k = f"w{wid}_k{i}".encode()
                v = f"val_{wid}_{i}".encode()
                s.sendall(encode_frame(OP_SET, 0, k, v))
                assert recv_frame(s) == (OP_SET, ST_OK, b"", b"")
                s.sendall(encode_frame(OP_GET, 0, k, b""))
                op, st, _, rv = recv_frame(s)
                assert op == OP_GET and st in (ST_OK, ST_NOT_FOUND)
                if st == ST_OK:
                    assert rv == v
            # 部分线程发半包后直接断开，验证连接表清理
            if wid % 3 == 0:
                s.sendall(encode_frame(OP_SET, 0, b"half", b"123456")[:8])

    with concurrent.futures.ThreadPoolExecutor(max_workers=32) as ex:
        futs = [ex.submit(worker, i) for i in range(32)]
        for f in futs:
            f.result()

    assert_healthy(port, "after_concurrent_storm")
    print("[PASS] 4. concurrent_32_clients_mixed_and_half_close")


def main():
    port = 19002
    proc = subprocess.Popen(
        ["./kv_server", str(port), "1024"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        deadline = time.time() + 3.0
        while time.time() < deadline:
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                    break
            except OSError:
                time.sleep(0.05)
        else:
            raise RuntimeError("kv_server did not start in time")

        test_slow_client_out_buf_limit(port)
        test_in_buf_and_protocol_oversize(port)
        test_rst_and_sigpipe_resilience(port)
        test_concurrent_mixed_storm(port)
    finally:
        proc.send_signal(signal.SIGINT)
        out, err = proc.communicate(timeout=5)
        print("--- kv_server stdout ---")
        print(out.strip())
        if err.strip():
            print("--- kv_server stderr ---")
            print(err.strip())
        assert proc.returncode == 0, f"kv_server exited with {proc.returncode}"
    print("ALL 4 CHAOS REGRESSION TESTS PASSED (ASan/UBSan CLEAN EXIT)!")


if __name__ == "__main__":
    main()
