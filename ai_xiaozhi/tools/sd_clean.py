#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""清空设备 SD 卡（保留指定顶层目录，默认保留 map）

不走固件新增接口，只复用设备已有的 8080 TCP 通道（协议见 main/internet/xiaozhi_net.h）：
    LS <dir>   -> +OK <n> 然后 n 行 "<d|f> <size> <name>"
    DEL <path> -> +OK / -ERR

清理规则：
    1. 删除所有文件（任意深度），但完全跳过保留目录的整棵子树（默认 map）；
    2. 保留目录之外的**空子目录**也会删掉（如 xiaozhi/record/2026-11-28）；
    3. 默认**顶层目录本身保留**（xiaozhi / map ...），
       因为固件的录像/日志/OTA 都依赖这些目录已存在，删掉会导致录像建目录失败；
    4. 加 --all-dirs 时顶层目录也一起删（只留 --keep 列表），
       删完**必须重启设备**，让固件挂载时重新创建 /sdcard/xiaozhi/{record,door,log,config,ota,upload}。

用法：
    python sd_clean.py 10.229.40.139                 # 只预览，不删（默认）
    python sd_clean.py 10.229.40.139 --yes           # 真正执行
    python sd_clean.py 10.229.40.139 --keep map,cfg --yes
    python sd_clean.py 10.229.40.139 --all-dirs --yes   # 连顶层目录一起删，只留 map
    python sd_clean.py 10.229.40.139 --port 8080
"""

import argparse
import socket
import sys

KEEP_DEFAULT = ["map"]


class Dev(object):
    def __init__(self, ip, port, timeout=30.0):
        self.sock = socket.create_connection((ip, port), timeout=timeout)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def line(self, limit=4096):
        buf = bytearray()
        while len(buf) < limit:
            c = self.sock.recv(1)
            if not c:
                break
            if c == b"\n":
                break
            if c != b"\r":
                buf += c
        return buf.decode("utf-8", "replace")

    def cmd(self, text):
        self.sock.sendall((text + "\n").encode("utf-8"))
        return self.line()

    def ls(self, rel):
        """返回 [(type, size, name), ...]"""
        resp = self.cmd("LS %s" % rel if rel else "LS ")
        if not resp.startswith("+OK"):
            raise RuntimeError("LS %s 失败: %s" % (rel or "/", resp))
        n = int(resp.split()[1])
        out = []
        for _ in range(n):
            row = self.line()
            if not row:
                break
            parts = row.split(" ", 2)
            if len(parts) < 3:
                continue
            kind, size, name = parts[0], parts[1], parts[2]
            out.append((kind, int(size) if size.isdigit() else 0, name))
        return out

    def delete(self, rel):
        return self.cmd("DEL %s" % rel)


def join(rel, name):
    return name if not rel else "%s/%s" % (rel, name)


def main():
    ap = argparse.ArgumentParser(description="清空设备 SD 卡（保留指定顶层目录）")
    ap.add_argument("ip")
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--keep", default=",".join(KEEP_DEFAULT), help="保留的顶层目录，逗号分隔")
    ap.add_argument("--yes", action="store_true", help="真正执行删除（默认只预览）")
    ap.add_argument("--all-dirs", action="store_true",
                    help="连同顶层目录一起删除（只留 --keep），删完需重启设备重建目录")
    args = ap.parse_args()

    keep = set(x.strip().lower() for x in args.keep.split(",") if x.strip())
    dry = not args.yes
    stats = {"files": 0, "bytes": 0, "dirs": 0, "fail": 0}
    failed = []

    def walk(rel, depth):
        try:
            entries = dev.ls(rel)
        except Exception as exc:  # noqa: BLE001 - 现场脚本，打印原因继续
            print("  [跳过] %s: %s" % (rel or "/", exc))
            stats["fail"] += 1
            return

        # 1) 先删文件
        for kind, size, name in entries:
            if kind != "f":
                continue
            path = join(rel, name)
            stats["files"] += 1
            stats["bytes"] += size
            if dry:
                print("  DEL  %-58s %8d" % (path, size))
            else:
                r = dev.delete(path)
                if r.startswith("+OK"):
                    print("  DEL  %-58s %8d  ok" % (path, size))
                else:
                    print("  DEL  %-58s %8d  FAIL %s" % (path, size, r))
                    stats["fail"] += 1
                    failed.append(path)

        # 2) 再递归目录
        for kind, _size, name in entries:
            if kind != "d":
                continue
            if depth == 0 and name.lower() in keep:
                print("  KEEP %s/ (整棵子树保留)" % name)
                continue
            child = join(rel, name)
            walk(child, depth + 1)

            # 默认：顶层目录保留（录像/日志/OTA 依赖它们存在），更深层清空后删除；
            # --all-dirs：顶层也删，只留 --keep 里的目录
            if depth >= 1 or args.all_dirs:
                if dry:
                    print("  RMDIR %s" % child)
                else:
                    r = dev.delete(child)
                    if r.startswith("+OK"):
                        print("  RMDIR %s  ok" % child)
                        stats["dirs"] += 1
                    else:
                        print("  RMDIR %s  FAIL %s" % (child, r))
                        stats["fail"] += 1
                        failed.append(child)

    print("设备 %s:%d  保留顶层目录: %s  模式: %s"
          % (args.ip, args.port, ",".join(sorted(keep)) or "(无)", "预览" if dry else "执行"))
    dev = Dev(args.ip, args.port)
    try:
        print("PING ->", dev.cmd("PING").strip())
        print("根目录:")
        for kind, size, name in dev.ls(""):
            print("  %s %-40s %d" % (kind, name, size))
        print("-" * 78)
        walk("", 0)
    finally:
        dev.close()

    print("-" * 78)
    print("文件 %d 个 / %.2f MB, 目录 %d 个, 失败 %d"
          % (stats["files"], stats["bytes"] / 1048576.0, stats["dirs"], stats["fail"]))
    if dry:
        print("这是预览。确认无误后加 --yes 执行。")
    elif failed:
        print("未删除（多为只读/正在写入）：")
        for p in failed[:20]:
            print("  " + p)
    return 0 if stats["fail"] == 0 or not dry else 0


if __name__ == "__main__":
    sys.exit(main())
