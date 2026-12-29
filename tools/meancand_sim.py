# -*- coding: utf-8 -*-
"""Frayxel "mean candidate" fallback: numpy acceptance simulation for interp.frag pad==2.

Run from the workspace root (no GPU / no shader change needed):
    py310\\python\\python.exe xmx-framegen-fraymean\\tools\\meancand_sim.py
    py310\\python\\python.exe xmx-framegen-fraymean\\tools\\meancand_sim.py --sets legacy
    py310\\python\\python.exe xmx-framegen-fraymean\\tools\\meancand_sim.py --sweep

What it mirrors (t = 0.5, 176x96 refs unless --tier says otherwise):
  * model output flow0/flow1 are grid pixels -> full-res = flow * (W/gw, H/gh).
  * flow / mask / res are bilinearly upsampled with GL texture() phase
    ((p+0.5)*g/W - 0.5, clamp-to-edge).
  * warp: w0 = prev(p + flow0), w1 = cur(p + flow1); bilinear, clamp-to-edge,
    sampling coordinate = pixel index + flow  (gl_FragCoord=p+0.5, uv=(p+0.5+flow)/W
    -> texel index p+flow; this is the eval_psnr.py convention).
  * mask odds reweight (identity at t=.5), A3 early-out
    (|cur-prev|<=0.003 or max|flow*2t|<0.5 -> cur), A1 clamp to [min(w0,w1),max(w0,w1)]
    + [0,1], then out = where(early, cur, clamp(...)).
  * This exactly reproduces xmx-framegen-qres/build/npu-res/psnr.json for the 112x64 and
    176x96 tiers (whole + edge-weighted, 3 legacy cases at t=.5).

Mean candidate:  mean(p) = (1-t)*prev(p) + t*cur(p)   (t=.5 -> (A+B)/2 at the same pixel)
Blend:           cand(p)  = base(p) + w(p) * (mean(p) - base(p)),  w=0 on A3-early pixels.
w comes from hand-written, case-independent threshold rules over reliability features.

Result: NO feature-gated blend on A3-active pixels wins (all rules are negative on the
17 cases).  The one WINNING use of the mean candidate is the A3 small-flow early-out:
  early = (diff<=0.003) | (max(|flow0*2t|,|flow1*2(t-1)|) < 0.5)
  * diff<=0.003 (really static)          -> cur, unchanged (TAA jitter / HUD guard)
  * flowPx<0.5 and diff>0.003            -> (1-t)*prev(p)+t*cur(p)  == mean at t=.5
That single rule ('early_mean' below) is implemented in shaders/interp.frag pad==2 behind
the XMX_MEANCAND env switch (push constant, default ON): +1.95 dB mean whole PSNR on
176x96 (14/17 positive, 3 unchanged, 0 worse); see FRAYXEL_MEANCAND.md.

Metrics per case: whole PSNR, GT-gradient-weighted PSNR (QRES Sobel weights), Canny edge MAE
(GT luma uint8 Canny 60/140 + 5x5 dilate band, mean |pred-gt| in 0..255), and the pixel-wise
improved / worsened counts (per-pixel RGB mean-abs-error vs baseline, all pixels).

Datasets:
  legacy  xmx-framegen-qres/build/npu-res/{eval/cases_eval.npz,refs/<tier>_ref.npz}
          (roll42, roll85, cross53; figuers has no GT -> skipped)
  frayxel tmp/frayxel-eval/{cases.npz,refs_<tier>.npz}  (14 procedural cases with analytic
          GT at t=.5: occlusion / thin lines / fixed HUD / crosshair / pan/rot/zoom ...)
          -- optional, skipped when the files are absent.
"""
from __future__ import annotations

import argparse
import json
import math
import os
import sys
from dataclasses import dataclass, field, asdict
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parent
ROOT = PROJECT.parent
LEGACY_EVAL = ROOT / "xmx-framegen-qres/build/npu-res/eval/cases_eval.npz"
LEGACY_REF = ROOT / "xmx-framegen-qres/build/npu-res/refs/{tier}_ref.npz"
LEGACY_PSNR = ROOT / "xmx-framegen-qres/build/npu-res/psnr.json"
NEW_EVAL = ROOT / "tmp/frayxel-eval/cases.npz"
NEW_REF = ROOT / "tmp/frayxel-eval/refs_{tier}.npz"
OUT_DEFAULT = PROJECT / "build/meancand-sim"

F32 = np.float32
LEGACY_CASES = ("roll42", "roll85", "cross53")

# cv2 (opencv-python-headless) is optional: only used for the Canny band. If it is not
# importable we fall back to a numpy OpenCV-style Canny (~identical edge mask).
_CV2 = None
for _p in (ROOT / "tmp/frayxel-eval/_vendor",):
    if _p.is_dir() and str(_p) not in sys.path:
        sys.path.append(str(_p))
try:  # pragma: no cover - environment dependent
    import cv2 as _cv2mod
    _CV2 = _cv2mod
except Exception:  # keep numpy fallback
    _CV2 = None


# --------------------------------------------------------------------------- image math
def bilinear(img, x, y):
    """Bilinear sample img[H,W,C] at index coords x,y (float arrays, clamp-to-edge).

    Pixel i's centre is at coordinate i (same convention as cv2.remap / the qres
    eval_psnr.bilinear). GL texture() at uv=(p+0.5+flow)/W is index coordinate p+flow.
    """
    h, w = img.shape[:2]
    x = np.asarray(x, dtype=F32)
    y = np.asarray(y, dtype=F32)
    x0 = np.floor(x).astype(np.int32)
    y0 = np.floor(y).astype(np.int32)
    wx = (x - x0.astype(F32))[..., None]
    wy = (y - y0.astype(F32))[..., None]
    xa = np.clip(x0, 0, w - 1)
    xb = np.clip(x0 + 1, 0, w - 1)
    ya = np.clip(y0, 0, h - 1)
    yb = np.clip(y0 + 1, 0, h - 1)
    top = img[ya, xa] * (F32(1.0) - wx) + img[ya, xb] * wx
    bot = img[yb, xa] * (F32(1.0) - wx) + img[yb, xb] * wx
    return (top * (F32(1.0) - wy) + bot * wy).astype(F32)


def upsample_grid(g, w, h):
    """GL texture() bilinear upsample of a grid [gh,gw,C] to [h,w,C] (clamp-to-edge)."""
    gh, gw = g.shape[0], g.shape[1]
    px = np.arange(w, dtype=F32) + F32(0.5)
    py = np.arange(h, dtype=F32) + F32(0.5)
    gx = np.broadcast_to((px * F32(gw / w) - F32(0.5))[None, :], (h, w)).astype(F32)
    gy = np.broadcast_to((py * F32(gh / h) - F32(0.5))[:, None], (h, w)).astype(F32)
    x0 = np.floor(gx).astype(np.int32)
    y0 = np.floor(gy).astype(np.int32)
    wx = (gx - x0.astype(F32))[..., None]
    wy = (gy - y0.astype(F32))[..., None]
    xa = np.clip(x0, 0, gw - 1)
    xb = np.clip(x0 + 1, 0, gw - 1)
    ya = np.clip(y0, 0, gh - 1)
    yb = np.clip(y0 + 1, 0, gh - 1)
    top = g[ya, xa] * (F32(1.0) - wx) + g[ya, xb] * wx
    bot = g[yb, xa] * (F32(1.0) - wx) + g[yb, xb] * wx
    return (top * (F32(1.0) - wy) + bot * wy).astype(F32)


def luma(img):
    return (img[..., 0] * F32(0.299) + img[..., 1] * F32(0.587) + img[..., 2] * F32(0.114)).astype(F32)


def sobel_weights(gt):
    """QRES edge weights: Sobel gradient magnitude of GT Rec.601 luma (unit step == 1)."""
    y = luma(gt)
    p = np.pad(y, 1, mode="edge")
    gx = ((p[:-2, 2:] + 2 * p[1:-1, 2:] + p[2:, 2:]) -
          (p[:-2, :-2] + 2 * p[1:-1, :-2] + p[2:, :-2])) / F32(4.0)
    gy = ((p[2:, :-2] + 2 * p[2:, 1:-1] + p[2:, 2:]) -
          (p[:-2, :-2] + 2 * p[:-2, 1:-1] + p[:-2, 2:])) / F32(4.0)
    return np.sqrt(gx * gx + gy * gy).astype(F32)


# ---------------------------------------------------------------- Canny band (cv2 or numpy)
def _gauss_kernel(size=5, sigma=1.4):
    ax = np.arange(size, dtype=np.float64) - (size - 1) / 2.0
    k = np.exp(-(ax * ax) / (2 * sigma * sigma))
    return k / k.sum()


def _blur(img, k):
    pad = len(k) // 2
    p = np.pad(img, ((pad, pad), (0, 0)), mode="edge")
    out = sum(k[i] * p[i:i + img.shape[0]] for i in range(len(k)))
    p = np.pad(out, ((0, 0), (pad, pad)), mode="edge")
    out = sum(k[i] * p[:, i:i + img.shape[1]] for i in range(len(k)))
    return out


def _canny_numpy(gray_u8, low=60, high=140):
    """OpenCV-style Canny (uint8 gray, 3x3 Sobel, L1 gradient, hysteresis 60/140)."""
    src = gray_u8.astype(np.float32)
    # OpenCV Canny uses a 3x3 Gaussian blur only for apertureSize > 3; default is 3.
    p = np.pad(src, 1, mode="edge")
    sx = p[1:-1, 2:] - p[1:-1, :-2]          # kernel [-1,0,1] / rows 1,0,1 (3x3 Sobel x)
    # full 3x3 Sobel
    gx = (p[:-2, 2:] + 2 * p[1:-1, 2:] + p[2:, 2:]) - (p[:-2, :-2] + 2 * p[1:-1, :-2] + p[2:, :-2])
    gy = (p[2:, :-2] + 2 * p[2:, 1:-1] + p[2:, 2:]) - (p[:-2, :-2] + 2 * p[:-2, 1:-1] + p[:-2, 2:])
    mag = np.abs(gx) + np.abs(gy)
    h, w = mag.shape
    keep = np.zeros((h, w), bool)
    ax = np.abs(gx)
    ay = np.abs(gy)
    # quantised direction: 0=horizontal gradient (compare L/R), 1=vertical, 2=diag \, 3=diag /
    direction = np.zeros((h, w), np.int8)
    direction[(ay > ax) & (ay * 0.41421356 <= ax)] = 0
    direction[(ax < ay * 0.41421356)] = 1
    direction[(ax >= ay * 0.41421356) & (ax < ay) & ((gx * gy) > 0)] = 2
    direction[(ax >= ay * 0.41421356) & (ax < ay) & ((gx * gy) < 0)] = 3
    mcent = mag[1:-1, 1:-1]
    n = np.zeros_like(mcent)
    d = direction[1:-1, 1:-1]
    nb = [(0, -1, 0, 1), (-1, 0, 1, 0), (-1, -1, 1, 1), (-1, 1, 1, -1)]
    for i, (dy0, dx0, dy1, dx1) in enumerate(nb):
        a = mag[1 + dy0:h - 1 + dy0, 1 + dx0:w - 1 + dx0]
        b = mag[1 + dy1:h - 1 + dy1, 1 + dx1:w - 1 + dx1]
        sel = d == i
        n[sel] = np.maximum(a[sel], b[sel])
    keep[1:-1, 1:-1] = mcent >= n
    keep &= mag > 0
    strong = keep & (mag >= high)
    weak = keep & (mag >= low) & ~strong
    # hysteresis flood fill
    out = strong.copy()
    frontier = strong.copy()
    while frontier.any():
        f = np.pad(frontier, 1, mode="constant", constant_values=False)
        grow = np.zeros_like(frontier)
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                grow |= f[1 + dy:h + 1 + dy, 1 + dx:w + 1 + dx]
        frontier = grow & weak & ~out
        out |= frontier
    return out


def canny_edges(gt):
    u8 = np.clip(np.rint(gt.astype(np.float64) * 255.0), 0, 255).astype(np.uint8)
    if _CV2 is not None:
        gray = _CV2.cvtColor(u8, _CV2.COLOR_RGB2GRAY)
        return _CV2.Canny(gray, 60, 140) > 0
    gray = np.rint(u8[..., 0] * 0.299 + u8[..., 1] * 0.587 + u8[..., 2] * 0.114).astype(np.uint8)
    return _canny_numpy(gray, 60, 140)


def canny_band(gt):
    """GT gray Canny 60/140, dilated with a 5x5 ones kernel (radius 2px, one pass)."""
    e = canny_edges(gt).astype(np.uint8)
    if e.sum() == 0:
        return np.zeros(e.shape, bool)
    if _CV2 is not None:
        band = _CV2.dilate(e, np.ones((5, 5), np.uint8)) > 0
    else:
        p = np.pad(e, 2, mode="constant", constant_values=0)
        h, w = e.shape
        band = np.zeros_like(e, bool)
        for dy in range(5):
            for dx in range(5):
                band |= p[dy:dy + h, dx:dx + w] > 0
    return band


# --------------------------------------------------------------------------- data loading
@dataclass
class Case:
    name: str
    source: str
    f0: np.ndarray      # prev [H,W,3]
    f1: np.ndarray      # cur  [H,W,3]
    gt: np.ndarray      # [H,W,3]
    flow0: np.ndarray   # grid px [gh,gw,2]
    flow1: np.ndarray
    mask: np.ndarray    # grid, sigmoid
    res: np.ndarray     # grid, rgb


def _norm_mask(m):
    a = np.asarray(m)
    while a.ndim > 2:
        a = a[0]
    return a.astype(F32)


def load_legacy(tier, ev=None, rf=None):
    if ev is None:
        ev = np.load(LEGACY_EVAL)
    if rf is None:
        rf = np.load(str(LEGACY_REF).format(tier=tier))
    out = []
    for name in LEGACY_CASES:
        if name + "_gt" not in ev.files:
            continue
        if name + "_flow0" not in rf.files:
            continue
        out.append(Case(
            name=name, source="legacy",
            f0=np.asarray(ev[name + "_f0"], F32), f1=np.asarray(ev[name + "_f1"], F32),
            gt=np.asarray(ev[name + "_gt"], F32),
            flow0=np.moveaxis(np.asarray(rf[name + "_flow0"][0], F32), 0, -1),
            flow1=np.moveaxis(np.asarray(rf[name + "_flow1"][0], F32), 0, -1),
            mask=_norm_mask(rf[name + "_mask"]),
            res=np.moveaxis(np.asarray(rf[name + "_res"][0], F32), 0, -1)))
    return out


def load_new(tier, ev=None, rf=None):
    if not NEW_EVAL.exists():
        return []
    if ev is None:
        ev = np.load(NEW_EVAL)
    if rf is None:
        p = Path(str(NEW_REF).format(tier=tier))
        if not p.exists():
            return []
        rf = np.load(p)
    names = sorted({k[:-3] for k in ev.files if k.endswith("_f0")})
    out = []
    for name in names:
        if name + "_gt" not in ev.files or name + "_flow0" not in rf.files:
            continue
        out.append(Case(
            name=name, source="frayxel-eval",
            f0=np.asarray(ev[name + "_f0"], F32), f1=np.asarray(ev[name + "_f1"], F32),
            gt=np.asarray(ev[name + "_gt"], F32),
            flow0=np.moveaxis(np.asarray(rf[name + "_flow0"][0], F32), 0, -1),
            flow1=np.moveaxis(np.asarray(rf[name + "_flow1"][0], F32), 0, -1),
            mask=_norm_mask(rf[name + "_mask"]),
            res=np.moveaxis(np.asarray(rf[name + "_res"][0], F32), 0, -1)))
    return out


# ------------------------------------------------------------------ simulator (pad == 2)
@dataclass
class SimState:
    out: np.ndarray            # baseline output [H,W,3]
    mean: np.ndarray           # same-position temporal mean [H,W,3]
    w0: np.ndarray
    w1: np.ndarray
    early: np.ndarray
    mask: np.ndarray
    res: np.ndarray
    px: np.ndarray
    py: np.ndarray
    fl0: np.ndarray            # t-scaled full-res flows
    fl1: np.ndarray
    wdiff: np.ndarray          # per-pixel reliability features
    fb: np.ndarray             # bidirectional flow consistency error, px
    fb_fwd: np.ndarray
    fb_bwd: np.ndarray
    reproj: np.ndarray         # |cur(p+flow1) - prev(p)|
    flowmag: np.ndarray
    oob: np.ndarray
    conf: np.ndarray
    resmag: np.ndarray
    fdiff: np.ndarray
    feats_extra: dict = field(default_factory=dict)


def simulate(case: Case, t=0.5, fp16_storage=False) -> SimState:
    f0, f1 = case.f0, case.f1
    h, w = f0.shape[:2]
    gh, gw = case.flow0.shape[:2]
    flow0 = case.flow0 * np.array([w / gw, h / gh], F32)
    flow1 = case.flow1 * np.array([w / gw, h / gh], F32)
    flg = np.concatenate([flow0, flow1], -1).astype(F32)
    mrg = np.concatenate([case.mask[..., None], case.res], -1).astype(F32)
    if fp16_storage:  # runtime RGBA16F textures
        flg = flg.astype(np.float16).astype(F32)
        mrg = mrg.astype(np.float16).astype(F32)
    fl = upsample_grid(flg, w, h)
    mr = upsample_grid(mrg, w, h)
    tt = F32(min(max(float(t), 0.05), 0.95))
    fk = np.array([min(max(2.0 * float(tt), 0.0), 4.0),
                   min(max(2.0 * (1.0 - float(tt)), 0.0), 4.0)], F32)
    px = np.broadcast_to(np.arange(w, dtype=F32)[None, :], (h, w)).copy()
    py = np.broadcast_to(np.arange(h, dtype=F32)[:, None], (h, w)).copy()
    fl0 = fl[..., 0:2] * fk[0]
    fl1 = fl[..., 2:4] * fk[1]
    flowPx = np.maximum(np.sqrt((fl0 ** 2).sum(-1)), np.sqrt((fl1 ** 2).sum(-1))).astype(F32)
    diff = np.sqrt(((f1 - f0) ** 2).sum(-1)).astype(F32)
    early = (diff <= F32(0.003)) | (flowPx < F32(0.5))
    m = np.clip(mr[..., 0], 1e-6, 1.0 - 1e-6)
    lg = np.log(m / (1.0 - m)) + F32(math.log((1.0 - float(tt)) / float(tt)))
    m = (F32(1.0) / (F32(1.0) + np.exp(-lg))).astype(F32)
    w0 = bilinear(f0, px + fl0[..., 0], py + fl0[..., 1])
    w1 = bilinear(f1, px + fl1[..., 0], py + fl1[..., 1])
    base = m[..., None] * w0 + (1.0 - m[..., None]) * w1
    imgt = base + mr[..., 1:4]
    lo = np.minimum(w0, w1)
    hi = np.maximum(w0, w1)
    imgt = np.clip(np.clip(imgt, lo, hi), 0.0, 1.0)
    out = np.where(early[..., None], f1, imgt).astype(F32)
    mean = ((1.0 - float(tt)) * f0 + float(tt) * f1).astype(F32)

    # ---- reliability features (all evaluated on the t-scaled full-res fields) ----
    dw = w0 - w1
    wdiff = np.sqrt((dw ** 2).mean(-1)).astype(F32)
    pad4 = lambda a: np.concatenate([a, np.zeros((h, w, 1), F32)], -1)
    xa = px + fl0[..., 0]; ya = py + fl0[..., 1]
    xb = px + fl1[..., 0]; yb = py + fl1[..., 1]
    fl1at = bilinear(pad4(fl1), xa, ya)[..., :2]
    fl0at = bilinear(pad4(fl0), xb, yb)[..., :2]
    fb_fwd = np.sqrt(((fl0 + fl1at) ** 2).sum(-1)).astype(F32)
    fb_bwd = np.sqrt(((fl1 + fl0at) ** 2).sum(-1)).astype(F32)
    fb = np.maximum(fb_fwd, fb_bwd)
    cur_w = bilinear(f1, xb, yb)                       # cur(p + flow1)
    reproj = np.sqrt(((cur_w - f0) ** 2).sum(-1)).astype(F32)   # |cur(p+flow1) - prev(p)|
    flowmag = flowPx
    xx = px + fl0[..., 0]; yy = py + fl0[..., 1]
    oob0 = np.maximum(np.maximum(-xx, xx - (w - 1)), np.maximum(-yy, yy - (h - 1))).clip(0)
    xx = px + fl1[..., 0]; yy = py + fl1[..., 1]
    oob1 = np.maximum(np.maximum(-xx, xx - (w - 1)), np.maximum(-yy, yy - (h - 1))).clip(0)
    oob = np.maximum(oob0, oob1).astype(F32)
    conf = np.abs(m - 0.5).astype(F32)                 # mask confidence (0 = 50/50)
    resmag = np.abs(mr[..., 1:4]).max(-1).astype(F32)
    fdiff = diff
    return SimState(out=out, mean=mean, w0=w0, w1=w1, early=early, mask=m, res=mr[..., 1:4],
                    px=px, py=py, fl0=fl0, fl1=fl1, wdiff=wdiff, fb=fb, fb_fwd=fb_fwd,
                    fb_bwd=fb_bwd, reproj=reproj, flowmag=flowmag, oob=oob, conf=conf,
                    resmag=resmag, fdiff=fdiff)


# --------------------------------------------------------------------------- rules
def smoothstep(e0, e1, x):
    t = np.clip((x - e0) / (e1 - e0), 0.0, 1.0)
    return t * t * (3.0 - 2.0 * t)


def rule_weights(st: SimState, name: str):
    """Return (w, description) for a rule; w is 0 on A3-early pixels."""
    a = ~st.early
    if name == "baseline":
        return None, "pad==2 baseline, no mean candidate"
    if name == "early_mean":
        # WINNER (shipped): A3 small-flow early pixels take the same-position temporal
        # mean instead of cur; diff<=0.003 stays on cur.  w=1 exactly on that subset.
        gate = st.early & ~(st.fdiff <= 0.003)
        return gate.astype(F32), "w=1 on (flowPx<0.5 & diff>0.003) A3-early pixels -> mean (t=.5)"
    if name == "wdiff":
        return smoothstep(0.10, 0.30, st.wdiff) * a, "w=smoothstep(0.10,0.30, rms(w0-w1)) [RGB 0..1]"
    if name == "fb":
        return smoothstep(1.0, 4.0, st.fb) * a, "w=smoothstep(1.0,4.0, max fwd/bwd consistency err [px])"
    if name == "reproj":
        return smoothstep(0.15, 0.50, st.reproj) * a, "w=smoothstep(0.15,0.50, |cur(p+flow1)-prev(p)| [RGB])"
    if name == "oob":
        return smoothstep(0.0, 2.0, st.oob) * a, "w=smoothstep(0,2, max out-of-bounds distance [px])"
    if name == "maskconf":
        return smoothstep(0.45, 0.15, st.conf) * a, "w=smoothstep(0.45,0.15, |mask-0.5|) (low confidence -> mean)"
    if name == "resmag":
        return smoothstep(0.02, 0.06, st.resmag) * a, "w=smoothstep(0.02,0.06, max|res|)"
    if name == "union":
        w = np.maximum.reduce([smoothstep(0.10, 0.30, st.wdiff),
                               smoothstep(1.0, 4.0, st.fb),
                               smoothstep(0.15, 0.50, st.reproj),
                               smoothstep(0.0, 2.0, st.oob),
                               smoothstep(0.45, 0.15, st.conf)])
        return w * a, "w=max(wdiff, fb, reproj, oob, maskconf)"
    if name == "score8":
        # hand-written 8 -> 1 linear scorer + sigmoid, the closest thing to Frayxel's
        # 8->12->1 scorer without training. z-scored features, fixed hand weights.
        z = lambda v, m, s: np.clip((v - m) / s, -4.0, 4.0)
        s = (1.2 * z(st.wdiff, 0.045, 0.04) + 0.8 * z(st.fb, 0.40, 0.40)
             + 0.4 * z(st.oob, 0.05, 0.5) - 0.4 * z(st.reproj, 0.15, 0.12)
             + 0.3 * z(st.conf, 0.03, 0.05) + 0.4 * z(st.resmag, 0.008, 0.012)
             - 0.3 * z(st.flowmag, 5.0, 4.0) - 0.2 * z(st.fdiff, 0.18, 0.2) - 2.2)
        return (1.0 / (1.0 + np.exp(-s))) * a, "sigmoid(hand 8-feature linear score - 2.2)"
    if name == "global_a005":
        return np.full(st.early.shape, 0.005, F32) * a, "w=0.005 everywhere (global blend)"
    if name == "global_a010":
        return np.full(st.early.shape, 0.010, F32) * a, "w=0.010 everywhere (global blend)"
    if name == "global_a020":
        return np.full(st.early.shape, 0.020, F32) * a, "w=0.020 everywhere (global blend)"
    if name == "oracle_pick":
        return None, "ORACLE: per-pixel choose lower squared error of base/mean"
    if name == "oracle_alpha":
        return None, "ORACLE: per-pixel optimal alpha in [0,1]"
    raise KeyError(name)


RULES = ["baseline", "early_mean", "wdiff", "fb", "reproj", "oob", "maskconf", "resmag",
         "union", "score8", "global_a005", "global_a010", "global_a020", "oracle_pick",
         "oracle_alpha"]


def apply_rule(st: SimState, name: str, gt):
    if name in ("baseline",):
        return st.out
    if name == "oracle_pick":
        eb = ((st.out.astype(np.float64) - gt) ** 2).sum(-1)
        em = ((st.mean.astype(np.float64) - gt) ** 2).sum(-1)
        return np.where((em < eb)[..., None], st.mean, st.out).astype(F32)
    if name == "oracle_alpha":
        b = st.out.astype(np.float64); m = st.mean.astype(np.float64); g = gt.astype(np.float64)
        d = m - b
        den = (d * d).sum(-1)
        al = np.clip((((g - b) * d).sum(-1)) / np.maximum(den, 1e-12), 0.0, 1.0)
        return (b + al[..., None] * d).astype(F32)
    w, _ = rule_weights(st, name)
    return (st.out + w[..., None] * (st.mean - st.out)).astype(F32)


# --------------------------------------------------------------------------- metrics
def per_pixel_abs(pred, gt):
    return np.abs(pred.astype(np.float64) - gt.astype(np.float64)).mean(-1)


def metrics(pred, st: SimState, gt, wsobel, band):
    e = pred.astype(np.float64) - gt.astype(np.float64)
    e2 = e * e
    mse = float(e2.mean())
    whole = float("inf") if mse <= 0 else float(10.0 * math.log10(1.0 / mse))
    den = float(wsobel.astype(np.float64).sum())
    wmse = float((wsobel.astype(np.float64) * e2.mean(-1)).sum() / den) if den > 0 else float("nan")
    ew = float("inf") if wmse <= 0 else (float("nan") if not np.isfinite(wmse) else float(10.0 * math.log10(1.0 / wmse)))
    mae255 = float(np.abs(e)[band].mean() * 255.0) if band.any() else float("nan")
    return {"whole_psnr": whole, "edge_w_psnr": ew, "canny_mae255": mae255,
            "edge_pixels": int(band.sum())}


def pixel_delta(pred, base, gt):
    """improved / worsened / equal pixel counts (per-pixel RGB mean abs error)."""
    a = per_pixel_abs(pred, gt); b = per_pixel_abs(base, gt)
    return {"improved": int((a < b - 1e-12).sum()), "worsened": int((a > b + 1e-12).sum()),
            "equal": int((np.abs(a - b) <= 1e-12).sum()), "total": int(a.size),
            "improved_frac": float((a < b - 1e-12).mean()),
            "worsened_frac": float((a > b + 1e-12).mean())}


def _js(x):
    if isinstance(x, dict):
        return {str(k): _js(v) for k, v in x.items()}
    if isinstance(x, (list, tuple)):
        return [_js(v) for v in x]
    if isinstance(x, (np.floating, float)):
        v = float(x)
        return None if (math.isnan(v) or math.isinf(v)) else v
    if isinstance(x, (np.integer,)):
        return int(x)
    if isinstance(x, (np.bool_,)):
        return bool(x)
    return x


# --------------------------------------------------------------------------- main
def evaluate(cases, tier, outdir, save_maps=True, fp16=False):
    import time
    t0 = time.time()
    results = {"meta": {"tier": tier, "t": 0.5, "fp16_storage": bool(fp16),
                        "cases": [c.name for c in cases], "rules": RULES,
                        "canny": ("cv2" if _CV2 is not None else "numpy-fallback"),
                        "note": "numpy mirror of interp.frag pad==2; not a GPU capture"},
               "cases": {}, "aggregate": {}}
    for ci, case in enumerate(cases):
        gt = case.gt
        wsobel = sobel_weights(gt)
        band = canny_band(gt)
        st = simulate(case, 0.5, fp16_storage=fp16)
        case_res = {"rule": {}, "metrics": {}}
        print("[%s] %-18s active %.4f early %.4f canny_px %d" % (
            case.source, case.name, float((~st.early).mean()), float(st.early.mean()), int(band.sum())), flush=True)
        for rname in RULES:
            pred = apply_rule(st, rname, gt)
            m = metrics(pred, st, gt, wsobel, band)
            if rname == "baseline":
                base_m = m
                base_pred = pred
            else:
                m["d_whole"] = m["whole_psnr"] - base_m["whole_psnr"]
                m["d_edge"] = m["edge_w_psnr"] - base_m["edge_w_psnr"]
                m["d_canny_mae"] = m["canny_mae255"] - base_m["canny_mae255"]
                m.update(pixel_delta(pred, base_pred, gt))
            case_res["metrics"][rname] = m
            if rname == "baseline":
                wdesc = "pad==2 baseline"
            else:
                wdesc = rule_weights(st, rname)[1]
            case_res["rule"][rname] = wdesc
            if save_maps and rname in ("early_mean", "wdiff", "fb", "union", "score8"):
                # per-pixel improvement/worsening map: green=better, red=worse
                dd = per_pixel_abs(pred, gt) - per_pixel_abs(base_pred, gt)
                img = np.zeros(gt.shape, np.uint8)
                img[..., 1] = np.clip(-dd * 255.0 * 4.0, 0, 255).astype(np.uint8)
                img[..., 0] = np.clip(dd * 255.0 * 4.0, 0, 255).astype(np.uint8)
                _save_png(outdir / "maps" / ("%s__%s__delta.png" % (case.name, rname)), img)
        results["cases"][case.name] = case_res
        print("   baseline whole %.4f ew %.4f cannyMAE %.4f" % (
            base_m["whole_psnr"], base_m["edge_w_psnr"], base_m["canny_mae255"]), flush=True)
        for rname in ("wdiff", "fb", "reproj", "oob", "maskconf", "resmag", "union", "score8",
                      "oracle_pick", "oracle_alpha"):
            m = case_res["metrics"][rname]
            print("     %-11s dWhole %+7.4f dEW %+7.4f dCanny %+7.4f imp %+.3f wor %+.3f" % (
                rname, m["d_whole"], m["d_edge"], m["d_canny_mae"], m["improved_frac"], m["worsened_frac"]),
                flush=True)
    # aggregates
    names = [c.name for c in cases]
    agg = {}
    for rname in RULES:
        if rname == "baseline":
            agg[rname] = {
                "mean_whole_psnr": float(np.mean(
                    [results["cases"][n]["metrics"]["baseline"]["whole_psnr"] for n in names])),
                "mean_edge_w_psnr": float(np.mean(
                    [results["cases"][n]["metrics"]["baseline"]["edge_w_psnr"] for n in names])),
                "mean_canny_mae255": float(np.mean(
                    [results["cases"][n]["metrics"]["baseline"]["canny_mae255"] for n in names]))}
            continue
        d = [results["cases"][n]["metrics"][rname]["d_whole"] for n in names]
        de = [results["cases"][n]["metrics"][rname]["d_edge"] for n in names]
        dc = [results["cases"][n]["metrics"][rname]["d_canny_mae"] for n in names]
        imp = [results["cases"][n]["metrics"][rname].get("improved_frac", 0.0) for n in names]
        wor = [results["cases"][n]["metrics"][rname].get("worsened_frac", 0.0) for n in names]
        agg[rname] = {"mean_d_whole": float(np.mean(d)), "mean_d_edge": float(np.mean(de)),
                      "mean_d_canny_mae": float(np.mean(dc)),
                      "cases_whole_positive": int(sum(1 for v in d if rname != "baseline" and v > 0)),
                      "n_cases": len(names),
                      "mean_improved_frac": float(np.mean(imp)),
                      "mean_worsened_frac": float(np.mean(wor))}
        if rname == "baseline":
            agg[rname] = {"mean_whole_psnr": float(np.mean(
                [results["cases"][n]["metrics"]["baseline"]["whole_psnr"] for n in names])),
                "mean_edge_w_psnr": float(np.mean(
                    [results["cases"][n]["metrics"]["baseline"]["edge_w_psnr"] for n in names])),
                "mean_canny_mae255": float(np.mean(
                    [results["cases"][n]["metrics"]["baseline"]["canny_mae255"] for n in names]))}
    results["aggregate"] = agg
    results["meta"]["elapsed_s"] = round(time.time() - t0, 1)
    outdir.mkdir(parents=True, exist_ok=True)
    (outdir / "metrics.json").write_text(json.dumps(_js(results), ensure_ascii=False, indent=1), encoding="utf-8")
    print("wrote", outdir / "metrics.json")
    return results


def _save_png(path, arr_u8):
    try:
        from PIL import Image
        path.parent.mkdir(parents=True, exist_ok=True)
        Image.fromarray(arr_u8, "RGB").save(path)
    except Exception:
        pass


# --------------------------------------------------------------------------- sweeps
def sweep(cases, tier, outdir):
    """Per-feature single-threshold sweep (hand thresholds; NOT used to pick a winner
    per case for the headline tables -- this only shows the best achievable envelope)."""
    res = {}
    for case in cases:
        gt = case.gt; wso = sobel_weights(gt); band = canny_band(gt)
        st = simulate(case, 0.5)
        b = metrics(st.out, st, gt, wso, band)
        act = ~st.early
        rows = {}
        for fname in ("wdiff", "fb", "reproj", "oob", "conf", "resmag", "flowmag", "fdiff"):
            v = {"wdiff": st.wdiff, "fb": st.fb, "reproj": st.reproj, "oob": st.oob,
                 "conf": st.conf, "resmag": st.resmag, "flowmag": st.flowmag, "fdiff": st.fdiff}[fname]
            vals = v[act]
            best = None
            for q in (0.5, 0.7, 0.8, 0.9, 0.95, 0.98, 0.99, 0.995, 0.999):
                t1 = float(np.quantile(vals, q))
                t0 = float(np.quantile(vals, max(q - 0.10, 0.0)))
                if t1 <= t0:
                    continue
                w = smoothstep(t0, t1, v) * act
                pred = st.out + w[..., None] * (st.mean - st.out)
                m = metrics(pred, st, gt, wso, band)
                if best is None or m["whole_psnr"] > best["whole_psnr"]:
                    best = dict(q=q, lo=t0, hi=t1, whole_psnr=m["whole_psnr"],
                                edge_w_psnr=m["edge_w_psnr"],
                                d_whole=m["whole_psnr"] - b["whole_psnr"],
                                d_edge=m["edge_w_psnr"] - b["edge_w_psnr"])
            # hard gate at top quantiles
            hard = None
            for q in (0.95, 0.99, 0.999):
                thr = float(np.quantile(vals, q))
                sel = act & (v >= thr)
                pred = st.out.copy(); pred[sel] = st.mean[sel]
                m = metrics(pred, st, gt, wso, band)
                if hard is None or m["whole_psnr"] > hard["whole_psnr"]:
                    hard = dict(q=q, thr=thr, whole_psnr=m["whole_psnr"],
                                edge_w_psnr=m["edge_w_psnr"],
                                d_whole=m["whole_psnr"] - b["whole_psnr"],
                                d_edge=m["edge_w_psnr"] - b["edge_w_psnr"])
            rows[fname] = {"best_soft": best, "best_hard_top": hard}
        res[case.name] = rows
        print("[sweep]", case.name, flush=True)
    outdir.mkdir(parents=True, exist_ok=True)
    (outdir / ("sweeps_%s.json" % tier)).write_text(json.dumps(_js(res), ensure_ascii=False, indent=1), encoding="utf-8")
    return res


def validate_legacy(tier):
    """Baseline must match the published psnr.json (whole + edge_weighted, shader variant)."""
    try:
        pub = json.loads(LEGACY_PSNR.read_text(encoding="utf-8"))
        exp = pub["tiers"][tier]["cases"]
    except Exception as e:
        print("skip psnr.json validation:", e)
        return None
    cases = {c.name: c for c in load_legacy(tier)}
    out = {}
    for n, c in cases.items():
        st = simulate(c, 0.5); wso = sobel_weights(c.gt)
        m = metrics(st.out, st, c.gt, wso, np.ones(c.gt.shape[:2], bool))
        out[n] = {"whole": round(m["whole_psnr"], 3), "edge": round(m["edge_w_psnr"], 3),
                  "published": exp[n]["shader"], "match": (
                      abs(m["whole_psnr"] - exp[n]["shader"]["whole"]) < 0.002 and
                      abs(m["edge_w_psnr"] - exp[n]["shader"]["edge_weighted"]) < 0.002)}
    print("baseline vs published psnr.json:", json.dumps(out))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tier", default="176x96")
    ap.add_argument("--sets", default="legacy,frayxel", help="comma list: legacy,frayxel")
    ap.add_argument("--out", default=str(OUT_DEFAULT))
    ap.add_argument("--no-maps", action="store_true")
    ap.add_argument("--fp16-storage", action="store_true", help="quantise grid textures to fp16 (runtime RGBA16F)")
    ap.add_argument("--sweep", action="store_true", help="also run the per-feature threshold sweep")
    ap.add_argument("--validate", action="store_true", help="validate baseline against qres psnr.json")
    ap.add_argument("--quick", action="store_true", help="only legacy 3 cases, no sweeps")
    args = ap.parse_args(argv)
    outdir = Path(args.out)
    if args.validate:
        validate_legacy(args.tier)
    sets = [s.strip() for s in args.sets.split(",") if s.strip()]
    if args.quick:
        sets = ["legacy"]
    cases = []
    if "legacy" in sets:
        cases += load_legacy(args.tier)
    if "frayxel" in sets:
        cases += load_new(args.tier)
    if not cases:
        print("no cases found")
        return 1
    print("tier", args.tier, "cases", [c.name for c in cases])
    results = evaluate(cases, args.tier, outdir, save_maps=not args.no_maps,
                       fp16=args.fp16_storage)
    if args.sweep:
        sweep(cases, args.tier, outdir)
    print("\n== aggregate (mean over cases; d vs baseline) ==")
    for k, v in results["aggregate"].items():
        if k == "baseline":
            print("  baseline whole %.3f  ew %.3f  cannyMAE %.3f (0..255)" % (
                v["mean_whole_psnr"], v["mean_edge_w_psnr"], v["mean_canny_mae255"]))
        else:
            print("  %-11s dWhole %+.4f dEW %+.4f dCanny %+.4f  cases+ %d/%d  imp %.3f wor %.3f" % (
                k, v["mean_d_whole"], v["mean_d_edge"], v["mean_d_canny_mae"],
                v["cases_whole_positive"], v["n_cases"], v["mean_improved_frac"], v["mean_worsened_frac"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
