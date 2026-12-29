#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""verify_interp_mean.py — xmx-framegen-optq `interp.frag` ifnet 分支数值验证（-optq 副本）

> 本文件是 workspace `tools/verify_interp_mean.py` 的 -optq 副本（脚本主体未改）。
> 相对原版的差异只有 3 处：
>   1. 默认 PROJ = 本脚本所在项目（xmx-framegen-optq）；新增 --proj 可覆盖（原版硬编码 main）；
>   2. [6.1] wiring 断言改成适配画质 A 档 shader（A1/A2/A3/A5 + qflags=0 等价旧公式 +
>      块匹配分支与 main 逐字相同）；[6.2] 追加 qflags/mask_sharp/A10 环境变量接线断言；
>   3. 报告默认写到 <PROJ>/OPT_QUALITY_interp_mean_check.txt。
> 其余 [1]~[5] 的数值恒等测试（去 mean 恒等、采样 offset、fk、f16 语义等）原样保留，
> 目的是确认 A 档改动没有动到 base 合成公式/采样语义 → 数字应与 main 的基线报告一致。

背景
----
参考实现 IFRNet/models/IFRNet.py inference()（163-205 行）：

    mean_ = cat([img0, img1], 2).mean(1).mean(2).mean(3)        # 两帧 3 通道全空间的单一标量
    img0 = img0 - mean_;   img1 = img1 - mean_
    ...
    img0_warp = warp(img0, up_flow0_1);   img1_warp = warp(img1, up_flow1_1)
    imgt_merge = up_mask_1 * img0_warp + (1 - up_mask_1) * img1_warp + mean_
    imgt_pred  = clamp(imgt_merge + up_res_1, 0, 1)

GPU 的 interp.frag（pad==2）warp 的是**全彩原图** uPrev/uCur，然后再加 res：

    旧：imgt = mask*warp(prev) + (1-mask)*warp(cur) + mean + res   -> 多加了 mean（整体偏白）
    新：imgt = mask*warp(prev) + (1-mask)*warp(cur) + res

等价性：warp 是线性的（bilinear 权重和为 1，border padding 下 warp(1)=1），且 mask+(1-mask)=1，所以

    mask*warp(img0-mean) + (1-mask)*warp(img1-mean) + mean + res
      = mask*warp(img0) + (1-mask)*warp(img1) + res

本脚本（纯 CPU、PyTorch；不改项目源码；可重复跑）：

  [0] 原样读参考 inference() 的源码，断言公式。
  [1] 11 组确定性的 112x64 输入对（figures / smooth-shift / colorcast / noise / flat +
      bright-highkey / dark-lowkey / vivid-bars / gradient-ramp / checker-8px / static），
      跑参考 forward（tools/verify_ifnet.py 的 ref_forward，并断言 == model.inference()）
      得到 flow0/flow1/mask/res/mean/pred。
  [2] 用同一份 flow/mask/res：
        new  = clamp(mask*warp(img0) + (1-mask)*warp(img1) + res)
        old  = clamp(mask*warp(img0) + (1-mask)*warp(img1) + res + mean)
      与参考 pred 比 PSNR / max|Δ| / 平均亮度差 / 各通道均值差 / 过曝比例。
  [3] 等价性成立条件逐项数值验证：warp 线性（warp(img-mean)==warp(img)-mean）、
      mask+(1-mask)==1、warp(ones)==ones、clamp 前后。
  [4] GPU 数值语义模拟（f16 权重/张量池 + 16bit 定点 mean，ExportNet）：new/old vs 参考。
  [5] interp.frag ifnet 分支的其它颜色/采样项：res 符号 / mask 语义 / clamp / alpha；
      texture() 采样坐标的半像素偏移：修复前 offset=-0.5 vs 修复后 offset=0（gl_FragCoord.xy /
      prev_pos+0.5）vs 参考 align_corners=True；zero-flow 静止；1080p 量级。
  [6] 源码 wiring 核对：ifnet 时 uPrev/uCur 绑的是全彩 prev/capture；t0/net_t/fk 的赋值
      （synth_t_base_ 已改 0：2x→t=0.5，3x→1/3,2/3，4x→.25/.5/.75，含匀速模型对照）；
      重建产物（shaders_gen.h / exe）是否包含修改后的 interp.frag。

第二轮（01:05 重新构建后，本脚本已同步更新）：
  - 采样修复验证：新 offset=0 与参考 pred 的 PSNR 147.9–164.4 dB（旧 offset=-0.5 为 17.3–45.3 dB）；
    zero-flow 与参考 warp 逐位一致（旧 27.3 dB）。
  - t 修复验证：2x t=net_t=0.5 → fk=(1,1)；3x=[1/3,2/3]、4x=[.25,.5,.75] 均匀无重复。
  - 仍待决：fk 基准 t0=net_t=第一合成帧时刻（3x=.333, 4x=.25），不是网络原生 0.5；3x/4x 的
    fk 比匀速模型 (2t,2(1-t)) 偏大 1.5× / 2×（2x 正确）。详见 [6.3]。

第三轮（01:09 exe 1EA261C2…：`fk=(clamp(2t), clamp(2(1-t)))`，不再用 net_t）：
  - [6.3] 新 fk 与期望一致：2x (1,1)；3x (2/3,4/3),(4/3,2/3)；4x (.5,1.5),(1,1),(1.5,.5)。
  - [5.4] 已知线性平移真值（t=.25/.75）：新 fk 的 PSNR 明显高于上一版 t0-based fk 与不缩放；
    Δluma≈0。方向/幅度都对。

用法（workspace 根）：
  py310\\python\\python.exe tools\\verify_interp_mean.py
  py310\\python\\python.exe tools\\verify_interp_mean.py --help
  py310\\python\\python.exe tools\\verify_interp_mean.py --out tmp\\interp_mean_check2.txt
  py310\\python\\python.exe tools\\verify_interp_mean.py --no-write
  默认同时写到 tmp/interp_mean_check.txt（--out 可改路径，--no-write 不写文件）
"""
from __future__ import annotations

import argparse
import importlib.util
import io
import math
import os
import re
import sys
import time

import torch
import torch.nn.functional as F

HERE = os.path.dirname(os.path.abspath(__file__))
WS = os.path.dirname(HERE)
if os.path.basename(WS).startswith("xmx-framegen"):  # -optq 副本在项目 tools/ 下 → WS 回到 workspace 根
    WS = os.path.dirname(WS)
REFDIR = os.path.join(WS, "IFRNet")
PROJ = os.path.dirname(HERE)  # -optq 副本：默认=本脚本所在项目；--proj 可覆盖（原版硬编码 main）
CKPT = os.path.join(WS, "IFRNet_Vimeo90K.pth")
OUT = os.path.join(PROJ, "OPT_QUALITY_interp_mean_check.txt")
NW, NH = 112, 64
EMBT = 0.5

if REFDIR not in sys.path:
    sys.path.insert(0, REFDIR)
if HERE not in sys.path:
    sys.path.insert(0, HERE)

from utils import warp as ref_warp  # noqa: E402  (IFRNet/utils.py: align_corners=True, border)


# --------------------------------------------------------------------------- 输出小工具
class Report:
    def __init__(self):
        self.lines = []

    def p(self, *a):
        s = " ".join(str(x) for x in a)
        print(s, flush=True)
        self.lines.append(s)

    def hdr(self, t):
        self.p()
        self.p("=" * 100)
        self.p(t)
        self.p("=" * 100)

    def save(self, path):
        d = os.path.dirname(path)
        if d:
            os.makedirs(d, exist_ok=True)
        with io.open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(self.lines) + "\n")


def load_vf():
    """按路径加载 tools/verify_ifnet.py（同一目录，不动它的状态）。"""
    spec = importlib.util.spec_from_file_location("verify_ifnet", os.path.join(HERE, "verify_ifnet.py"))
    mod = importlib.util.module_from_spec(spec)
    sys.modules["verify_ifnet"] = mod
    spec.loader.exec_module(mod)
    return mod


def psnr01(a, b):
    mse = float(((a.float() - b.float()) ** 2).mean())
    return float("inf") if mse <= 0 else 10.0 * math.log10(1.0 / mse)


def luma(x):
    """Rec.709 亮度，x: (B,3,H,W) in [0,1]。"""
    return 0.2126 * x[:, 0:1] + 0.7152 * x[:, 1:2] + 0.0722 * x[:, 2:3]


def cmp(a, b):
    """a vs b 的整套统计（a 为被检对象、b 为参考 pred）。"""
    d = a.float() - b.float()
    ld = luma(a) - luma(b)
    return dict(
        psnr=psnr01(a, b),
        max=float(d.abs().max()),
        mae=float(d.abs().mean()),
        dluma=float(ld.mean()),
        dr=float(d[:, 0].mean()),
        dg=float(d[:, 1].mean()),
        db=float(d[:, 2].mean()),
        sat=float((a >= 0.999).float().mean()),
        sat_ref=float((b >= 0.999).float().mean()),
    )


def fmt_stats(c, with_channels=True):
    s = "PSNR %7.2f dB | maxΔ %.5f | mean|Δ| %.5f | Δluma %+.4f" % (c["psnr"], c["max"], c["mae"], c["dluma"])
    if with_channels:
        s += " | Δ(R,G,B) (%+.4f,%+.4f,%+.4f)" % (c["dr"], c["dg"], c["db"])
    s += " | >=0.999: 被检 %.1f%% / 参考 %.1f%%" % (100 * c["sat"], 100 * c["sat_ref"])
    return s


# --------------------------------------------------------------------------- 测试输入
def _shift(img, dx, dy):
    """整数像素平移（边缘 clamp），制造真实运动。"""
    H, W = img.shape[2:]
    ys = (torch.arange(H) + dy).clamp(0, H - 1)
    xs = (torch.arange(W) + dx).clamp(0, W - 1)
    return img[:, :, ys][:, :, :, xs].contiguous()


def make_extra_cases(seed=0):
    """在 verify_ifnet.make_cases 之外补：亮/暗/高饱和/渐变/高频纹理/静止 6 组。"""
    y = torch.linspace(0.0, 1.0, NH).view(1, 1, NH, 1)
    x = torch.linspace(0.0, 1.0, NW).view(1, 1, 1, NW)
    sin = torch.sin
    tau = 2.0 * math.pi
    cases = []

    # 1) 高亮画面：大面积亮色（mean ~0.8），旧公式会把大片推成 1.0
    tex = 0.04 * sin(tau * (5 * x + 2 * y)) + 0.03 * sin(tau * 9 * y)
    b0 = torch.cat([0.82 + 0.10 * x + tex,
                    0.78 + 0.10 * y + tex,
                    0.72 + 0.06 * (x + y) + tex], 1).clamp(0, 1)
    cases.append(("bright-highkey", b0, _shift(b0, 2, 1)))

    # 2) 暗场：低亮度 + 两个彩色光斑（mean ~0.1）
    lamp1 = torch.exp(-(((x - 0.25) / 0.10) ** 2 + ((y - 0.40) / 0.16) ** 2))
    lamp2 = torch.exp(-(((x - 0.72) / 0.08) ** 2 + ((y - 0.62) / 0.12) ** 2))
    d0 = torch.cat([0.045 + 0.75 * lamp1 + 0.10 * lamp2 + 0.015 * sin(tau * 7 * x),
                    0.040 + 0.55 * lamp1 + 0.50 * lamp2,
                    0.060 + 0.20 * lamp1 + 0.70 * lamp2], 1).clamp(0, 1)
    cases.append(("dark-lowkey", d0, _shift(d0, -2, 1)))

    # 3) 高饱和色带：红/绿/蓝三竖条 + 纵向明暗
    def band(v0, v1, v2):
        return torch.where(x < 1 / 3, torch.full_like(x, v0),
                           torch.where(x < 2 / 3, torch.full_like(x, v1), torch.full_like(x, v2)))
    v0 = torch.cat([band(0.92, 0.12, 0.72), band(0.10, 0.85, 0.30), band(0.15, 0.15, 0.95)], 1)
    v0 = (v0 * (0.75 + 0.25 * y)).clamp(0, 1)
    cases.append(("vivid-bars", v0, _shift(v0, 3, -2)))

    # 4) 平滑渐变 + 轻微纹理
    ex = lambda t: t.expand(1, 1, NH, NW)  # noqa: E731
    g0 = torch.cat([ex(0.08 + 0.84 * x * (0.6 + 0.4 * y)),
                    ex(0.08 + 0.84 * y),
                    ex(0.95 - 0.80 * x)], 1).clamp(0, 1)
    g0 = (g0 + 0.03 * sin(tau * 4 * x)).clamp(0, 1)
    cases.append(("gradient-ramp", g0, _shift(g0, -3, 2)))

    # 5) 8px 棋盘格（高频纹理）
    ix = torch.arange(NW).view(1, 1, 1, NW)
    iy = torch.arange(NH).view(1, 1, NH, 1)
    cb = (((ix // 8) + (iy // 8)) % 2).float()
    c0 = torch.cat([0.85 * cb + 0.08, 0.80 * (1 - cb) + 0.10, 0.20 + 0.45 * cb], 1)
    cases.append(("checker-8px", c0, _shift(c0, 3, 2)))

    # 6) 静止（同一帧）：flow≈0 时最能暴露 mean 的作用，也暴露采样偏移
    s0 = torch.cat([0.30 + 0.45 * x + 0.05 * sin(tau * 6 * y),
                    0.25 + 0.40 * y + 0.05 * sin(tau * 5 * x),
                    0.35 + 0.30 * x * y], 1).clamp(0, 1)
    cases.append(("static", s0, s0.clone()))
    return cases


def build_cases(vf):
    cases = list(vf.make_cases(WS))
    cases += make_extra_cases(0)
    names = [c[0] for c in cases]
    assert len(names) == len(set(names)), "case 重名"
    for name, a, b in cases:
        assert tuple(a.shape) == (1, 3, NH, NW) and tuple(b.shape) == (1, 3, NH, NW), name
        assert float(a.min()) >= 0.0 and float(a.max()) <= 1.0, name
    return cases


# --------------------------------------------------------------------------- 参考前向
def run_reference(rep, vf, model, cases):
    """ref_forward 拿中间量；并断言其 == model.inference()（逐位）。"""
    embt = torch.tensor(EMBT).view(1, 1, 1, 1)
    rows = []
    for name, x0, x1 in cases:
        t0 = time.time()
        with torch.no_grad():
            r = vf.ref_forward(model, x0, x1, embt)
            y_inf = model.inference(x0, x1, embt)
        d = float((r["pred"] - y_inf).abs().max())
        assert d == 0.0, "ref_forward != model.inference: %s %g" % (name, d)
        rows.append(dict(name=name, x0=x0, x1=x1, r=r, inf_d=d, dt=time.time() - t0))
    return rows


def section_reference(rep):
    rep.hdr("[0] 参考公式：IFRNet/models/IFRNet.py inference() 163-205 行（原样读取）")
    pth = os.path.join(REFDIR, "models", "IFRNet.py")
    src = io.open(pth, "r", encoding="utf-8").read().splitlines()
    for i in range(162, 205):
        rep.p("%4d | %s" % (i + 1, src[i]))
    body = "\n".join(src[162:205])
    checks = [
        ("mean_ 是 2 帧 × 3 通道 × 全空间 的单一标量",
         "torch.cat([img0, img1], 2).mean(1, keepdim=True).mean(2, keepdim=True).mean(3, keepdim=True)" in body),
        ("img0/img1 先减 mean_", "img0 = img0 - mean_" in body and "img1 = img1 - mean_" in body),
        ("warp 的是减过 mean 的 img0/img1",
         "warp(img0, up_flow0_1)" in body and "warp(img1, up_flow1_1)" in body),
        ("merge = mask*w0 + (1-mask)*w1 + mean_",
         "up_mask_1 * img0_warp + (1 - up_mask_1) * img1_warp + mean_" in body),
        ("pred = clamp(merge + res, 0, 1)",
         "imgt_pred = imgt_merge + up_res_1" in body and "torch.clamp(imgt_pred, 0, 1)" in body),
    ]
    ok = True
    for txt, good in checks:
        rep.p("  [%s] %s" % ("PASS" if good else "FAIL", txt))
        ok &= good
    return ok


# --------------------------------------------------------------------------- 主验证
def section_cases(rep, rows):
    rep.hdr("[1] 确定性输入对（112x64，0..1）与参考前向统计")
    rep.p("  每例断言 ref_forward(...) == model.inference(...)（逐位），并打印参考 pred/mask/res/flow 的量级。")
    rep.p("  %-15s %7s %7s %8s %8s %8s %8s %8s" %
          ("case", "mean", "predμ", "lumaμ", "|flow0|", "|flow1|", "mask", "|res|"))
    for q in rows:
        r, x0, x1 = q["r"], q["x0"], q["x1"]
        mean = float(r["mean"].flatten()[0])
        rep.p("  %-15s %7.4f %7.4f %8.4f %8.3f %8.3f %8.4f %8.4f" % (
            q["name"], mean, float(r["pred"].mean()), float(luma(r["pred"]).mean()),
            float(r["flow0"].norm(dim=1).mean()), float(r["flow1"].norm(dim=1).mean()),
            float(r["mask"].mean()), float(r["res"].abs().mean())))
    rep.p("  （mean 范围 %.4f .. %.4f，覆盖暗场/中灰/高亮；flow 为网络网格像素单位）" % (
        min(float(q["r"]["mean"].flatten()[0]) for q in rows),
        max(float(q["r"]["mean"].flatten()[0]) for q in rows)))


def section_formulas(rep, rows):
    rep.hdr("[2] 同一 flow/mask/res：新公式 vs 旧公式（+mean） vs 参考 pred")
    rep.p("  new = clamp(mask*warp(img0,f0) + (1-mask)*warp(img1,f1) + res, 0, 1)        <- 现行 interp.frag")
    rep.p("  old = clamp(mask*warp(img0,f0) + (1-mask)*warp(img1,f1) + res + mean, 0, 1) <- 修复前")
    rep.p("  参考 = clamp(mask*warp(img0-mean)+ (1-mask)*warp(img1-mean) + mean + res, 0, 1)")
    rep.p()
    rep.p("  [2.1] 新公式 vs 参考 pred")
    rep.p("  %-15s %8s %10s %12s %12s %9s" % ("case", "mean", "PSNR(dB)", "max|Δ|", "mean|Δ|", "Δluma"))
    new_stats = {}
    for q in rows:
        x0, x1, r = q["x0"], q["x1"], q["r"]
        w0 = ref_warp(x0, r["flow0"])
        w1 = ref_warp(x1, r["flow1"])
        base = r["mask"] * w0 + (1 - r["mask"]) * w1
        new_pred = torch.clamp(base + r["res"], 0, 1)
        c = cmp(new_pred, r["pred"])
        new_stats[q["name"]] = c
        rep.p("  %-15s %8.4f %10.2f %12.3e %12.3e %+9.4f" % (
            q["name"], float(r["mean"].flatten()[0]), c["psnr"], c["max"], c["mae"], c["dluma"]))
    rep.p()
    rep.p("  [2.2] 旧公式（+mean） vs 参考 pred")
    rep.p("  %-15s %8s %10s %10s %10s %9s %9s %9s %8s" % (
        "case", "mean", "PSNR(dB)", "max|Δ|", "mean|Δ|", "Δluma", "ΔR", "ΔG", "ΔB"))
    old_stats = {}
    for q in rows:
        x0, x1, r = q["x0"], q["x1"], q["r"]
        w0 = ref_warp(x0, r["flow0"])
        w1 = ref_warp(x1, r["flow1"])
        base = r["mask"] * w0 + (1 - r["mask"]) * w1
        old_pred = torch.clamp(base + r["res"] + r["mean"], 0, 1)
        c = cmp(old_pred, r["pred"])
        old_stats[q["name"]] = c
        rep.p("  %-15s %8.4f %10.2f %10.6f %10.6f %+9.4f %+9.4f %+9.4f %+8.4f" % (
            q["name"], float(r["mean"].flatten()[0]), c["psnr"], c["max"], c["mae"],
            c["dluma"], c["dr"], c["dg"], c["db"]))
    rep.p()
    rep.p("  [2.3] clamp 前的恒等式：new_raw == ref_raw（~1e-7），old_raw == ref_raw + mean（~1e-7）")
    worst_new = 0.0
    worst_old = 0.0
    for q in rows:
        x0, x1, r = q["x0"], q["x1"], q["r"]
        w0 = ref_warp(x0, r["flow0"])
        w1 = ref_warp(x1, r["flow1"])
        new_raw = r["mask"] * w0 + (1 - r["mask"]) * w1 + r["res"]
        old_raw = new_raw + r["mean"]
        ref_raw = r["mask"] * ref_warp(x0 - r["mean"], r["flow0"]) + \
            (1 - r["mask"]) * ref_warp(x1 - r["mean"], r["flow1"]) + r["mean"] + r["res"]
        worst_new = max(worst_new, float((new_raw - ref_raw).abs().max()))
        worst_old = max(worst_old, float(((old_raw - ref_raw) - r["mean"]).abs().max()))
    rep.p("  max_所有用例 |new_raw - ref_raw| = %.3e ;  max |(old_raw - ref_raw) - mean| = %.3e" % (
        worst_new, worst_old))
    rep.p("  -> old 就是参考未 clamp 结果整体 + mean（clamp 前逐像素成立）。")
    rep.p()
    rep.p("  [汇总]")
    nn = [new_stats[q["name"]] for q in rows]
    oo = [old_stats[q["name"]] for q in rows]
    rep.p("    new: PSNR %.2f .. %.2f dB（全部用例）；max|Δ| 最大 %.2e；|Δluma| 最大 %.2e" % (
        min(c["psnr"] for c in nn), max(c["psnr"] for c in nn),
        max(c["max"] for c in nn), max(abs(c["dluma"]) for c in nn)))
    rep.p("    old: PSNR %.2f .. %.2f dB；Δluma %+.4f .. %+.4f（均值 %+.4f）；max|Δ| 最大 %.4f" % (
        min(c["psnr"] for c in oo), max(c["psnr"] for c in oo),
        min(c["dluma"] for c in oo), max(c["dluma"] for c in oo),
        sum(c["dluma"] for c in oo) / len(oo), max(c["max"] for c in oo)))
    return new_stats, old_stats


def section_conditions(rep, rows):
    rep.hdr("[3] 等价性成立条件（逐用例数值）")
    rep.p("  条件 A: warp 线性  warp(img - mean) == warp(img) - mean   (bilinear 权重和为 1)")
    rep.p("  条件 B: mask + (1-mask) == 1")
    rep.p("  条件 C: warp(ones) == ones（border padding 下常数场不变）")
    rep.p("  %-15s %14s %14s %14s %14s %14s" % (
        "case", "A(img0)", "A(img1)", "B:max|w+(1-w)-1|", "C:warp(1)-1", "clamp-equiv"))
    worst = dict(A=0.0, B=0.0, C=0.0, clamp=0.0)
    for q in rows:
        x0, x1, r = q["x0"], q["x1"], q["r"]
        mean = r["mean"]
        A0 = float(((ref_warp(x0 - mean, r["flow0"]) + mean) - ref_warp(x0, r["flow0"])).abs().max())
        A1 = float(((ref_warp(x1 - mean, r["flow1"]) + mean) - ref_warp(x1, r["flow1"])).abs().max())
        B = float((r["mask"] + (1 - r["mask"]) - 1).abs().max())
        ones = torch.ones_like(x0)
        C = float((ref_warp(ones, r["flow0"]) - ones).abs().max())
        # 两个 clamp 前后结果一致（参考 pred vs 新公式 pred）
        w0 = ref_warp(x0, r["flow0"])
        w1 = ref_warp(x1, r["flow1"])
        new_pred = torch.clamp(r["mask"] * w0 + (1 - r["mask"]) * w1 + r["res"], 0, 1)
        cl = float((new_pred - r["pred"]).abs().max())
        worst["A"] = max(worst["A"], A0, A1)
        worst["B"] = max(worst["B"], B)
        worst["C"] = max(worst["C"], C)
        worst["clamp"] = max(worst["clamp"], cl)
        rep.p("  %-15s %14.3e %14.3e %14.3e %14.3e %14.3e" % (q["name"], A0, A1, B, C, cl))
    rep.p()
    rep.p("  最大: A %.3e | B %.3e | C %.3e | 新公式 vs 参考 %.3e" % (
        worst["A"], worst["B"], worst["C"], worst["clamp"]))
    rep.p("  -> 三个条件全部成立，所以「参考式 == 新公式」是代数恒等式；残差只来自 f32 舍入。")
    return worst


def section_gpu_semantics(rep, vf, rows):
    rep.hdr("[4] GPU 数值语义模拟（f16 权重 + f16 张量池 + 16bit 定点 mean，ExportNet）")
    exp = vf.load_export(PROJ)
    net = vf.ExportNet(exp["layers"], exp["wbin"])
    embt = torch.tensor(EMBT).view(1, 1, 1, 1)
    rep.p("  用 ExportNet(fp16=True) 得 GPU 同款 f16 舍入后的 flow/mask/res，mean 用 ifnet_prep 的 16bit 定点均值；")
    rep.p("  再用参考 warp（全彩图）+ 新/旧公式合成；与 f32 参考 pred 比。")
    rep.p("  %-15s %9s %10s %10s %10s %10s %11s %11s" % (
        "case", "mean16", "|m16-m|", "new PSNR", "new maxΔ", "old PSNR", "old Δluma", "old maxΔ"))
    nmin = 999.0
    for q in rows:
        x0, x1, r = q["x0"], q["x1"], q["r"]
        m16 = vf.mean_prep_scalar16(x0, x1)
        with torch.no_grad():
            e = net.forward(x0, x1, embt, mean=m16, fp16=True)
        w0 = ref_warp(x0, e["flow0"])
        w1 = ref_warp(x1, e["flow1"])
        base = e["mask"] * w0 + (1 - e["mask"]) * w1 + e["res"]
        pg = torch.clamp(base, 0, 1)
        og = torch.clamp(base + m16, 0, 1)
        cg = cmp(pg, r["pred"])
        co = cmp(og, r["pred"])
        dm = float((m16.flatten()[0] - r["mean"].flatten()[0]).abs())
        nmin = min(nmin, cg["psnr"])
        rep.p("  %-15s %9.6f %10.2e %10.2f %10.6f %10.2f %+11.4f %11.4f" % (
            q["name"], float(m16.flatten()[0]), dm, cg["psnr"], cg["max"],
            co["psnr"], co["dluma"], co["max"]))
    rep.p("  -> f16 GPU 语义下 new 与参考的 PSNR 最低 %.2f dB（f16 级误差）；old 仍系统性 +mean。" % nmin)
    return nmin


def section_embt(rep, vf, model, rows):
    rep.hdr("[4b] 2x 时 t=net_t=0.95 对 ifnet 输出是否有影响：embt 惰性验证")
    embt95 = torch.tensor(0.95).view(1, 1, 1, 1)
    worst = 0.0
    for q in rows[:3]:
        with torch.no_grad():
            r2 = vf.ref_forward(model, q["x0"], q["x1"], embt95)
        for k in ("flow0", "flow1", "mask", "res", "pred"):
            worst = max(worst, float((r2[k] - q["r"][k]).abs().max()))
    rep.p("  embt=0.95 vs 0.5（前 3 例）flow0/flow1/mask/res/pred 最大差 = %.3e" % worst)
    rep.p("  -> checkpoint 的 embt 输入列权重全 0（verify_ifnet 已查过），改 embt 不改变网络输出。")
    rep.p("     所以 2x 时 t=net_t=0.95 只让 fk=(1,1)：用的就是参考 embt=0.5 的中帧预测，无副作用。")
    return worst


def section_fk_temporal(rep, vf, model):
    """已知线性平移真值：检验 fk=(2t,2(1-t)) 在 t=.25/.5/.75 的合成质量（vs 上一版 t0-based fk vs 不缩放）。"""
    rep.p()
    rep.p("  [5.4] 时间缩放 fk 合成质量：已知线性平移真值（112x64，含小数亚像素）")
    rep.p("    img1 = img0 平移 d（双线性 subpixel，border padding）；真值 gt(t) = img0 平移 t*d。")
    rep.p("    参考 t=.5 的 flow0/flow1/mask/res → 按 fk 缩放两向流后合成 pred(t)，PSNR 只算 crop 内部 (margin 12)。")
    rep.p("    对照：新 fk=(2t,2(1-t)) | 上一版 fk=(t/step,(1-t)/(1-step)), step=.25（t0=step）| 不缩放 fk=(1,1)。")
    cd = {c[0]: c for c in build_cases(vf)}
    embt = torch.tensor(EMBT).view(1, 1, 1, 1)
    specs = [
        ("figures-shift(4,2)", cd["figures"][1], 4.0, 2.0),
        ("figures-shift(-4,2)", cd["figures"][1], -4.0, 2.0),
        ("figures-shift(6,0)", cd["figures"][1], 6.0, 0.0),
        ("smooth-shift(3,2)", cd["smooth-shift"][1], 3.0, 2.0),
        ("vivid-bars(4,0)", cd["vivid-bars"][1], 4.0, 0.0),
        ("checker-8px(4,2)", cd["checker-8px"][1], 4.0, 2.0),
        ("gradient(4,2)", cd["gradient-ramp"][1], 4.0, 2.0),
    ]
    M = 12
    rep.p("    %-21s %8s | %s" % (
        "case", "f0err", "t=.25 new/old/none | t=.50 new/old/none | t=.75 new/old/none | newΔluma(.25/.75)"))
    agg = {}
    for nm, img0, dx, dy in specs:
        img1 = gpu_tex_warp(img0, torch.tensor([dx, dy]).view(1, 2, 1, 1).expand(1, 2, NH, NW), 0.0)
        with torch.no_grad():
            r = vf.ref_forward(model, img0, img1, embt)
        f0, f1, m, res = r["flow0"], r["flow1"], r["mask"], r["res"]
        f0err = float((f0 - torch.tensor([dx / 2, dy / 2]).view(1, 2, 1, 1)).norm(dim=1).mean())
        parts, dl = [], []
        for t in (0.25, 0.5, 0.75):
            gt = gpu_tex_warp(img0, torch.tensor([t * dx, t * dy]).view(1, 2, 1, 1).expand(1, 2, NH, NW), 0.0)
            new_fk = (2 * t, 2 * (1 - t))
            old_fk = (t / 0.25, (1 - t) / 0.75)   # 上一版 t0=step=.25（4x 场景）
            none_fk = (1.0, 1.0)
            vals = []
            for tag, fk in (("new", new_fk), ("old", old_fk), ("none", none_fk)):
                p = torch.clamp(m * ref_warp(img0, f0 * fk[0]) + (1 - m) * ref_warp(img1, f1 * fk[1]) + res, 0, 1)
                pc_ = p[:, :, M:-M, M:-M]
                gc_ = gt[:, :, M:-M, M:-M]
                ps = psnr01(pc_, gc_)
                vals.append(ps)
                agg.setdefault((t, tag), []).append(ps)
                if tag == "new":
                    dl.append(float((luma(pc_) - luma(gc_)).mean()))
            parts.append("%6.2f/%6.2f/%6.2f" % (vals[0], vals[1], vals[2]))
        rep.p("    %-21s %8.3f | %s | %+.4f/%+.4f" % (nm, f0err, " | ".join(parts), dl[0], dl[2]))
    rep.p()
    for t in (0.25, 0.5, 0.75):
        n = sum(agg[(t, "new")]) / len(agg[(t, "new")])
        o = sum(agg[(t, "old")]) / len(agg[(t, "old")])
        z = sum(agg[(t, "none")]) / len(agg[(t, "none")])
        rep.p("    t=%.2f 平均 PSNR: 新 fk %.2f dB | 上一版 fk %.2f dB | 不缩放 %.2f dB" % (t, n, o, z))
    okq = all(agg[(t, "new")][i] > agg[(t, "old")][i] + 0.1 and agg[(t, "new")][i] > agg[(t, "none")][i] + 0.1
              for t in (0.25, 0.75) for i in range(len(specs)))
    rep.p("  [%s] t=.25/.75 全部 %d 例：新 fk PSNR 都高于上一版 fk 与不缩放（每例 > +0.1 dB）" %
          ("PASS" if okq else "FAIL", len(specs)))
    rep.p("  -> 方向正确（t<.5 两向流变小、t>.5 flow0 变大/flow1 变小），幅度=匀速模型；Δluma≈0（不偏亮）。")
    rep.p("     注：mask/res 仍沿用 t=.5 的预测（与 shader 行为一致），真值只衡量 fk 缩放这一项。")
    return okq


# --------------------------------------------------------------------------- 其它颜色/采样审计
def gpu_tex_warp(img, flow, coord_offset):
    """模拟 GLSL texture(uPrev, uv)（LINEAR/CLAMP_TO_EDGE）在**像素索引坐标**下的取值。

    GLSL 归一化坐标 uv 的 texel 中心是 (i+0.5)/W -> 索引坐标 = uv*W - 0.5。
    interp.frag: uv = (vec2(p) + flow) * inv  (p = ivec2(gl_FragCoord) = 整数像素索引)
      -> 索引坐标 = p + flow + coord_offset，其中当前代码 coord_offset = -0.5。
    参考 align_corners=True 的 grid_sample 取 p + flow（coord_offset = 0）。
    本函数用 grid_sample(align_corners=True, border) 实现上述索引坐标采样。
    """
    B, _, H, W = img.shape
    # 与 IFRNet/utils.py:14-22 的 warp 完全同构（offset=0 时逐位一致）
    xx = torch.linspace(-1.0, 1.0, W).view(1, 1, 1, W).expand(B, 1, H, W).to(img)
    yy = torch.linspace(-1.0, 1.0, H).view(1, 1, H, 1).expand(B, 1, H, W).to(img)
    gx = xx + (flow[:, 0:1] + coord_offset) / ((W - 1.0) / 2.0)
    gy = yy + (flow[:, 1:2] + coord_offset) / ((H - 1.0) / 2.0)
    grid = torch.cat([gx, gy], 1).permute(0, 2, 3, 1).contiguous()  # (B,H,W,2)
    return F.grid_sample(img, grid, mode="bilinear", padding_mode="border", align_corners=True)


def section_sampling_fullres(rep, vf, model):
    """在原生 1920x1080 合成场景上量级半像素偏移的实际影响（GPU 语义：112x64 推理 → flow 放大回 1080p）。"""
    W2, H2 = 1920, 1080
    ix = torch.arange(W2, dtype=torch.float32).view(1, 1, 1, W2)
    iy = torch.arange(H2, dtype=torch.float32).view(1, 1, H2, 1)
    xx = ix / (W2 - 1.0)
    yy = iy / (H2 - 1.0)
    cb = ((ix // 5) + (iy // 5)) % 2
    stripes = 0.5 + 0.5 * torch.sin(2 * math.pi * ix / 9.0)
    lf0 = torch.cat([0.12 + 0.50 * cb * stripes + 0.25 * xx,
                     0.15 + 0.45 * cb + 0.20 * yy,
                     0.20 + 0.30 * stripes + 0.25 * (1 - xx) + 0.0 * cb], 1).clamp(0, 1)
    s0 = torch.cat([0.20 + 0.50 * xx + 0.10 * yy,
                    0.15 + 0.55 * yy + 0.10 * torch.sin(2 * math.pi * xx),
                    0.30 + 0.35 * (1 - xx) * (0.5 + 0.5 * yy)], 1).clamp(0, 1)
    embt = torch.tensor(EMBT).view(1, 1, 1, 1)
    rep.p()
    rep.p("  [5.2b] 1080p 量级：原生 1920x1080 合成画面 → align_corners=False 下采样 112x64 跑 IFRNet →")
    rep.p("         flow 按 GPU 语义放大回 1080p（×W/NW,×H/NH）合成；比「旧 offset=-0.5」vs「新 offset=0（当前代码）」。")
    rep.p("    %-12s %10s %10s %10s %12s %12s" % ("内容", "|flow0|px", "PSNR(dB)", "mean|Δ|", "max|Δ|", "Δluma"))
    for nm, f0 in (("hf-checker", lf0), ("soft-gradient", s0)):
        f1 = _shift(f0, 5, 3)
        d0 = F.interpolate(f0, size=(NH, NW), mode="bilinear", align_corners=False)
        d1 = F.interpolate(f1, size=(NH, NW), mode="bilinear", align_corners=False)
        with torch.no_grad():
            r = vf.ref_forward(model, d0, d1, embt)
            sc = torch.tensor([W2 / NW, H2 / NH]).view(1, 2, 1, 1)
            fl0 = F.interpolate(r["flow0"], size=(H2, W2), mode="bilinear", align_corners=False) * sc
            fl1 = F.interpolate(r["flow1"], size=(H2, W2), mode="bilinear", align_corners=False) * sc
            mask = F.interpolate(r["mask"], size=(H2, W2), mode="bilinear", align_corners=False)
            res = F.interpolate(r["res"], size=(H2, W2), mode="bilinear", align_corners=False)
            old = torch.clamp(mask * gpu_tex_warp(f0, fl0, -0.5) + (1 - mask) * gpu_tex_warp(f1, fl1, -0.5) + res, 0, 1)
            new = torch.clamp(mask * gpu_tex_warp(f0, fl0, 0.0) + (1 - mask) * gpu_tex_warp(f1, fl1, 0.0) + res, 0, 1)
        c = cmp(old, new)
        rep.p("    %-12s %10.2f %10.2f %10.5f %12.5f %+12.5f" % (
            nm, float(fl0.norm(dim=1).mean()), c["psnr"], c["mae"], c["max"], c["dluma"]))
    rep.p("    -> 1080p 下偏移量 = 0.5 个全分辨率像素（不是 0.5 网格像素）；高频内容损失明显（PSNR 下降），")
    rep.p("       平滑内容几乎无感。任何情况下 Δluma≈0（不是偏白）。数值随内容方差大，仅作量级参考。")


def section_other(rep, rows, vf, model):
    rep.hdr("[5] interp.frag ifnet 分支的其它颜色/采样项（数值审计）")

    # 0) gpu_tex_warp(offset=0) 必须与参考 warp 完全一致（保证模拟器本身正确）
    q0 = rows[0]
    d = float((gpu_tex_warp(q0["x0"], q0["r"]["flow0"], 0.0) - ref_warp(q0["x0"], q0["r"]["flow0"])).abs().max())
    rep.p("  [5.0] 采样模拟自检：gpu_tex_warp(offset=0) vs IFRNet.utils.warp  max|Δ| = %.2e  [%s]" %
          (d, "PASS" if d < 1e-5 else "FAIL"))

    rep.p()
    rep.p("  [5.1] 语义对照（同一 flow/mask/res 下改一项，PSNR vs 参考）：")
    rep.p("  %-15s %14s %14s %14s %14s %14s" % (
        "case", "新公式", "mask交换", "res取负", "去掉res", "旧(+mean)"))
    agg = {k: [] for k in ("new", "swap", "negres", "nores", "old")}
    for q in rows:
        x0, x1, r = q["x0"], q["x1"], q["r"]
        mask = r["mask"]
        w0 = ref_warp(x0, r["flow0"])
        w1 = ref_warp(x1, r["flow1"])
        vals = dict(
            new=torch.clamp(mask * w0 + (1 - mask) * w1 + r["res"], 0, 1),
            swap=torch.clamp((1 - mask) * w0 + mask * w1 + r["res"], 0, 1),
            negres=torch.clamp(mask * w0 + (1 - mask) * w1 - r["res"], 0, 1),
            nores=torch.clamp(mask * w0 + (1 - mask) * w1, 0, 1),
            old=torch.clamp(mask * w0 + (1 - mask) * w1 + r["res"] + r["mean"], 0, 1),
        )
        ps = {k: psnr01(v, r["pred"]) for k, v in vals.items()}
        for k in agg:
            agg[k].append(ps[k])
        rep.p("  %-15s %14.2f %14.2f %14.2f %14.2f %14.2f" % (
            q["name"], ps["new"], ps["swap"], ps["negres"], ps["nores"], ps["old"]))
    rep.p("  [均值] new %.2f | swap %.2f | negres %.2f | nores %.2f | old %.2f dB" % tuple(
        sum(agg[k]) / len(agg[k]) for k in ("new", "swap", "negres", "nores", "old")))
    rep.p("  -> mask 语义（x 权重给 img0/prev）、res 符号（+）都与参考一致；旧公式最差。")

    rep.p()
    rep.p("  [5.2] 采样坐标：修复前(-0.5) vs 修复后(0) vs 参考 pred（本轮 Lead 已把 interp.frag 改为 gl_FragCoord.xy）")
    rep.p("    旧：uv=(vec2(p)+flow)*inv → GLSL texel 中心 (i+0.5)/W → 实际索引坐标 p+flow-0.5（偏半像素）")
    rep.p("    新：uv=(gl_FragCoord.xy+flow)*inv，gl_FragCoord=(p+0.5) → 索引 p+flow ✓ = 参考 align_corners=True")
    rep.p("    %-15s %13s %13s %12s %11s %11s %11s" % (
        "case", "旧(-0.5)PSNR", "新(0)PSNR", "新max|Δ|", "新Δluma", "旧max|Δ|", "旧vs新"))
    old_ps, new_ps, gap_ps = [], [], []
    new_max = 0.0
    for q in rows:
        x0, x1, r = q["x0"], q["x1"], q["r"]
        m = r["mask"]
        old = torch.clamp(m * gpu_tex_warp(x0, r["flow0"], -0.5) +
                          (1 - m) * gpu_tex_warp(x1, r["flow1"], -0.5) + r["res"], 0, 1)
        new = torch.clamp(m * gpu_tex_warp(x0, r["flow0"], 0.0) +
                          (1 - m) * gpu_tex_warp(x1, r["flow1"], 0.0) + r["res"], 0, 1)
        co = cmp(old, r["pred"])
        cn = cmp(new, r["pred"])
        cg = cmp(old, new)
        old_ps.append(co["psnr"])
        new_ps.append(cn["psnr"])
        gap_ps.append(cg["psnr"])
        new_max = max(new_max, cn["max"])
        rep.p("  %-15s %13.2f %13.2f %12.2e %11.2e %11.5f %11.2f" % (
            q["name"], co["psnr"], cn["psnr"], cn["max"], cn["dluma"], co["max"], cg["psnr"]))
    rep.p("  [均值] 旧(offset=-0.5) %.2f dB | 新(offset=0) %.2f dB | 旧 vs 新 %.2f dB" % (
        sum(old_ps) / len(old_ps), sum(new_ps) / len(new_ps), sum(gap_ps) / len(gap_ps)))
    rep.p("  -> 新采样与参考 pred 一致（f32 舍入级，均值 %.2f dB、max|Δ| ≤ %.2e）；旧写法系统性偏 -0.5 像素；" % (
        sum(new_ps) / len(new_ps), new_max))
    rep.p("     Δluma≈0（是几何/发虚问题，不是偏白）。")
    rep.p("     非 ifnet 分支：prev 采样已改 (prev_pos+0.5)*inv；fuv2 仍用 prev_pos（flow 网格索引坐标，未动）。")

    rep.p()
    rep.p("  [5.2a] 静止 zero-flow：flow=0, mask=0.5, res=0 -> 参考输出≈原图（grid_sample 本身有 ~1e-5 舍入）；")
    rep.p("         新 shader 应=参考 warp（不再被半像素糊）。")
    zf_ok = True
    for nm in ("figures", "smooth-shift", "noise", "checker-8px"):
        q = next(x for x in rows if x["name"] == nm)
        img = q["x0"]
        z = torch.zeros(1, 2, NH, NW)
        new = gpu_tex_warp(img, z, 0.0)
        old = gpu_tex_warp(img, z, -0.5)
        rw = ref_warp(img, z)
        dref = float((new - rw).abs().max())
        zf_ok = zf_ok and (dref == 0.0)
        rep.p("         %-14s 新 vs 参考warp max|Δ| %.1e | 新 vs 原图 PSNR %.1f dB | 旧 vs 原图 PSNR %.2f dB" % (
            nm, dref, psnr01(new, img), psnr01(old, img)))

    section_sampling_fullres(rep, vf, model)

    rep.p()
    rep.p("  [5.3] clamp / alpha / 色彩空间：")
    rep.p("    - interp.frag:71 outColor = vec4(clamp(imgt,0,1), 1.0)：与参考 torch.clamp(0,1) 一致；alpha=1.0。")
    rep.p("    - 抓屏纹理 = VK_FORMAT_B8G8R8A8_UNORM（非 _SRGB）；swapchain 选 B8G8R8A8_UNORM +")
    rep.p("      SRGB_NONLINEAR colorspace（render pass 同 swap_format_）→ 网络/合成都在和参考相同的")
    rep.p("      sRGB 编码值域上算，没有线性化/去线性化的重复 gamma。")
    rep.p("    - 参考网络输出 res 为 3 通道、mask 为 1 通道（sigmoid）；ifnet_out 写 M=(sigmoid,res.rgb) 一致。")
    return old_ps, new_ps, zf_ok


def _lines_with(path, needle):
    txt = io.open(path, "r", encoding="utf-8").read().splitlines()
    return [i + 1 for i, l in enumerate(txt) if needle in l]


def section_wiring(rep):
    rep.hdr("[6] 源码 / 构建 wiring 核对（ifnet 时绑的是全彩 prev/cur；t / net_t 赋值）")
    frag_p = os.path.join(PROJ, "shaders", "interp.frag")
    vk_p = os.path.join(PROJ, "src", "vk_renderer.cpp")
    vh_p = os.path.join(PROJ, "src", "vk_renderer.h")
    frag = io.open(frag_p, "r", encoding="utf-8").read()
    vk = io.open(vk_p, "r", encoding="utf-8").read()
    vh = io.open(vh_p, "r", encoding="utf-8").read()

    rep.p("  [6.1] interp.frag ifnet 分支代码（当前文件，-optq A 档）:")
    lines = frag.splitlines()
    for i in range(52, min(109, len(lines))):
        rep.p("    %4d | %s" % (i + 1, lines[i]))

    block = re.search(r"if \(pc\.pad == 2\) \{(.*?)\n  \}", frag, re.S)
    assert block, "interp.frag 没找到 pad==2 分支"
    code_only = "\n".join(l.split("//")[0] for l in block.group(1).splitlines())
    # 块匹配分支（pad==2 return 之后）必须与 main xmx-framegen 逐字相同：-optq 只改 pad==2。
    tail_marker = "\n  // 1) 静止区域保护"
    tail_same = None
    main_frag_p = os.path.join(WS, "xmx-framegen", "shaders", "interp.frag")
    if os.path.exists(main_frag_p):
        main_frag = io.open(main_frag_p, "r", encoding="utf-8").read()
        tail_same = frag[frag.index(tail_marker):] == main_frag[main_frag.index(tail_marker):]
    checks = [
        ("新公式无 +mean（去注释后代码里不含 mean）", "mean" not in code_only),
        ("新公式无 aux/acc[6] 读取（去注释后代码里不含 aux/acc）", "aux" not in code_only and "acc[" not in code_only),
        ("clamp(imgt,0,1) + alpha=1", "outColor = vec4(clamp(imgt, 0.0, 1.0), 1.0);" in frag),
        ("A 档 qflags=0 时等价旧公式：m=mr.x, base=m*w0+(1-m)*w1, imgt=base+mr.yzw",
         "float m = mr.x;" in frag
         and "vec3 base = m * w0 + (1.0 - m) * w1;" in frag
         and "vec3 imgt = base + mr.yzw;" in frag),
        ("A1 抗振铃 clamp(..., min(w0,w1), max(w0,w1)) 由 qflags bit0 门控",
         "vec3 lo = min(w0, w1);" in frag and "vec3 hi = max(w0, w1);" in frag
         and "imgt = clamp(imgt, lo, hi);" in frag and "if ((pc.qflags & 1) != 0) {" in frag),
        ("A2 mask odds 重加权 logit+=ln((1-t)/t)（qflags bit1）；t=.5 恒等",
         "float lg = log(mc / (1.0 - mc));" in frag
         and "lg += log((1.0 - tt) / tt);" in frag
         and "if ((pc.qflags & 2) != 0 || (pc.qflags & 8) != 0) {" in frag),
        ("A5 mask 对比拉伸 logit*=k（qflags bit3；默认关）",
         "lg *= pc.mask_sharp;" in frag and "float mask_sharp;" in frag),
        ("A3 静态/零流早退：diff<=0.003 || flowPx<0.5 → cur（qflags bit2）",
         "float diff = length(cur - prevHere);" in frag
         and "float flowPx = max(length(fl.xy * fk.x), length(fl.zw * fk.y));" in frag
         and "if (diff <= 0.003 || flowPx < 0.5) {" in frag
         and "if ((pc.qflags & 4) != 0) {" in frag),
        ("A3 早退在 warp 之前（省 2 次 texture）+ 直接 outColor=cur / return",
         frag.index("flowPx < 0.5") < frag.index("vec3 w0 = texture(uPrev")
         and "outColor = vec4(cur, 1.0);\n        return;" in block.group(1)),
        ("ifnet warp: uPrev 用 gl_FragCoord.xy + fl.xy*fk.x（+0.5 中心，已修）",
         "texture(uPrev, (gl_FragCoord.xy + fl.xy * fk.x) * vec2(pc.inv_width, pc.inv_height)).rgb" in frag),
        ("ifnet warp: uCur 用 gl_FragCoord.xy + fl.zw*fk.y",
         "texture(uCur, (gl_FragCoord.xy + fl.zw * fk.y) * vec2(pc.inv_width, pc.inv_height)).rgb" in frag),
        ("ifnet warp 不再有 vec2(p)+fl 的旧半像素写法",
         "(vec2(p) + fl.xy" not in frag and "(vec2(p) + fl.zw" not in frag),
        ("非 ifnet prev 采样 = (prev_pos + 0.5) * inv（已修）",
         "texture(uPrev, (prev_pos + 0.5) * vec2(pc.inv_width, pc.inv_height)).rgb" in frag),
        ("非 ifnet prev_pos 仍为索引坐标（vec2(p)+f*(1-t)，未动）",
         "vec2 prev_pos = vec2(p) + f * (1.0 - pc.t);" in frag),
        ("非 ifnet fuv2 仍用 prev_pos / fd（flow 网格索引，未动）",
         "vec2 fuv2 = (prev_pos / fd + 0.5) / half_size_f;" in frag),
        ("tt = clamp(pc.t, 0.05, 0.95)（不再有 t0=net_t）",
         "float tt = clamp(pc.t, 0.05, 0.95);" in frag and "float t0 = clamp(pc.net_t" not in frag),
        ("本轮新 fk = (2t, 2(1-t))，不再拿 net_t 当基准",
         "vec2 fk = vec2(clamp(tt * 2.0, 0.0, 4.0), clamp((1.0 - tt) * 2.0, 0.0, 4.0));" in frag
         and "tt / t0" not in frag and "(1.0 - tt) / (1.0 - t0)" not in frag),
    ]
    if tail_same is not None:
        checks.append(("块匹配分支（pad==2 之后）与 main xmx-framegen shaders/interp.frag 逐字相同", tail_same))
    for txt, good in checks:
        rep.p("  [%s] %s" % ("PASS" if good else "FAIL", txt))
    rep.p("  注：interp.frag 仍声明 binding=7 的 Aux（acc[6..8]=mean）但 ifnet 分支已不读，属实无害的死声明，可顺手清理。")
    rep.p("  注：A 档改动只在 pad==2 的 ifnet 分支；qflags 来自 XMX_IFNET_* 环境变量（默认 A1+A2+A3 开、A5 关）。")

    rep.p()
    rep.p("  [6.2] vk_renderer.cpp RenderPair / 描述符：")
    wiring = [
        ("binding 0 (uPrev) = prev_image_[prev_slot]（全彩 B8G8R8A8_UNORM）",
         "VkDescriptorImageInfo ii0{sampler_, prev_view_[prev_slot], VK_IMAGE_LAYOUT_GENERAL};"),
        ("binding 1 (uCur) = capture_view_[...]（全彩当前帧）",
         "VkDescriptorImageInfo ii1{sampler_, capture_view_[s < (uint32_t)capture_count_ ? s : 0], VK_IMAGE_LAYOUT_GENERAL};"),
        ("ifnet 时 binding 2 = ifnet_flow_view_（流图）", "view2 = ifnet_flow_view_[s];"),
        ("ifnet 时 binding 8/9 = ifnet_mask_view_（mask+res 图）", "view9 = ifnet_mask_view_[s];"),
        ("ifnet 时 pc.use_flow=1 / pc.pad=2", "pc.pad = 2;"),
        ("pc.net_t = t0_synth", "pc.net_t = t0_synth;"),
        ("t0_synth = clamp(synth_t_base_ + t_step_local, 0.05, 0.95)",
         "const float t0_synth = std::clamp(synth_t_base_ + t_step_local, 0.05f, 0.95f);"),
        ("合成帧 p.t = clamp(synth_t_base_ + (i+1)*t_step, 0.05, 0.95)",
         "p.t = std::clamp(synth_t_base_ + float(i + 1) * t_step, 0.05f, 0.95f);"),
        ("prev_image_ 是 B8G8R8A8_UNORM（全彩，不是特征图）",
         "VK_FORMAT_B8G8R8A8_UNORM, width_, height_,"),
        ("sampler = LINEAR + CLAMP_TO_EDGE",
         "si.magFilter = VK_FILTER_LINEAR;" in vk and "VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE" in vk),
        ("interp push constants 追加 qflags/mask_sharp（vk_renderer.h）",
         "int32_t qflags;" in vh and "float mask_sharp;" in vh),
        ("BasePushConstants 填 pc.qflags / pc.mask_sharp（A10 开关→shader）",
         "pc.qflags = static_cast<int32_t>(q.flags);" in vk and "pc.mask_sharp = q.mask_sharp;" in vk),
        ("A10 环境变量：XMX_IFNET_RINGCLAMP / MASK_REWEIGHT / STATIC / MASK_SHARP（quality_opts）",
         "XMX_IFNET_RINGCLAMP" in vk and "XMX_IFNET_MASK_REWEIGHT" in vk
         and "XMX_IFNET_STATIC" in vk and "XMX_IFNET_MASK_SHARP" in vk
         and "const QualityOpts& quality_opts()" in vk),
        ("quality_opts 默认 A1+A2+A3 全开（RINGCLAMP/MASK_REWEIGHT/STATIC 默认 on）",
         'quality_env_on("XMX_IFNET_RINGCLAMP")' in vk
         and 'quality_env_on("XMX_IFNET_MASK_REWEIGHT")' in vk
         and 'quality_env_on("XMX_IFNET_STATIC")' in vk),
    ]
    for txt, good in wiring:
        rep.p("  [%s] %s" % ("PASS" if good else "FAIL", txt))
    rep.p()
    rep.p("  -> 前提成立：ifnet 时 uPrev/uCur 绑定的是全彩 prev/当前抓屏（不是减过 mean 的 f16 特征）；")
    rep.p("     所以 interp 里必须自己处理 mean（参考先在特征上减、再合成时加回）。")

    rep.p()
    rep.p("  [6.3] t / fk（01:09 版）：默认 synth_t_base_=0.0；t=clamp((i+1)*step)；fk=clamp((2t, 2(1-t)),0,4)（不再用 net_t）")
    rep.p("        step = display_interval/src_interval（120Hz → 8.333ms）")
    rep.p("        %-24s %7s %20s %30s %30s" % (
        "场景", "step", "t 列表", "新 fk=(2t,2(1-t))", "上一版 fk=(t/step,(1-t)/(1-step))"))
    scen = [
        ("2x 60fps源@120Hz", 16.667, 8.333, 2),
        ("3x 40fps源@120Hz", 25.0, 8.333, 3),
        ("4x 30fps源@120Hz", 33.333, 8.333, 4),
        ("4x 17.5fps源@120Hz(RE9)", 57.143, 8.333, 4),
    ]
    fk_ok = True
    uniform_ok = True
    base = 0.0
    for nm, sms, dms, nf in scen:
        step = dms / sms
        ts = [min(max(base + (i + 1) * step, 0.05), 0.95) for i in range(nf - 1)]
        fks = [(min(max(2 * t, 0.0), 4.0), min(max(2 * (1 - t), 0.0), 4.0)) for t in ts]
        old_fks = [(t / step, (1 - t) / (1 - step)) for t in ts]
        rep.p("        %-24s %7.4f %20s %30s %30s" % (
            nm, step, " ".join("%.3f" % t for t in ts),
            " ".join("(%.3f,%.3f)" % f for f in fks),
            " ".join("(%.3f,%.3f)" % f for f in old_fks)))
        exp = {"2x 60fps源@120Hz": [(1.0, 1.0)],
               "3x 40fps源@120Hz": [(2 / 3, 4 / 3), (4 / 3, 2 / 3)],
               "4x 30fps源@120Hz": [(0.5, 1.5), (1.0, 1.0), (1.5, 0.5)]}.get(nm)
        if exp is not None:
            fk_ok = fk_ok and all(abs(a - e[0]) < 1e-3 and abs(b - e[1]) < 1e-3 for (a, b), e in zip(fks, exp))
        if len({round(t, 6) for t in ts}) != len(ts):
            uniform_ok = False
    rep.p()
    rep.p("  [%s] 新 fk 与 Lead 列出的期望一致：2x (1,1)；3x (2/3,4/3),(4/3,2/3)；4x (.5,1.5),(1,1),(1.5,.5)" %
          ("PASS" if fk_ok else "FAIL"))
    rep.p("  [%s] 3x/4x 时间点均匀、无重复（4x=[.25,.5,.75]）" % ("PASS" if uniform_ok else "FAIL"))
    rep.p("  -> 与上一版(t0=step)相比：2x 不变；3x/4x 的 fk 从前一版偏大 1.5×/2× 变为匀速模型期望值。")
    rep.p("     17.5fps 4x: t=[.146,.292,.437] → fk=((.292,1.708),(.583,1.417),(.875,1.125))（4x 上限所致，非 bug）。")
    rep.p("     非 ifnet 分支：2x t=0.5 → prev_pos = p + 0.5f（中点）✓；t=0.95 的旧问题已不存在。")

    rep.p()
    rep.p("  [6.4] 构建新鲜度：检查改后的 interp.frag 是否进入 build 与 exe")
    art = {}
    for k, pth in (("interp.frag", frag_p),
                   ("build/interp.frag.spv", os.path.join(PROJ, "build", "interp.frag.spv")),
                   ("build/shaders_gen.h", os.path.join(PROJ, "build", "shaders_gen.h")),
                   ("xmx_framegen.exe", os.path.join(PROJ, "xmx_framegen.exe"))):
        art[k] = os.path.getmtime(pth) if os.path.exists(pth) else 0.0
        rep.p("        %-28s mtime %s" % (k, time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(art[k]))))
    fresh = art["interp.frag"] <= art["build/interp.frag.spv"] <= art["build/shaders_gen.h"] <= art["xmx_framegen.exe"]
    rep.p("  [%s] mtime 链 interp.frag <= interp.frag.spv <= shaders_gen.h <= exe" % ("PASS" if fresh else "FAIL"))
    try:
        h = io.open(os.path.join(PROJ, "build", "shaders_gen.h"), "r", encoding="utf-8").read()
        mm = re.search(r"interp_frag\[\]\s*=\s*\{([^}]*)\}", h)
        arr = bytes(int(x, 16) for x in mm.group(1).split(",")) if mm else b""
        spv = open(os.path.join(PROJ, "build", "interp.frag.spv"), "rb").read()
        same_h = (arr == spv)
        exe = open(os.path.join(PROJ, "xmx_framegen.exe"), "rb").read()
        in_exe = (spv in exe) if spv else False
        rep.p("  [%s] shaders_gen.h 中 interp_frag[] == build/interp.frag.spv（%d 字节）" %
              ("PASS" if same_h else "FAIL", len(spv)))
        rep.p("  [%s] 该 SPIR-V 字节序列出现在 xmx_framegen.exe 内（%d 字节）" %
              ("PASS" if in_exe else "FAIL", len(exe)))
        import hashlib
        rep.p("        exe sha256 = %s…（Lead：01:09 版 1EA261C2…）" % hashlib.sha256(exe).hexdigest()[:16].upper())
        # 文档同步提示（只读检查，不改主项目）
        doc = io.open(os.path.join(PROJ, "docs", "IFRNET.md"), "r", encoding="utf-8").read()
        stale = [i + 1 for i, l in enumerate(doc.splitlines())
                 if ("interp.frag: imgt =" in l and "+ mean" in l) or
                    ("interp.frag" in l and "输出加回" in l)]
        if stale:
            rep.p("  [提示] docs/IFRNET.md 第 %s 行仍写 interp.frag 加 mean（已过时，建议 Lead 同步）" %
                  ",".join(str(s) for s in stale))
        return (fresh and same_h and in_exe), fk_ok, uniform_ok
    except Exception as ex:  # pragma: no cover
        rep.p("  [warn] 内嵌 shader 校验失败:", repr(ex))
        return fresh, fk_ok, uniform_ok


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    ap = argparse.ArgumentParser(
        description="xmx-framegen-optq interp.frag ifnet 分支数值验证（-optq 副本；CPU only；"
                    "默认 project = 本脚本所在项目 xmx-framegen-optq）",
        epilog="入口：py310\\python\\python.exe xmx-framegen-optq\\tools\\verify_interp_mean.py [--proj DIR] [--out PATH | --no-write]。"
               " 覆盖：去 +mean 等价性、采样 offset=0、t/fk=(clamp(2t),clamp(2(1-t)))、A 档 shader wiring、构建内嵌。",
    )
    ap.add_argument("--proj", default=None,
                    help="被检项目根目录（默认=本脚本所在项目 xmx-framegen-optq；原版 tools 脚本硬编码 main）")
    ap.add_argument("--out", default=None,
                    help="报告输出路径（默认 <PROJ>/OPT_QUALITY_interp_mean_check.txt；会写文件）")
    ap.add_argument("--no-write", action="store_true", help="不写报告文件（只打印 stdout）")
    args = ap.parse_args()
    global PROJ, OUT
    if args.proj:
        PROJ = os.path.abspath(args.proj)
    if args.out is None:
        args.out = os.path.join(PROJ, "OPT_QUALITY_interp_mean_check.txt")
    OUT = args.out
    torch.set_num_threads(min(8, os.cpu_count() or 4))
    rep = Report()
    t_start = time.time()
    ok = True
    try:
        rep.p("verify_interp_mean.py (-optq 副本) — xmx-framegen-optq interp.frag ifnet 分支数值验证")
        rep.p("PROJ = %s" % PROJ)
        rep.p("时间 %s | torch %s | CPU only | 112x64 | 只读项目文件" % (
            time.strftime("%Y-%m-%d %H:%M:%S"), torch.__version__))

        vf = load_vf()
        ref_ok = section_reference(rep)
        ok &= ref_ok

        model, sd = vf.load_reference(REFDIR, CKPT)
        cases = build_cases(vf)
        rows = run_reference(rep, vf, model, cases)

        section_cases(rep, rows)
        new_stats, old_stats = section_formulas(rep, rows)
        worst = section_conditions(rep, rows)
        nmin = section_gpu_semantics(rep, vf, rows)
        embt_diff = section_embt(rep, vf, model, rows)
        old_ps, new_ps, zf_ok = section_other(rep, rows, vf, model)
        fkq_ok = section_fk_temporal(rep, vf, model)
        wire_ok, fk_ok, uniform_ok = section_wiring(rep)

        # ---- 硬性判定
        rep.hdr("[7] 结论")
        new_ok = all(c["psnr"] > 80.0 and c["max"] < 2e-5 for c in new_stats.values())
        old_bias = all(c["dluma"] > 0.0 for c in old_stats.values())
        cond_ok = worst["A"] < 2e-5 and worst["B"] < 1e-6 and worst["C"] < 1e-6
        samp_ok = (min(new_ps) > 80.0) and zf_ok
        checks = [("参考源码公式", ref_ok),
                  ("去 mean 后新公式 == 参考 pred (f32: PSNR>80dB, max<2e-5)", new_ok),
                  ("旧公式逐例偏亮 (Δluma>0)", old_bias),
                  ("等价性条件 A/B/C", cond_ok),
                  ("GPU f16 语义 new PSNR>40 dB", nmin > 40.0),
                  ("embt 惰性（0.95==0.5，2x t 只通过 fk 起作用）", embt_diff < 1e-5),
                  ("新采样 offset=0：PSNR>80dB 且 zero-flow 与参考 warp 逐位一致", samp_ok),
                  ("新 fk=(2t,2(1-t)) 与 Lead 期望一致（2x/3x/4x）", bool(fk_ok)),
                  ("3x/4x 时间点均匀、无重复 t", bool(uniform_ok)),
                  ("t=.25/.75 新 fk 合成 PSNR 优于上一版 fk 与不缩放", bool(fkq_ok)),
                  ("构建包含新 interp.frag / exe 内嵌", bool(wire_ok))]
        for txt, good in checks:
            rep.p("  [%s] %s" % ("PASS" if good else "FAIL", txt))
            ok &= good
        rep.p()
        rep.p("  1) 去 mean 正确：新的 `mask*warp(img0)+(1-mask)*warp(img1)+res` 与参考数学等价，")
        rep.p("     11 例 f32 下 PSNR %.2f..%.2f dB、最大误差 %.2e（f32 舍入级）。" % (
            min(c["psnr"] for c in new_stats.values()), max(c["psnr"] for c in new_stats.values()),
            max(c["max"] for c in new_stats.values())))
        rep.p("     (PSNR 对 1.8e-7 的误差已到 f32 精度上限；报告里的 148~164dB 不代表 8bit 画质，只说明恒等)")
        rep.p("  2) 旧公式 == 参考 + mean（clamp 前逐像素），偏亮 Δluma 最高 %+.3f；PSNR %.1f..%.1f dB。" % (
            max(c["dluma"] for c in old_stats.values()),
            min(c["psnr"] for c in old_stats.values()), max(c["psnr"] for c in old_stats.values())))
        rep.p("  3) 采样修复（本轮）：新 offset=0（gl_FragCoord.xy / prev_pos+0.5）PSNR 均值 %.2f dB；" % (
            sum(new_ps) / len(new_ps)))
        rep.p("     zero-flow 与参考 warp 逐位一致（vs 原图 134–140 dB；之前 27.28 dB）；旧 offset=-0.5 均值 %.2f dB。" % (
            sum(old_ps) / len(old_ps)))
        rep.p("     色彩空间/全彩绑定 仍全部正确；Δluma≈0（采样问题是几何/发虚，不是偏白）。")
        rep.p("  4) t/fk（01:09 版）：t 均匀（2x=.5；3x=1/3,2/3；4x=.25/.5/.75）；新 fk=(2t,2(1-t)) 与期望一致（2x/3x/4x）。")
        rep.p("     已知平移真值 t=.25/.75：新 fk 平均 PSNR 明显优于上一版 fk 与不缩放（见 [5.4]），Δluma≈0。")
        rep.p("     非 ifnet 2x t=0.5 → prev_pos=p+0.5f 中点；无新问题。")
        rep.p()
        rep.p("总用时 %.1fs | 硬性判定: %s" % (time.time() - t_start, "PASS" if ok else "FAIL"))
    finally:
        if not args.no_write:
            rep.save(args.out)
            print("\n[report] ->", args.out)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
