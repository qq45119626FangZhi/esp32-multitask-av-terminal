#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""AI 小智 · 局域网双向传输测速（上位机侧脚本，纯标准库）

用法：
    python net_speed.py 192.168.1.100              # 默认 TCP 通道，上下行各 8 MB
    python net_speed.py 192.168.1.100 --mb 32      # 加大到 32 MB
    python net_speed.py 192.168.1.100 --proto http # 走 HTTP（/api/upload 与 /download）
    python net_speed.py 192.168.1.100 --keep       # 保留设备上的测试文件

说明：
    * TCP 通道（设备 8080 端口，协议见 main/internet/xiaozhi_net.h）：
        上行 PUT <path> <len>  → 设备回 +OK，随后推 len 字节，写完回 +DONE
        下行 GET <path>        → 设备回 +OK <size>，随后推 size 字节
    * HTTP 通道（设备 80 端口）：
        上行 POST /api/upload?path=xiaozhi/upload/x.bin  （body = 原始字节）
        下行 GET  /download?path=xiaozhi/upload/x.bin
    * 速率按 1 KB = 1024 B 计算，另附 Mbps（1 Mbit = 1e6 bit）便于和 WiFi 标称值对照。
"""

import argparse
import http.client
import os
import socket
import sys
import time
import urllib.parse

CHUNK = 1024 * 1024  # 1 MB 一块，够大且不占太多内存
BENCH_TCP = "xiaozhi/upload/speed_bench.bin"
BENCH_HTTP = "xiaozhi/upload/speed_bench.bin"


def human_rate(nbytes, seconds):
    if seconds <= 0:
        return "0 KB/s"
    return "%.0f KB/s (%.1f Mbps)" % (nbytes / seconds / 1024.0, nbytes * 8 / seconds / 1e6)


def read_line(sock, limit=256):
    buf = bytearray()
    while len(buf) < limit:
        c = sock.recv(1)
        if not c:
            break
        if c == b"\n":
            break
        if c != b"\r":
            buf += c
    return buf.decode("utf-8", "replace")


def tcp_connect(ip, port, timeout=30.0):
    s = socket.create_connection((ip, port), timeout=timeout)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    return s


def tcp_cmd(ip, port, line):
    """发一条命令并读回一行应答（用于 DEL/PING 这类小命令）"""
    s = tcp_connect(ip, port, timeout=10)
    try:
        s.sendall((line + "\n").encode())
        return read_line(s)
    finally:
        s.close()


def tcp_put(ip, port, path, total, payload):
    s = tcp_connect(ip, port)
    try:
        s.sendall(("PUT %s %d\n" % (path, total)).encode())
        resp = read_line(s)
        if not resp.startswith("+OK"):
            raise RuntimeError("设备拒绝上传: %s" % resp)

        t0 = time.time()
        sent = 0
        while sent < total:
            n = min(len(payload), total - sent)
            s.sendall(payload[:n])
            sent += n
        done = read_line(s)
        dt = time.time() - t0
        if not done.startswith("+DONE"):
            raise RuntimeError("上传未完整: %s" % done)
        return sent, dt
    finally:
        s.close()


def tcp_get(ip, port, path):
    s = tcp_connect(ip, port)
    try:
        s.sendall(("GET %s\n" % path).encode())
        resp = read_line(s)
        if not resp.startswith("+OK"):
            raise RuntimeError("设备拒绝下载: %s" % resp)
        total = int(resp.split()[1])

        t0 = time.time()
        got = 0
        while got < total:
            data = s.recv(min(65536, total - got))
            if not data:
                break
            got += len(data)
        dt = time.time() - t0
        return got, dt
    finally:
        s.close()


def http_put(ip, port, path, total, payload):
    conn = http.client.HTTPConnection(ip, port, timeout=60)
    try:
        url = "/api/upload?path=%s&mkdir=1" % urllib.parse.quote(path)
        conn.putrequest("POST", url)
        conn.putheader("Content-Type", "application/octet-stream")
        conn.putheader("Content-Length", str(total))
        conn.endheaders()

        t0 = time.time()
        sent = 0
        while sent < total:
            n = min(len(payload), total - sent)
            conn.send(payload[:n])
            sent += n
        resp = conn.getresponse()
        body = resp.read()
        dt = time.time() - t0
        if resp.status != 200:
            raise RuntimeError("HTTP 上传失败 %d: %s" % (resp.status, body[:200]))
        return sent, dt
    finally:
        conn.close()


def http_get(ip, port, path):
    conn = http.client.HTTPConnection(ip, port, timeout=60)
    try:
        conn.request("GET", "/download?path=%s" % urllib.parse.quote(path))
        resp = conn.getresponse()
        if resp.status != 200:
            raise RuntimeError("HTTP 下载失败 %d: %s" % (resp.status, resp.read()[:200]))
        t0 = time.time()
        got = 0
        while True:
            data = resp.read(65536)
            if not data:
                break
            got += len(data)
        dt = time.time() - t0
        return got, dt
    finally:
        conn.close()


def main():
    ap = argparse.ArgumentParser(description="AI 小智 局域网上下行测速")
    ap.add_argument("ip", help="设备 IP（屏幕上 / 串口日志里的地址）")
    ap.add_argument("--proto", choices=["tcp", "http"], default="tcp", help="传输通道")
    ap.add_argument("--port", type=int, default=0, help="端口（默认 tcp=8080 / http=80）")
    ap.add_argument("--mb", type=int, default=8, help="测试数据量（MB，默认 8）")
    ap.add_argument("--keep", action="store_true", help="保留设备上的测试文件")
    args = ap.parse_args()

    port = args.port or (8080 if args.proto == "tcp" else 80)
    total = args.mb * 1024 * 1024
    remote = BENCH_TCP if args.proto == "tcp" else BENCH_HTTP
    payload = os.urandom(CHUNK)

    print("目标 %s:%d  通道=%s  数据量=%d MB" % (args.ip, port, args.proto.upper(), args.mb))

    try:
        print("\n[上行] 上位机 → 设备 ...")
        if args.proto == "tcp":
            n, dt = tcp_put(args.ip, port, remote, total, payload)
        else:
            n, dt = http_put(args.ip, port, remote, total, payload)
        print("  %d 字节 / %.2f s  =>  %s" % (n, dt, human_rate(n, dt)))

        print("\n[下行] 设备 → 上位机 ...")
        if args.proto == "tcp":
            n2, dt2 = tcp_get(args.ip, port, remote)
        else:
            n2, dt2 = http_get(args.ip, port, remote)
        print("  %d 字节 / %.2f s  =>  %s" % (n2, dt2, human_rate(n2, dt2)))

        ok = (n == total) and (n2 == total)
        print("\n结论：%s" % ("双向完整传输" if ok else "存在短传，请查看设备串口日志"))

        if not args.keep:
            if args.proto == "tcp":
                print("清理：%s" % tcp_cmd(args.ip, port, "DEL %s" % remote))
            else:
                print("HTTP 通道无删除接口，测试文件保留在 /sdcard/%s" % remote)
        return 0 if ok else 1
    except Exception as exc:  # noqa: BLE001 - 现场排查脚本，直接打印原因
        print("失败：%s" % exc, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
