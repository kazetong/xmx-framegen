#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""NPU 数值自测驱动（用 pyov\python\python.exe 跑，需要 openvino + numpy）。

流程:
  1. 从 tmp/npu-probe/ref_outputs.npz 取 5 个确定性用例的 112×64 输入（figures / smooth-shift /
     colorcast / noise / flat），写成 <proj>/build/selftest/cases/<name>_img0.bin / _img1.bin；
  2. 跑 build/npu_selftest.exe（C++ IfnetNpu，OpenVINO C API，动态加载 openvino\\openvino_c.dll），
     得到 <name>_out4.bin（flow0[2] flow1[2] mask[1] res[3]，f32，64×112 行主序）+ [npu-bench]；
  3. 用 pyov Python 对同一 IR、同一输入跑 NPU，比较 C++ out4 vs pyov out4（应≈0），
     并顺带与 PyTorch fp32 参考（ref_outputs.npz 的 flow0/flow1/mask/res）比误差；
  4. 打印表格并写 build/selftest/selftest_results.json。

用法（workspace 根目录）:
  powershell -File xmx-framegen\\build-npu-selftest.ps1          # 先生成 build\\npu_selftest.exe
  pyov\\python\\python.exe xmx-framegen\\tools\\npu_selftest.py [--iters 100]
  注：旧文档里的 xmx-framegen-npu 副本已删，当前项目是 xmx-framegen。
  一次性回归（NPU 模型/OpenVINO 驱动变更时跑），不是日常入口。
"""
import argparse
import json
import os
import subprocess
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
PROJ = os.path.dirname(HERE)
WS = os.path.dirname(PROJ)
REF_NPZ = os.path.join(WS, "tmp", "npu-probe", "ref_outputs.npz")
XML = os.path.join(PROJ, "weights", "npu", "ifrnet_nowarp_out4.xml")
OVDIR = os.path.join(PROJ, "openvino")
EXE = os.path.join(PROJ, "build", "npu_selftest.exe")
WORK = os.path.join(PROJ, "build", "selftest")
CASES_DIR = os.path.join(WORK, "cases")
OUT_DIR = os.path.join(WORK, "out")
CASES = ["figures", "smooth-shift", "colorcast", "noise", "flat"]
PLANE = 64 * 112
PARTS = [("flow0", 2), ("flow1", 2), ("mask", 1), ("res", 3)]


def split_out4(a):
    """[57344] f32 -> dict of [C,64,112] arrays in model output order."""
    out, off = {}, 0
    for name, ch in PARTS:
        out[name] = a[off:off + ch * PLANE].reshape(ch, 64, 112)
        off += ch * PLANE
    return out


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    ap = argparse.ArgumentParser()
    ap.add_argument("--iters", type=int, default=100)
    args = ap.parse_args()

    os.makedirs(CASES_DIR, exist_ok=True)
    os.makedirs(OUT_DIR, exist_ok=True)

    z = np.load(REF_NPZ)
    for name in CASES:
        z[f"{name}_img0"].astype("<f4").tofile(os.path.join(CASES_DIR, f"{name}_img0.bin"))
        z[f"{name}_img1"].astype("<f4").tofile(os.path.join(CASES_DIR, f"{name}_img1.bin"))
    print(f"[driver] 写出 {len(CASES)} 组输入 -> {CASES_DIR}")

    if not os.path.exists(EXE):
        raise SystemExit(f"[driver] 找不到 {EXE}；先跑 build-npu-selftest.ps1")
    r = subprocess.run([EXE, XML, OVDIR, CASES_DIR, OUT_DIR, str(args.iters)],
                       capture_output=True)
    out_txt = (r.stdout or b"").decode("utf-8", errors="replace")
    err_txt = (r.stderr or b"").decode("utf-8", errors="replace")
    print("---- C++ npu_selftest.exe stdout ----")
    print(out_txt.strip())
    print("---- C++ npu_selftest.exe stderr ----")
    print("\n".join(err_txt.strip().splitlines()[-10:]))
    if r.returncode != 0:
        raise SystemExit(f"[driver] npu_selftest.exe 退出码 {r.returncode}")
    bench_lines = [l for l in out_txt.splitlines() if "[npu-bench]" in l]

    # ---- pyov python 侧：同一 IR / 同一输入 / NPU ----
    import openvino as ov
    core = ov.Core()
    model = core.read_model(XML)
    compiled = core.compile_model(model, "NPU")
    print(f"[driver] pyov 已编译 NPU: outputs={[o.get_any_name() for o in model.outputs]}")

    results = []
    print("\n%-13s %-6s | %-9s %-9s %-9s %-9s | %-9s %-9s" %
          ("case", "out", "C++vsOV", "mean", "PyRefMax", "PyRefMean", "C++Max", "OvMax"))
    for name in CASES:
        img0 = z[f"{name}_img0"].astype(np.float32).reshape(1, 3, 64, 112)
        img1 = z[f"{name}_img1"].astype(np.float32).reshape(1, 3, 64, 112)
        req = compiled.create_infer_request()
        req.infer({0: img0, 1: img1})
        ov_out = np.concatenate([req.get_output_tensor(i).data.astype(np.float32).reshape(-1)
                                 for i in range(4)])
        cpp_out = np.fromfile(os.path.join(OUT_DIR, f"{name}_out4.bin"), dtype="<f4")
        assert cpp_out.size == 57344 and ov_out.size == 57344, (cpp_out.size, ov_out.size)
        c, o = split_out4(cpp_out), split_out4(ov_out)
        for pname, _ in PARTS:
            ref = z[f"{name}_{pname}"].astype(np.float32).reshape(c[pname].shape)
            d_co = np.abs(c[pname] - o[pname])
            d_cr = np.abs(c[pname] - ref)
            d_or = np.abs(o[pname] - ref)
            rec = {
                "case": name, "out": pname,
                "cpp_vs_ov_max": float(d_co.max()), "cpp_vs_ov_mean": float(d_co.mean()),
                "cpp_vs_ref_max": float(d_cr.max()), "cpp_vs_ref_mean": float(d_cr.mean()),
                "ov_vs_ref_max": float(d_or.max()), "ov_vs_ref_mean": float(d_or.mean()),
                "cpp_min": float(c[pname].min()), "cpp_max": float(c[pname].max()),
            }
            results.append(rec)
            print("%-13s %-6s | %-9.3g %-9.3g %-9.3g %-9.3g | %-9.3g %-9.3g" %
                  (name, pname, rec["cpp_vs_ov_max"], rec["cpp_vs_ov_mean"],
                   rec["cpp_vs_ref_max"], rec["cpp_vs_ref_mean"],
                   rec["cpp_min"], rec["cpp_max"]))

    max_co = max(r["cpp_vs_ov_max"] for r in results)
    mean_co = float(np.mean([r["cpp_vs_ov_mean"] for r in results]))
    summary = {
        "cases": CASES, "iters": args.iters,
        "cpp_vs_pyov_max_abs": max_co, "cpp_vs_pyov_mean_abs": mean_co,
        "npu_bench_lines": bench_lines, "rows": results,
    }
    out_json = os.path.join(WORK, "selftest_results.json")
    with open(out_json, "w", encoding="utf-8") as f:
        json.dump(summary, f, ensure_ascii=False, indent=1)
    print(f"\n[driver] C++ out4 vs pyov(NPU) out4: 全局 max abs diff = {max_co:.3g}, mean = {mean_co:.3g}")
    print(f"[driver] 结果 JSON -> {out_json}")
    print("[driver] bench: " + " || ".join(bench_lines))


if __name__ == "__main__":
    main()
