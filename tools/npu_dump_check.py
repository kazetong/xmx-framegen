#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""端到端桥接数值检查：验证 ifnet_npuin shader 采出的 in-buf → NPU → out4 → (npuout 输入) 一致。

跑法（workspace 根）：
  1) 设环境变量 XMX_NPU_DUMP_DIR=<dir> 跑 bench=1 的 exe（BenchIfnetNpu 会落盘 npuin.bin / out4.bin；
     npuin.bin = 2×[3,64,112] f32 NCHW，即 npuin shader 从 uPrev/uCur 采样的结果；
     out4.bin = 对 npuin.bin 推理的 out4 = flow0[2], flow1[2], mask[1], res[3] 连续 f32）。
  2) pyov\\python\\python.exe xmx-framegen\\tools\\npu_dump_check.py <dir>
     用 pyov 对 npuin.bin 跑同一 IR（NPU），与 out4.bin 比较（应逐元素 ≈0）。
     注：旧文档里的 xmx-framegen-npu 副本已删，当前项目是 xmx-framegen；
     先跑 build-npu-selftest.ps1 生成 build\\npu_selftest.exe。一次性回归，不是日常入口。
"""
import os
import sys

import numpy as np


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    d = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "build", "selftest", "dump")
    in_name = sys.argv[2] if len(sys.argv) > 2 else "npuin.bin"
    out_name = sys.argv[3] if len(sys.argv) > 3 else "out4.bin"
    import openvino as ov
    proj = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    xml = os.path.join(proj, "weights", "npu", "ifrnet_nowarp_out4.xml")
    raw = np.fromfile(os.path.join(d, in_name), dtype="<f4")
    assert raw.size == 2 * 3 * 64 * 112, raw.size
    a = raw[:3 * 64 * 112].reshape(1, 3, 64, 112)
    b = raw[3 * 64 * 112:].reshape(1, 3, 64, 112)
    cpp = np.fromfile(os.path.join(d, out_name), dtype="<f4")
    assert cpp.size == 57344, cpp.size

    core = ov.Core()
    cm = core.compile_model(xml, "NPU")
    req = cm.create_infer_request()
    req.infer({0: a, 1: b})
    ovout = np.concatenate([req.get_output_tensor(i).data.astype(np.float32).reshape(-1)
                            for i in range(4)])
    diff = np.abs(cpp - ovout)
    print(f"[dump-check] npuin: img0 [{a.min():.4f},{a.max():.4f}] img1 [{b.min():.4f},{b.max():.4f}]")
    print(f"[dump-check] out4: flow0[{cpp[:14336].min():.3f},{cpp[:14336].max():.3f}] "
          f"mask[{cpp[28672:35840].min():.3f},{cpp[28672:35840].max():.3f}]")
    print(f"[dump-check] C++ npuin→NPU→out4 vs pyov(NPU): max abs diff = {diff.max():.6g}, "
          f"mean = {diff.mean():.6g}  ({'OK' if diff.max() < 1e-5 else 'MISMATCH'})")
    return 0 if diff.max() < 1e-5 else 1


if __name__ == "__main__":
    sys.exit(main())
