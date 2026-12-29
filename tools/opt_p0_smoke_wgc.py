#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""opt-p0 WGC 零拷贝 smoke：验证有界 drain / [grab] gap / [pace] / [lat] 口径修正。

用法（workspace 根目录）:
  py310\\python\\python.exe -X utf8 xmx-framegen-opt\\tools\\opt_p0_smoke_wgc.py --seconds 12 --drain 1
  py310\\python\\python.exe -X utf8 xmx-framegen-opt\\tools\\opt_p0_smoke_wgc.py --seconds 12 --drain 0

- 全程持有 tools/gpu_bench.py 的 tmp/gpu-bench.lock；已有 xmx_framegen.exe 在跑则拒绝（不 kill 别人）。
- 用 --capture wgc --window "RESIDENT EVIL" --mult 2 启动副本 exe（不改 config.ini）。
- 等日志出现 [main] 运行中 → 运行 --seconds → 只 terminate 自己启动的进程。
- 新日志节选写到 xmx-framegen-opt/tools/opt_p0_wgc_smoke_<on|off>.log，并打印关键行。
"""
import argparse
import io
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
PROJ = os.path.dirname(HERE)
ROOT = os.path.dirname(PROJ)
sys.path.insert(0, os.path.join(ROOT, "tools"))
import gpu_bench  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seconds", type=float, default=12.0)
    ap.add_argument("--drain", type=int, default=1, help="1=默认有界 drain；0=设 XMX_WGC_DRAIN=0 关闭（A/B 对照）")
    ap.add_argument("--window", default="RESIDENT EVIL")
    ap.add_argument("--lock-timeout", type=float, default=1800.0)
    args = ap.parse_args()

    exe = os.path.join(PROJ, "xmx_framegen.exe")
    log = os.path.join(PROJ, "xmx-framegen.log")
    out_log = os.path.join(HERE, "opt_p0_wgc_smoke_%s.log" % ("on" if args.drain else "off"))
    gpu_bench.acquire_lock(args.lock_timeout)
    p = None
    try:
        if gpu_bench.any_xmx_running():
            raise SystemExit("[opt-p0-smoke] 已有 xmx_framegen.exe 在跑，退出（不 kill 别人）")
        busy = gpu_bench.probe_gpu_busy()
        size0 = os.path.getsize(log) if os.path.exists(log) else 0
        env = dict(os.environ)
        if not args.drain:
            env["XMX_WGC_DRAIN"] = "0"
        else:
            env.pop("XMX_WGC_DRAIN", None)
        p = subprocess.Popen(
            [exe, "--capture", "wgc", "--window", args.window, "--mult", "2"],
            cwd=PROJ, env=env,
        )

        def read_new():
            if not os.path.exists(log):
                return ""
            with io.open(log, "rb") as f:
                f.seek(size0)
                return f.read().decode("utf-8", errors="replace")

        deadline = time.time() + 45
        started = False
        while time.time() < deadline:
            if "[main] 运行中" in read_new():
                started = True
                break
            if p.poll() is not None:
                break
            time.sleep(0.2)
        if not started:
            tail = "\n".join(read_new().splitlines()[-25:])
            raise SystemExit("[opt-p0-smoke] 未进入运行中 (rc=%s)。日志尾:\n%s" % (p.poll(), tail))
        # 本环境 agent 子进程拿不到 WGC（CreateForWindow 0x80070005）→ main 会回退 DDA。
        # 那样测不到 drain/gap：立即停掉，别白跑 12s 去污染别人的 A/B。
        if "[capture] WGC 零拷贝模式" not in read_new():
            raise SystemExit(
                "[opt-p0-smoke] WGC 零拷贝未建立（CreateForWindow 0x80070005?）→ 中止（不跑 DDA fallback）")

        t_run = time.time()
        while time.time() - t_run < args.seconds:
            if p.poll() is not None:
                print("[opt-p0-smoke] exe 提前退出 rc=%s" % p.returncode)
                break
            time.sleep(0.2)
        if p.poll() is None:
            p.terminate()
            try:
                p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait(timeout=10)
        time.sleep(0.5)

        text = read_new()
        io.open(out_log, "w", encoding="utf-8", newline="\n").write(text)
        lines = text.splitlines()
        keys = ("[wgc-zc]", "[capture]", "[grab]", "[pace]", "[lat]", "[main] 渲染",
                "[main] 运行中", "[main] 插帧", "[ifnet-npu] 异步", "目标输出", "目标窗口", "找不到")
        print("=== opt-p0 WGC smoke drain=%d (%.0fs, gpu_busy=%s) ===" % (
            args.drain, args.seconds, "?" if busy is None else "%.0f%%" % busy))
        for ln in lines:
            if any(k in ln for k in keys):
                print(ln)
        print("--- 节选已写 %s (%d 行) ---" % (out_log, len(lines)))
    finally:
        if p is not None and p.poll() is None:
            try:
                p.terminate()
                p.wait(timeout=8)
            except Exception:
                try:
                    p.kill()
                except Exception:
                    pass
        gpu_bench.release_lock()


if __name__ == "__main__":
    main()
