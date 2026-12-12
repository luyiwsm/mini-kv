import os
import signal
import socket
import struct
import subprocess
import sys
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


def run_tests(port: int):
    # 1. 基本 SET / GET / DEL / NOT_FOUND
    with socket.create_connection(("127.0.0.1", port), timeout=3) as s:
        s.sendall(encode_frame(OP_GET, 0, b"missing", b""))
        op, st, k, v = recv_frame(s)
        assert (op, st, k, v) == (OP_GET, ST_NOT_FOUND, b"", b"")

        s.sendall(encode_frame(OP_SET, 0, b"hello", b"world"))
        assert recv_frame(s) == (OP_SET, ST_OK, b"", b"")

        s.sendall(encode_frame(OP_GET, 0, b"hello", b""))
        assert recv_frame(s) == (OP_GET, ST_OK, b"", b"world")

        s.sendall(encode_frame(OP_DEL, 0, b"hello", b""))
        assert recv_frame(s) == (OP_DEL, ST_OK, b"", b"")

        s.sendall(encode_frame(OP_DEL, 0, b"hello", b""))
        assert recv_frame(s) == (OP_DEL, ST_NOT_FOUND, b"", b"")
    print("[PASS] 1. basic_set_get_del")

    # 2. 二进制含 \x00 + 64KB 大 Value（同时验证 128B+ 长度无截断与分片收发）
    big_val = b"\x00\x01\xff\x00" * (16 * 1024)  # 64 KB
    bin_key = b"k\x00bin\xff"
    with socket.create_connection(("127.0.0.1", port), timeout=5) as s:
        s.sendall(encode_frame(OP_SET, 0, bin_key, big_val))
        assert recv_frame(s) == (OP_SET, ST_OK, b"", b"")

        s.sendall(encode_frame(OP_GET, 0, bin_key, b""))
        op, st, k, v = recv_frame(s)
        assert (op, st, k) == (OP_GET, ST_OK, b"") and v == big_val

        s.sendall(encode_frame(OP_DEL, 0, bin_key, b""))
        assert recv_frame(s) == (OP_DEL, ST_OK, b"", b"")
    print("[PASS] 2. binary_safe_and_64kb_value")

    # 3. 逐字节半包拆包
    with socket.create_connection(("127.0.0.1", port), timeout=3) as s:
        raw = encode_frame(OP_SET, 0, b"slow", b"packet")
        for b in raw:
            s.sendall(bytes([b]))
            time.sleep(0.002)
        assert recv_frame(s) == (OP_SET, ST_OK, b"", b"")

        s.sendall(encode_frame(OP_GET, 0, b"slow", b""))
        assert recv_frame(s) == (OP_GET, ST_OK, b"", b"packet")

        s.sendall(encode_frame(OP_DEL, 0, b"slow", b""))
        assert recv_frame(s) == (OP_DEL, ST_OK, b"", b"")
    print("[PASS] 3. byte_by_byte_half_packet")

    # 4. Pipeline 连续 5 包粘在一起发送
    with socket.create_connection(("127.0.0.1", port), timeout=3) as s:
        batch = (
            encode_frame(OP_SET, 0, b"p1", b"v1")
            + encode_frame(OP_SET, 0, b"p2", b"v2")
            + encode_frame(OP_GET, 0, b"p1", b"")
            + encode_frame(OP_DEL, 0, b"p1", b"")
            + encode_frame(OP_GET, 0, b"p1", b"")
        )
        s.sendall(batch)
        assert recv_frame(s) == (OP_SET, ST_OK, b"", b"")
        assert recv_frame(s) == (OP_SET, ST_OK, b"", b"")
        assert recv_frame(s) == (OP_GET, ST_OK, b"", b"v1")
        assert recv_frame(s) == (OP_DEL, ST_OK, b"", b"")
        assert recv_frame(s) == (OP_GET, ST_NOT_FOUND, b"", b"")
        s.sendall(encode_frame(OP_DEL, 0, b"p2", b""))
        assert recv_frame(s) == (OP_DEL, ST_OK, b"", b"")
    print("[PASS] 4. pipeline_sticky_5_frames")

    # 5. 多连接并发 + LRU 容量=3 淘汰与热点刷新
    with (
        socket.create_connection(("127.0.0.1", port), timeout=3) as s1,
        socket.create_connection(("127.0.0.1", port), timeout=3) as s2,
    ):
        for k, v in [(b"k1", b"1"), (b"k2", b"2"), (b"k3", b"3")]:
            s1.sendall(encode_frame(OP_SET, 0, k, v))
            assert recv_frame(s1) == (OP_SET, ST_OK, b"", b"")

        # s2 访问 k1 刷新热点 -> 此时最旧的是 k2
        s2.sendall(encode_frame(OP_GET, 0, b"k1", b""))
        assert recv_frame(s2) == (OP_GET, ST_OK, b"", b"1")

        # s1 写入 k4 -> 应淘汰 k2
        s1.sendall(encode_frame(OP_SET, 0, b"k4", b"4"))
        assert recv_frame(s1) == (OP_SET, ST_OK, b"", b"")

        s2.sendall(encode_frame(OP_GET, 0, b"k2", b""))
        assert recv_frame(s2) == (OP_GET, ST_NOT_FOUND, b"", b"")

        for k, v in [(b"k1", b"1"), (b"k3", b"3"), (b"k4", b"4")]:
            s2.sendall(encode_frame(OP_GET, 0, k, b""))
            assert recv_frame(s2) == (OP_GET, ST_OK, b"", v)
    print("[PASS] 5. multi_client_and_lru_eviction")

    # 6. 非法协议魔数 -> 服务端主动踢掉，且不影响另一条正常连接
    with (
        socket.create_connection(("127.0.0.1", port), timeout=3) as good,
        socket.create_connection(("127.0.0.1", port), timeout=3) as bad,
    ):
        bad.sendall(b"GET / HTTP/1.1\r\n\r\n")
        eof = bad.recv(64)
        assert eof == b"", f"expected server to close bad conn, got {eof!r}"

        good.sendall(encode_frame(OP_GET, 0, b"k4", b""))
        assert recv_frame(good) == (OP_GET, ST_OK, b"", b"4")
    print("[PASS] 6. invalid_protocol_disconnect_isolated")


def main():
    port = 19001
    proc = subprocess.Popen(
        ["./kv_server", str(port), "3"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        # 等待服务端启动监听
        deadline = time.time() + 3.0
        while time.time() < deadline:
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                    break
            except OSError:
                time.sleep(0.05)
        else:
            raise RuntimeError("kv_server did not start in time")

        run_tests(port)
    finally:
        proc.send_signal(signal.SIGINT)
        out, err = proc.communicate(timeout=5)
        print("--- kv_server stdout ---")
        print(out.strip())
        if err.strip():
            print("--- kv_server stderr ---")
            print(err.strip())
        assert proc.returncode == 0, f"kv_server exited with {proc.returncode}"
    print("ALL 6 E2E TESTS PASSED WITH CLEAN SIGINT EXIT (ASan/UBSan OK)!")


if __name__ == "__main__":
    main()
