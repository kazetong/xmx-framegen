#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""opt-p0 环境对照：用一个 xmx exe（默认 installed v7）跑 WGC 初始化 + 10s，看是否同样
`CreateForWindow 0x80070005`。

用法（workspace 根）:
  # 默认用 cmd /c start "" exe（与 ab-runner / lead 的启动方式一致；直接 Popen 曾经起不来）
  py310\\python\\python.exe -X utf8 xmx-framegen-opt\\tools\\opt_p0_probe_wgc_env.py \
      --exe "%LOCALAPPDATA%\\xmx-framegen\\xmx_framegen.exe" --cwd "%LOCALAPPDATA%\\xmx-framegen" \
      --label installed --via-start
  # 隔离 exe/路径：把 installed exe 拷成 opt\\xmx_framegen_installedcheck.exe 后再跑
  py310\\python\\python.exe -X utf8 xmx-framegen-opt\\tools\\opt_p0_probe_wgc_env.py \
      --exe xmx-framegen-opt\\xmx_framegen_installedcheck.exe --cwd xmx-framegen-opt \
      --capture wgc --window-title "RESIDENT EVIL" --mult 2 --label installed-exe-at-opt --via-start

- 全程持 tmp/gpu-bench.lock；已有 xmx_framegen.exe 在跑则拒绝（不杀别人）。
- 只终止自己启动的那个 pid（taskkill /F /PID）；不写 config（进程被强行终止，不触发 SaveConfig）。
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


def list_xmx_pids():
    try:
        r = subprocess.run(
            ["powershell.exe", "-NoProfile", "-NonInteractive", "-Command",
             "Get-Process xmx_framegen -ErrorAction SilentlyContinue | ForEach-Object { $_.Id }"],
            capture_output=True, timeout=20,
        )
        out = r.stdout.decode("utf-8", errors="replace")
        return [int(x) for x in out.split() if x.strip().isdigit()]
    except Exception:
        return []


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True)
    ap.add_argument("--cwd", required=True)
    ap.add_argument("--label", default="probe")
    ap.add_argument("--seconds", type=float, default=10.0)
    ap.add_argument("--capture", default=None, choices=(None, "wgc", "dda"))
    ap.add_argument("--window-title", default=None)
    ap.add_argument("--mult", type=int, default=None)
    ap.add_argument("--via-start", action="store_true",
                    help="用 cmd.exe /c start \"\" exe 启动（推荐；与 ab-runner 一致）")
    ap.add_argument("--lock-timeout", type=float, default=1800.0)
    args = ap.parse_args()

    exe = os.path.abspath(args.exe)
    cwd = os.path.abspath(args.cwd)
    log = os.path.join(cwd, "xmx-framegen.log")
    out_log = os.path.join(HERE, "opt_p0_wgc_env_%s.log" % args.label)
    extra = []
    if args.capture:
        extra += ["--capture", args.capture]
    if args.window_title:
        extra += ["--window", args.window_title]
    if args.mult is not None:
        extra += ["--mult", str(args.mult)]
    gpu_bench.acquire_lock(args.lock_timeout)
    p = None
    pid = None
    try:
        if gpu_bench.any_xmx_running():
            raise SystemExit("[opt-p0-probe] 已有 xmx_framegen.exe 在跑，退出（不 kill 别人）")
        cfg_path = os.path.join(cwd, "config.ini")
        cfg_txt = ""
        if os.path.exists(cfg_path):
            cfg_txt = io.open(cfg_path, encoding="utf-8", errors="replace").read()
        size0 = os.path.getsize(log) if os.path.exists(log) else 0

        def read_new():
            if not os.path.exists(log):
                return ""
            with io.open(log, "rb") as f:
                f.seek(size0)
                return f.read().decode("utf-8", errors="replace")

        before = set(list_xmx_pids())
        if args.via_start:
            subprocess.run(["cmd.exe", "/c", "start", "", exe] + extra, cwd=cwd,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           stdin=subprocess.DEVNULL, timeout=20)
            t0 = time.time()
            while time.time() - t0 < 15:
                new = [x for x in list_xmx_pids() if x not in before]
                if new:
                    pid = new[0]
                    break
                time.sleep(0.3)
            if pid is None:
                print("[opt-p0-probe] 启动后 15s 找不到 xmx 进程")
        else:
            p = subprocess.Popen([exe] + extra, cwd=cwd)
            pid = p.pid
        print("[opt-p0-probe] launched pid=%s via_start=%s exe=%s" % (pid, args.via_start, exe))

        deadline = time.time() + 45
        started = False
        while time.time() < deadline:
            if "[main] 运行中" in read_new():
                started = True
                break
            if p is not None and p.poll() is not None:
                break
            if p is None and pid is not None and not list_xmx_pids():
                break
            time.sleep(0.3)
        if not started:
            tail = "\n".join(read_new().splitlines()[-25:])
            print("[opt-p0-probe] 未进入运行中。日志尾:\n%s" % tail)
        else:
            print("[opt-p0-probe] [main] 运行中 seen; 等 %.0fs" % args.seconds)
            time.sleep(args.seconds)
        if p is not None:
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait(timeout=10)
        elif pid is not None:
            subprocess.run(["taskkill", "/F", "/PID", str(pid)],
                           capture_output=True, timeout=20)
            time.sleep(1.0)
        time.sleep(0.5)
        text = read_new()
        io.open(out_log, "w", encoding="utf-8", newline="\n").write(text)
        lines = text.splitlines()
        keys = ("WGC", "CreateForWindow", "wgc-zc", "wgc]", "[capture]", "[main] 运行中",
                "[main] 已读配置", "WGC 目标窗口", "WGC 初始化失败", "零拷贝", "[lat]", "[grab]", "[pace]")
        print("=== opt-p0 WGC env probe [%s] exe=%s ===" % (args.label, exe))
        print("--- config ---\n" + cfg_txt.strip() + "\n--------------")
        for ln in lines:
            if any(k in ln for k in keys):
                print(ln)
        ok = "[capture] WGC 零拷贝模式" in text
        print("RESULT: wgc_zero_copy=%s  (log -> %s, %d lines)" % ("OK" if ok else "FAILED", out_log, len(lines)))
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
        if p is None and pid is not None:
            try:
                if pid in list_xmx_pids():
                    subprocess.run(["taskkill", "/F", "/PID", str(pid)],
                                   capture_output=True, timeout=20)
            except Exception:
                pass
        gpu_bench.release_lock()


if __name__ == "__main__":
    main()
