# -*- coding: utf-8 -*-
"""v11-verify: parse the two live verification session logs into analysis.json (read-only)."""
import io
import json
import os
import re
import statistics

HERE = os.path.dirname(os.path.abspath(__file__))
RUNS = ["run1", "run2"]

RE_MAIN_W = re.compile(
    r"^\[main\] 渲染 ([\d.]+) fps -> 输出 (?:平均 )?([\d.]+)x \(([\d.]+) fps\), "
    r"等帧\+拿图 ([\d.]+)/呈现 ([\d.]+)/栅栏 ([\d.]+) ms, 单帧 ([\d.]+) ms"
    r" \| 源窗口 ([\d.]+) ms \(([\d.]+) fps\)")
RE_LAT = re.compile(r"^\[lat\] 源帧→present 平均 ([\d.]+) ms / 最大 ([\d.]+) ms \(n=(\d+)")
RE_GRAB = re.compile(
    r"^\[grab\] gap avg (-?[\d.]+)(?: ms)? / max (-?[\d.]+) ms \(n=(\d+)\)"
    r" \| drain 窗内丢 (\d+) 帧/(\d+) 次 \| 累计丢 (\d+) 帧/(\d+) 次")
RE_PERF = re.compile(
    r"^\[perf\] npuin ([\d.]+) \| prevcopy ([\d.]+) \| epoch ([\d.]+) ms \| 合计 ([\d.]+) ms"
    r" \| NPU infer ([\d.]+) \(max ([\d.]+)\) / CB1wait ([\d.]+) / presblk ([\d.]+)"
    r" \(n=(\d+), defer=(\d+)\)")
RE_LOWFPS = re.compile(
    r"^\[lowfps\] auto=1 本窗 (.+?) \| 平均 ([\d.]+)x → 输出 (\d+) fps .*?"
    r"源EMA ([\d.]+).*?真源span均 ([\d.]+) ms drop (\d+)")


def med(vals):
    vals = [v for v in vals if v is not None]
    return round(statistics.median(vals), 2) if vals else None


def parse_run(prefix):
    raw_path = os.path.join(HERE, prefix + ".session.raw.log")
    meta_path = os.path.join(HERE, prefix + ".run_meta.json")
    txt = io.open(raw_path, encoding="utf-8", errors="replace").read()
    meta = json.load(io.open(meta_path, encoding="utf-8-sig"))
    lines = txt.splitlines()

    windows = []
    cur = None
    for ln in lines:
        s = ln.rstrip("\r")
        if s.startswith("[main] 渲染 "):
            if cur is not None:
                windows.append(cur)
            m = RE_MAIN_W.match(s)
            cur = {"main": s}
            if m:
                cur.update(render_fps=float(m.group(1)), out_ratio=float(m.group(2)),
                           out_fps=float(m.group(3)), acq_last=float(m.group(4)),
                           present_last=float(m.group(5)), fence_last=float(m.group(6)),
                           frame_ms=float(m.group(7)), src_ms=float(m.group(8)),
                           src_fps=float(m.group(9)))
            continue
        if cur is None:
            continue
        m = RE_PERF.match(s)
        if m:
            cur.update(npuin=float(m.group(1)), prevcopy=float(m.group(2)), epoch=float(m.group(3)),
                       perf_total=float(m.group(4)), infer=float(m.group(5)),
                       infer_max=float(m.group(6)), cb1wait=float(m.group(7)),
                       presblk=float(m.group(8)), perf_n=int(m.group(9)), defer=int(m.group(10)))
            continue
        m = RE_LAT.match(s)
        if m:
            cur.update(lat_avg=float(m.group(1)), lat_max=float(m.group(2)), lat_n=int(m.group(3)))
            continue
        m = RE_GRAB.match(s)
        if m:
            cur.update(gap_avg=float(m.group(1)), gap_max=float(m.group(2)), gap_n=int(m.group(3)),
                       drop_win=int(m.group(4)), drop_events=int(m.group(5)),
                       drop_cum=int(m.group(6)), drop_cum_events=int(m.group(7)))
            continue
        m = RE_LOWFPS.match(s)
        if m:
            frames = {}
            for part in m.group(1).split():
                if "×" in part:
                    k, v = part.split("×")
                    frames[int(k)] = int(v)
            cur.update(frames_hist=frames, out_ratio_avg=float(m.group(2)),
                       out_fps_lowfps=float(m.group(3)), src_ema=float(m.group(4)),
                       src_span_ms=float(m.group(5)), drop_lowfps=int(m.group(6)))
            continue
    if cur is not None:
        windows.append(cur)

    # evidence flags / counts from raw session text
    def cnt(sub):
        return txt.count(sub)

    ev = {
        "lines": len(lines),
        "n_backend_rife_npu_lines": sum(1 for l in lines if l.startswith("[backend] XMX_FG_BACKEND=rife_npu")),
        "backend_line": next((l for l in lines if l.startswith("[backend] ")), None),
        "latency_line": next((l for l in lines if l.startswith("[latency] ")), None),
        "rife_grid_line": next((l for l in lines if "RIFE flow 网格 = 256x128" in l), None),
        "rife_init_line": next((l for l in lines if "RIFE init 总耗时" in l), None),
        "main_running_line": next((l for l in lines if l.startswith("[main] 运行中")), None),
        "async_line": next((l for l in lines if "[ifnet-npu] 异步流水线" in l), None),
        "wgc_target_line": next((l for l in lines if l.startswith("[main] WGC 目标窗口")), None),
        "wgc_pool_line": next((l for l in lines if "[wgc-zc] 池纹理发现" in l), None),
        "wgc_zero_copy_line": next((l for l in lines if l.startswith("[capture] WGC 零拷贝模式")), None),
        "auto_line": next((l for l in lines if l.startswith("[auto] ")), None),
        "n_lat": sum(1 for l in lines if l.startswith("[lat] ")),
        "n_main_render": sum(1 for l in lines if l.startswith("[main] 渲染 ")),
        "n_fg_game_match": sum(1 for l in lines if l.startswith("[fg] fg=game/") and "hwnd_match=1" in l),
        "n_fg_paused": cnt("paused=1"),
        "n_0x80070005": cnt("0x80070005"),
        "n_wgc_init_fail": cnt("WGC 初始化失败"),
        "n_fallback_dda": cnt("退回桌面复制采集"),
        "n_wgc_zero_copy_lines": sum(1 for l in lines if l.startswith("[capture] WGC 零拷贝模式")),
        "n_wgc_pool_lines": sum(1 for l in lines if "[wgc-zc] 池纹理发现" in l),
        "n_zero_copy_init_fail": cnt("零拷贝初始化失败"),
        "n_wgc_denied": cnt("CreateForWindow 0x"),
        "n_dda_capture_lines": sum(1 for l in lines if l.startswith("[capture] 轮询")),
    }

    assert len(windows) == 8, (prefix, len(windows))
    for i, w in enumerate(windows):
        missing = [k for k in ("lat_avg", "out_fps", "src_fps", "infer", "drop_win")
                   if k not in w]
        assert not missing, (prefix, i, missing)

    steady = windows[1:]  # W2..W8: exclude W1 (startup drain 9 frames)
    last4 = windows[-4:]
    keys = ["lat_avg", "lat_max", "out_fps", "render_fps", "out_ratio", "src_fps", "src_ms",
            "infer", "infer_max", "cb1wait", "epoch", "npuin", "prevcopy", "perf_total",
            "gap_avg", "gap_max", "drop_win", "drop_cum", "drop_events", "drop_cum_events",
            "lat_n", "perf_n", "frame_ms"]
    summary = {}
    for name, ws in (("steady_w2_w8", steady), ("last4_w5_w8", last4), ("all_w1_w8", windows)):
        d = {}
        for k in keys:
            vals = [w.get(k) for w in ws if w.get(k) is not None]
            if vals:
                d[k] = {"median": round(statistics.median(vals), 2),
                        "min": round(min(vals), 2), "max": round(max(vals), 2)}
        summary[name] = d

    # fake telemetry tick rate during the xmx sampling span (approx telemetry t 3..21 s)
    tele_path = os.path.join(HERE, prefix + ".fake.tele")
    tt = io.open(tele_path, encoding="utf-8", errors="replace").read()
    tpts = []
    for m in re.finditer(r"time=([\d.]+) ticks=(\d+) tick_hz=([\d.]+)", tt):
        tpts.append((float(m.group(1)), int(m.group(2)), float(m.group(3))))
    inc = []
    for a, b in zip(tpts, tpts[1:]):
        if 3.0 <= a[0] <= 21.0 and b[0] > a[0]:
            inc.append((b[1] - a[1]) / (b[0] - a[0]))
    fake = {"telemetry_lines": len(tpts), "time_first": tpts[0][0] if tpts else None,
            "time_last": tpts[-1][0] if tpts else None,
            "tick_hz_reported_last": tpts[-1][2] if tpts else None,
            "incremental_tick_hz_3_21s_median": round(statistics.median(inc), 2) if inc else None,
            "incremental_tick_hz_3_21s_min": round(min(inc), 2) if inc else None,
            "incremental_tick_hz_3_21s_max": round(max(inc), 2) if inc else None}
    return {"prefix": prefix, "meta": meta, "evidence": ev, "windows": windows,
            "summary": summary, "fake_telemetry": fake}


def main():
    out = {"runs": [parse_run(p) for p in RUNS]}
    all_steady = []
    for r in out["runs"]:
        all_steady.extend(r["windows"][1:])
    ks = ["lat_avg", "lat_max", "out_fps", "src_fps", "infer", "cb1wait", "epoch", "npuin", "out_ratio"]
    out["pooled_steady_14_windows"] = {
        k: {"median": round(statistics.median([w[k] for w in all_steady if k in w]), 2)}
        for k in ks}
    out["pooled_steady_14_windows"]["drain_win_total"] = sum(w["drop_win"] for w in all_steady)
    out["pooled_steady_14_windows"]["drain_events_total"] = sum(w["drop_events"] for w in all_steady)
    out["pooled_steady_14_windows"]["n_windows"] = len(all_steady)
    out["pooled_steady_14_windows"]["n_drop_windows"] = sum(1 for w in all_steady if w["drop_win"] > 0)

    dst = os.path.join(HERE, "analysis.json")
    with io.open(dst, "w", encoding="utf-8", newline="\n") as f:
        f.write(json.dumps(out, ensure_ascii=False, indent=1))

    for r in out["runs"]:
        s = r["summary"]["steady_w2_w8"]
        print("==", r["prefix"], "==")
        print("  n windows", len(r["windows"]), "| evidence:",
              "backend", r["evidence"]["n_backend_rife_npu_lines"],
              "wgc-zc", r["evidence"]["n_wgc_zero_copy_lines"] if "n_wgc_zero_copy_lines" in r["evidence"] else "?",
              "deny", r["evidence"]["n_0x80070005"],
              "fg game", r["evidence"]["n_fg_game_match"])
        for k in ("lat_avg", "lat_max", "out_fps", "src_fps", "infer", "cb1wait", "epoch", "npuin"):
            v = s[k]
            print("  %-9s median %6.2f  min %6.2f  max %6.2f" % (k, v["median"], v["min"], v["max"]))
        print("  steady drain:", sum(w["drop_win"] for w in r["windows"][1:]),
              "cum:", r["windows"][-1].get("drop_cum"))
        print("  last4 median lat:", r["summary"]["last4_w5_w8"]["lat_avg"]["median"])
        print("  fake telemetry:", r["fake_telemetry"])
        print("  per-window lat_avg:", [w["lat_avg"] for w in r["windows"]])
        print("  per-window lat_max:", [w["lat_max"] for w in r["windows"]])
        print("  per-window out fps:", [w["out_fps"] for w in r["windows"]])
        print("  per-window src fps:", [w["src_fps"] for w in r["windows"]])
        print("  per-window infer:", [w["infer"] for w in r["windows"]])
        print("  per-window drain:", [w["drop_win"] for w in r["windows"]])
        print("  frames hist:", [w.get("frames_hist") for w in r["windows"]])
    print("pooled:", json.dumps(out["pooled_steady_14_windows"], ensure_ascii=False))
    print("wrote", dst)


if __name__ == "__main__":
    main()
