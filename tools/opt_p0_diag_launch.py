#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""临时诊断：从 agent shell 起 installed xmx exe 为何 0 日志（列窗口/进程状态）。

用法: py310\\python\\python.exe -X utf8 xmx-framegen-opt\\tools\\opt_p0_diag_launch.py <exe> <cwd>
"""
import ctypes
import ctypes.wintypes as wt
import io
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import gpu_bench  # noqa: E402

user32 = ctypes.windll.user32


def wins_for(pid):
    out = []
    CB = ctypes.WINFUNCTYPE(ctypes.c_bool, wt.HWND, wt.LPARAM)

    def cb(h, l):
        p = wt.DWORD()
        user32.GetWindowThreadProcessId(h, ctypes.byref(p))
        if p.value == pid:
            b = ctypes.create_unicode_buffer(256)
            c = ctypes.create_unicode_buffer(256)
            user32.GetWindowTextW(h, b, 256)
            user32.GetClassNameW(h, c, 256)
            out.append((int(h), b.value, c.value, bool(user32.IsWindowVisible(h))))
        return True

    user32.EnumWindows(CB(cb), 0)
    return out


def main():
    exe = os.path.abspath(sys.argv[1])
    cwd = os.path.abspath(sys.argv[2])
    log = os.path.join(cwd, "xmx-framegen.log")
    gpu_bench.acquire_lock(600)
    p = None
    try:
        print("before: any_xmx=%s" % gpu_bench.any_xmx_running())
        size0 = os.path.getsize(log) if os.path.exists(log) else 0

        def newlog():
            with io.open(log, "rb") as f:
                f.seek(size0)
                return f.read().decode("utf-8", errors="replace")

        p = subprocess.Popen([exe], cwd=cwd)
        print("popen pid=%s" % p.pid)
        for t in (2, 5, 10, 16):
            time.sleep(t - (0 if t == 2 else (2 if t == 5 else (5 if t == 10 else 10))))
            print("t=%ss poll=%s newlog=%d bytes" % (t, p.poll(), len(newlog().encode("utf-8"))))
            for w in wins_for(p.pid):
                print("   win", w)
            if p.poll() is not None:
                break
        print("new log tail:", newlog()[-800:])
        print("exit code:", p.poll())
    finally:
        if p is not None and p.poll() is None:
            p.terminate()
            try:
                p.wait(timeout=8)
            except Exception:
                p.kill()
        gpu_bench.release_lock()


if __name__ == "__main__":
    main()
