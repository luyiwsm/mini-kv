import concurrent.futures
import signal
import socket
import struct
import subprocess
import time

MAGIC = 0x4B56
OP_SET, OP_GET, OP_DEL = 1, 2, 3
ST_OK, ST_NOT_FOUND = 0, 1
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
            raise ConnectionError("peer closed")
        chunks.append(data)
        got += len(data)
    return b"".join(chunks)


def recv_frame(sock: socket.socket):
    hdr = recv_exact(sock, HDR_SIZE)
    magic, op, status, klen, vlen = struct.unpack(HDR_FMT, hdr)
    assert magic == MAGIC
    if klen:
        recv_exact(sock, klen)
    if vlen:
        recv_exact(sock, vlen)
    return op, status


def percentile(sorted_vals, p):
    if not sorted_vals:
        return 0.0
    idx = min(len(sorted_vals) - 1, int(len(sorted_vals) * p / 100.0))
    return sorted_vals[idx]


def run_bench(port: int, conns: int, batches_per_conn: int, pipeline: int, val_size: int = 64):
    val = b"V" * val_size
    keys = [f"key_{i:04d}".encode() for i in range(2000)]

    def worker(wid: int):
        latencies_ms = []
        with socket.create_connection(("127.0.0.1", port), timeout=10) as s:
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            for b in range(batches_per_conn):
                buf = bytearray()
                for p in range(pipeline):
                    idx = (wid * 131 + b * pipeline + p) % len(keys)
                    if (b * pipeline + p) % 2 == 0:
                        buf.extend(encode_frame(OP_SET, 0, keys[idx], val))
                    else:
                        buf.extend(encode_frame(OP_GET, 0, keys[idx], b""))
                t0 = time.perf_counter()
                s.sendall(buf)
                for _ in range(pipeline):
                    op, st = recv_frame(s)
                    assert st in (ST_OK, ST_NOT_FOUND)
                t1 = time.perf_counter()
                latencies_ms.append((t1 - t0) * 1000.0)
        return latencies_ms

    t_start = time.perf_counter()
    all_lats = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=conns) as ex:
        futs = [ex.submit(worker, i) for i in range(conns)]
        for f in futs:
            all_lats.extend(f.result())
    elapsed = time.perf_counter() - t_start

    total_reqs = conns * batches_per_conn * pipeline
    qps = total_reqs / elapsed
    all_lats.sort()
    p50 = percentile(all_lats, 50)
    p95 = percentile(all_lats, 95)
    p99 = percentile(all_lats, 99)
    print(
        f"[BENCH] conns={conns:2d} pipeline={pipeline:2d} | "
        f"reqs={total_reqs:6d} | time={elapsed:5.2f}s | "
        f"QPS={qps:9.0f} | batch_lat(ms) P50={p50:.3f} P95={p95:.3f} P99={p99:.3f}"
    )


def main():
    port = 19003
    proc = subprocess.Popen(
        ["./kv_server_release", str(port), "1024"],
        stdout=subprocess.DEVNULL,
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
            raise RuntimeError("kv_server_release did not start in time")

        print("=== mini-kv Benchmark (Release -O2, 50% SET / 50% GET, 64B val, 2000 keys -> 1024 LRU) ===")
        run_bench(port, conns=1, batches_per_conn=10000, pipeline=1)
        run_bench(port, conns=16, batches_per_conn=2000, pipeline=1)
        run_bench(port, conns=8, batches_per_conn=1000, pipeline=16)
    finally:
        proc.send_signal(signal.SIGINT)
        _, err = proc.communicate(timeout=5)
        if err.strip():
            print("stderr:", err.strip())
        assert proc.returncode == 0


if __name__ == "__main__":
    main()
