# Vela 0.28 Instant（zerolag）→ 独立 RIFE-NPU 版实验（2026-12-20，vela-instant）

> **同日后继修复**：见 `VELA_INSTANT_FIX.md` —— t>1 外推改为 Vela SymLin 流（+ t 步长 D/T̄），
> 新 exe `434E5B15…31B4`。本文 §2.3 的「简化外推」是改前状态。

对象：`xmx-framegen-gpu\` 独立副本（`XMX_FG_BACKEND=rife_npu`，128×256 NPU_TURBO）。
**main / installed 未动**：`xmx-framegen\xmx_framegen.exe` 与 `%LOCALAPPDATA%\xmx-framegen\xmx_framegen.exe`
仍 `89A3292387577F13…4D4E36`。只停了 12:39 起的用户 `xmx_framegen` 22520（没动 ZZZ 1768），
已重建/测试完并恢复：config 与备份逐字节相同（`56957239…`，fg=0 lag=1 auto=1 无 window）、
无 xmx/xmx_fakegame 进程、无 `tmp\gpu-bench.lock`。

**新 exe**：`xmx-framegen-gpu\xmx_framegen.exe` = `release\xmx_framegen.exe`，1,531.8 KB，
SHA-256 **`AA5A82B7A00C32994FFB6731242C2678B117D4780D4C6D4FC4B32CDF6CD4FF47`**。
改前 exe `90D38225…4B5A` 在 `backup-instant\` 留底。`--cadence-selftest` / `--lowfps-selftest`
最终二进制重跑 PASS（`cadence_selftest.txt` / `lowfps_selftest.txt`，13:00:31/34）。

---

## TL;DR

1. **关键突破：找到 Vela 0.28.0 的对应源码**（GitHub tag `v0.28.0` 的
   `npu-layer/npufg/vela_mlfifg_layer.cpp`，586,435 B；已下到 `tmp\vela_mlfifg_layer_v0.28.0.cpp`）。
   上一轮只看 `latMode` 的直接 xref 所以没看见外推；源码里 `latMode==1` 是先变成
   `job.zeroLag` 布尔（结构体字段），再在生成循环里用。**Instant 确实要 t>1 外推。**
2. **Vela Instant 语义（源码+二进制一致的结论）**：
   - 真实帧 **在 NPU/warp 之前**就入 `outQ`（`isReal, hasWarp=false, zeroLagReal=true, subIdx=0`，
     `waitSem=semReal[p]`）。`wantSigReal=(!kickNext)||latMode==1` ⇒ pack CB 在 zerolag 下才多
     signal semReal；pack 一提交，真实帧就能被 outThread present。
   - `zeroLagReal` 把 present 目标定为 **now** 且**跳过所有 SW pacer sleep / present-timing 目标**，
     `fgHold` 计 0 ⇒ **不等 NPU、不等下一帧、不 hold 到 T/2**。
   - NPU 之后生成的帧：`effT = min(1.85, 1+tTab[k])`（2x=.5→**1.5**；3x→1.333/1.667；
     4x→1.25/1.5/1.75），`subIdx = k+1` ⇒ **排在刚放的真实帧之后**。显示序列
     `R(N) → E(N,t=1.5) → R(N+1) → E(N+1) → …`。用的是**当前对 (prev,cur) 向前外推**，
     不是等下一对帧做插值。
   - 0.27.4 的「generated frames are not skipped unnecessarily」在源码里：NPU 跑完若
     `nextRealReady`（下一真帧的 pack fence 已经 signaled）或 cut → `canWarp=false`，跳过该外推帧。
   - microlag(0)/buffered(2) 不设 `job.zeroLag`：它们照旧 **生成帧先、真实帧最后**
     （`subIdx=genSent`, line 3211），t<1 + 正常 pacer；三档的 targetCushion 源码也对上了上一轮
     二进制公式：zerolag `clamp(0.04*ema+1.1*jitter+bump,1.0,2.5)`、microlag `[1.4,3.4]`、
     buffered `[2.5,5.5]`（v0.28 源码 7001–7005）。
3. **已落到独立版（默认零变化，仅新 preset）**：
   - `XMX_LAT_PRESET=instant` → lag=1 + `XMX_NPU_DEPTH` 默认 1 + `XMX_INSTANT=1`。
   - renderer：在 StartNpuPair 之前录**真帧**CB（use_flow=0,t=1）；CB1 先入队后立刻提交真帧 present
     （不等 fence）；Finish 等 CB1/infer/CB2 后只生成 **frames−1 张外推帧**
     `t=1+t_base+(i+1)*t_step`（≤1.85），用独立的 `cmd_present_ext_`/fence/pending；按
     real → extrap → 下一对 real 的 FIFO 顺序 present（不 defer）。
   - `shaders\interp.frag` 的 rife 分支新增 `pc.t>1.01` 外推路径（Vela 0.28 warp 的
     isExtrap 语义：`warpedBs=ml1`、只取 cur 的 flow-warp），避开 `log((1−t)/t)` 在 t>1 的 NaN。
   - 新指标 `[lat-instant]` = **源帧时间戳 → 真帧 present 提交（NPU 前）**。
4. **实测（DDA 假窗口 60→120，最后 4 个 2s 窗）**：同轮 zero control `[lat]` **22.75 ms**；
    同代码 instant 3 轮共 12 个窗 **`[lat-instant]` 中位 14.29 ms**（11.47–15.97）→ **−8.45 ms**
    （相对 zero 的 `[lat]`）。旧口径 `[lat]` 21.91（因为它在 RenderPair 返回后才量，还是
    ~22，别拿它当 Instant 的收益）；out 120、drain 0/0。**代价/风险**：提交间隔代理
    `[pace]` p90 12.7–13.2 ms（zero 同轮 9.04），>12ms 间隔 36–60/240（zero 7）——我们的 FIFO
    提交没有 Vela 那套 vblank 对齐 pacer，节奏抖；**外推画质没做 14-case 评测**，只截图 sanity。

---

## 1. 证据：源码（tag v0.28.0）+ 二进制

### 1.1 源码来源与行号（`tmp\vela_mlfifg_layer_v0.28.0.cpp`）

GitHub：`https://raw.githubusercontent.com/zrprod9-cmyk/vela/v0.28.0/npu-layer/npufg/vela_mlfifg_layer.cpp`
（tag `v0.28.0` 即 0.28 release；main 现在是 0.32 的 1,079,042 B，行号会变，**以 v0.28.0 为准**）。
另下了同 tag 的 `npu-layer/npufg/shaders/warp_mlfi.comp`（68,902 B，
`tmp\vela_v028_warp_mlfi.comp`）。

| 要点（v0.28.0 源码行） | 内容 |
|---|---|
| 451 | `fgLatencyMode` 注释：`0 = microlag (~8ms default), 1 = zerolag (0ms extrap), 2 = buffered (classic 1F)` |
| 8533 | `wantSigReal = (!kickNext) || (s->fgLatencyMode == 1)` → **只有 zerolag 额外 signal semReal** |
| 8582 | `job.zeroLag = (s->fgLatencyMode == 1);`（0.28 无 crtBeam；0.32 才 `&& !crtBeamEnabled`） |
| 2421–2459 | **Zero-Lag: stream untouched Real(N) immediately BEFORE running NPU/Warp extrapolation**：先 push `SubOutJob{isReal=true, hasWarp=false, zeroLagReal=true, subIdx=0, waitSem=semReal[p]}`；再 `notify_all`；`realAlreadySent=true` |
| 2481→2496–2510 | 之后才 `runMlfiPipeline`；跑完若 `isCut || nextRealReady`（读 `presQ[head].parity` 的 `fencePack` 已 signaled）→ `canWarp=false`（**跳过生成**） |
| 2875 | `effT = job.zeroLag ? min(1.85f, 1.0f + tTab[k]) : tTab[k]`；`k=0` 2x 的 tTab[0]=0.5 ⇒ **1.5** |
| 3150–3154 | `sj.subIdx = job.zeroLag ? (k+1) : k; sj.zeroLagGen = job.zeroLag;` → 生成帧排在 real(0) 之后 |
| 3211 | 非 zeroLag 的 real：`rj.subIdx = genSent` → 生成帧先、真帧最后（microlag/buffered 的次序） |
| 3681–3686 | `if (job.zeroLagReal \|\| reflexSpikeFlush) { targetVbNs = nowNs; nextSlotTargetNs = nowNs; }`；`needSwPace = !job.zeroLagReal && ...` |
| 3695/3704/3711 | zeroLagGen 时 `wakePred` 含 `s->subOutCnt>0`（下一张 gen 入队就提前唤醒 pacer） |
| 3757 | `if (!hardDrain && !job.zeroLagReal)` 才给 present-timing target → zeroLagReal 不设目标 |
| 3867 | `fgH = job.zeroLagReal ? 0.0 : max(0, presDoneMs - gpuDoneMs)` → zeroLagReal 的 fgHold=0 |
| 2361–2364 | zeroLag 且 `!lastIsReal` → 改 nWarp、强制 `lastIsReal=true`（3x/4x/分数节拍行为） |
| 6995–7005 | targetCushion：zerolag `clamp(0.04*ema+1.1*cpuJitterEma+bump,1.0,2.5)`；microlag `0.05/1.25/[1.4,3.4]`；buffered `0.08/1.5/[2.5,5.5]`（对上上一轮二进制 `0x2540=X=cpuJitterEma`） |

Vela 0.28 warp shader（`warp_mlfi.comp`）的外推实现（也是我们 shader 的参照）：
- 134: `bool isExtrap = is3x && (pc.t > 1.01);` 159–162: `t=1.0; tBlend=0.88;` 64–73
  `computeFlowOffsets`: `v=fl.zw−fl.xy; fl0=−tF*v; fl1=(1−tF)*v;`
- 881–889: isExtrap 时 `warpedBs = ml1; w0s=w1s=0; wW=1.0;` ⇒ **输出 = 用 flow 外推的 cur**
  （t=1.5 时 cur 采样偏移 = `(1−1.5)·v`，对称线性流；不是 mask 混合）。
- 199: `clamp(pc.t, 0.0, 1.85)`（1.85 cap 在 shader 也有）。
- `is3xSpec` 在层里定义：`((!flowNativeT)&&fabs(tFrac−0.5)>0.01)||tFrac>1.01`（line 2801）⇒ 2x 的 effT=1.5
  也走 is3x/isExtrap 路径。

### 1.2 二进制对应（`libVkLayer_VELA_npufg.so` 0.28；地址同上一轮）

- 上一轮列出的 `latMode` 直读点仍在（state+0x14c；0x2955c、0x2be50、0x2c4ec、0x2c86c、0x2c938、
  0x2f530、0x33424、0x334ec、0x39ce4、0x3a344、0x3a3f8、0x3bed0…）。
- **0x39ce4**：`ldr w0,[x27,#0x14c]; cmp w0,#1; cset w0,eq; str w0,[sp,#0xd0]` → 把
  `latMode==1` 变成布尔存进 job/状态块；这正是源码 8582 `job.zeroLag=(fgLatencyMode==1)` 的形态。
  「没有 latMode→t 直读」的旧结论是因为 t 数学读的是**派生 job 字段**。
- 0x2f530：`cmp w1,#2; cset w1,ne; bl 0x7670`（0x7670 把 boolean 写进三个对象并
  `[x19+0xb34]=w1`）；0x334ec / 0x3a3f8 也是 `latMode!=2 → 0x7670` 的同步。即 latMode 非 buffered
  时跨 present-sync 对象传的 flag，对应 0.28 源码 6479/8700/9622 的
  `applyFgNpuHiprio(..., fgLatencyMode != 2)` 同型开关。
- 0x2955c 一组分支在 `w20==2` 状态里 `latMode==1 → 0x29708`，绕过 `0x2956c` 的普通条件
  （w3/w4/w0 是送进 `[x24+0xb40..43]` 的调度 flag）——即生成/呈现调度层按 zerolag 改道的入口。
- **1.85f 在二进制里也有**：`.rodata` 里嵌的 SPIR-V 字节串 3 处有 float 1.85（文件偏移
  0x9ef28 / 0xb7720 / 0xd7ab8；即 warp shader 的 clamp 上界）。不是 host 常量表，
  所以按 host float 表搜不到它。
- 0x3bed0（latMode==1→0x3d310）之后的路径读 `[x8+0xb44]`（该 flag 在 0x3e3d0 由一段
  >54.0ms 的计时比较写成），与 0.27.4「不要无谓 skip 生成帧」的 gate 一致（未逐指令把每个变量
  一一对名，源码行号是更硬的证据）。

**结论（回答任务 1 的每一问）**：真帧在 NPU 前入队、由 semReal 立刻可放；生成帧是 NPU 之后的
**t>1 外推**、排在真帧后（2x：R→E(1.5)→R→E…）；**不等下一帧/下一对**（用当前对 (prev,cur) 外推）；
**跳过 1F hold / T/2 hold / SW pacer sleep**；microlag/buffered 没有 `job.zeroLag`（仍 synth 先、real 后，
t<1，pacer cushion 更大；buffered 最大）。

---

## 2. 独立版实现（`VELA_INSTANT.diff`，4 文件，+275/−34）

### 2.1 开关
- `XMX_LAT_PRESET=instant`（新）：main 里设 `g_lag=1`、`XMX_NPU_DEPTH` 缺省 1、`XMX_INSTANT=1`。
  原来的 `zero/zerolag/0` 不再映射 instant（仍 lag1+d1、旧顺序；上一轮数值不变）。`fast`/`buffered` 未动。
- renderer Init 读 `XMX_INSTANT`（`EnvFlag`）。必须 `ifnet_active_ && ifnet_rife_ && ifnet_npu_ &&
  present_worker_on_`，否则打一行 `[instant] … → 关闭` 并回普通路径（**不改默认**）。
  显式 `XMX_NPU_DEPTH` 仍优先（若给了 depth>1，instant 的 Start/Finish 会按原 depth 规则，
  本实验只用 depth=1）。

### 2.2 时序（关键，避免倒序）
`RenderPairNpuAsync`（每对, lag=1, depth=1）：
1) `WaitPresentSlot(slot)`（等该槽上一轮 real+ext 两个 present 都回收，10 槽轮转下基本 0 等待）。
2) instant：立即 `AcquireSwapImagesRange(slot,0,1,&ridx)` 拿图并 `RecordInstantRealCommand`
   录 **真帧 CB**（use_flow=0, t=1 → interp 的 `cur` 直出分支）。
3) `StartNpuPair` 先提交 CB1（npuin+prevcopy；**fence 不等待**）→ 立刻把真帧 CB 提交到 `queue_`
   （wait sem_acquire[slot][0]，signal sem_render[slot][0]）→ `MarkPresentPending` →
   `PresentSwapImages(1 张)` 入 worker；记 `[lat-instant]`（此刻 − src_ts）。
   注：最初版把真帧 CB 放在 CB1 **之前**，CB1wait≈3.1ms；改成 CB1 先入 queue 后真帧提交，
   CB1wait 降到 ~2.1–3.0，真帧仍在 NPU **infer** 之前提交/入队（Vela 的“Real(N) before NPU/warp”）。
4) 立刻 `FinishOneNpuPair`：wait CB1→FlowInferBegin→FlowInferEnd→CB2。  
   **instant 时 `P.instant` 使 Finish 只做 `pcount=frames−1` 张**：用独立的
   `cmd_present_ext_[slot]` + `present_fence_ext_[slot]` + `present_pending_ext_[slot]` +
   `present_worker_done_ext_[slot]`；acquire 用 `sem_acquire_[slot][1..]`、signal 用
   `sem_render_[slot][1..]`（index 0 已被真帧用掉；资源全新增，原路径为零变化）。
   `RecordInstantExtCommands` 画 `frames−1` 张：
   `t[i] = min(1.85, 1 + t_base + (i+1)*t_step)`（2x 60→120：≈1.5，实测该轮 step=0.528 → 1.528）。
   `PresentSwapImages(..., ext=true)` → worker 的 `PresentJob.ext=true` 只置 ext 的 done 位。
5) **不 defer**（`npu_defer_present_` 只管普通路径）：ext 提交立即可 present。
   FIFO 顺序（同一 queue_ 的 CB + 同一 worker 队列）：**真帧 → 外推 → 下一对真帧 → 外推…**
   （不会把 t=1.5 的帧放到 t=1 真帧前面；没有 t<1 倒序）。
6) `TryRetirePresent`/`WaitPresentSlot` 现在同时认 real+ext 两个 pending fence/done；两者都完成
   才复位。`ResetRuntimeState`/`Shutdown` 清/销毁新增 fence/flags。`PresentJob/Enqueue/PresentSwapImages`
   加 `ext=false` 默认参数，不改旧调用语义。

### 2.3 shader 外推（`interp.frag`，pad==2 且 `pc.rife!=0`）
在原有 `tt=clamp(...,.05,.95)` 前加：
```glsl
if (pc.t > 1.01) {
  float te = clamp(pc.t, 1.0, 1.85);
  float fy = clamp((1.0 - te) * 2.0, -2.0, 0.0);   // t=1.5 → −1.0×flow1（=Vela 的 (1−t)v）
  vec3 we = texture(uCur, (gl_FragCoord.xy + fl.zw * fy) * vec2(pc.inv_width, pc.inv_height)).rgb;
  outColor = vec4(clamp(we, 0.0, 1.0), 1.0);
  return;
}
```
这是 Vela 0.28 isExtrap 的简化（只取 cur 的 flow-warp，不混 prev；未搬它的 tBlend=.88 / 锐化 /
ghost 抑制 / 3x 专用路径）。它**不再进入** `log((1−t)/t)`（旧代码 t>1 是 NaN）与
`clamp(tt,0.05,0.95)`（旧代码会把 1.5 截成 .95）。t<1 的所有原有分支一字未动。

### 2.4 新指标
`Renderer::take_instant_real_stats`：在真帧 CB 成功入队时记
`(NowSeconds()*1e7 − src_ts)/1e4 ms`；main 每 2s 打
`[lat-instant] 真帧 present 提交（NPU 前）源帧→提交 平均 X ms / 最大 Y ms (n=N)`。
**它只是提交时刻，不含 scanout/compositor**；和旧 `[lat]`（也在提交返回后量，DDA src_ts 是
LastPresentTime）同口径可比，但不是显示延迟。

辅助/调试：`tools\instant_summary.py`（把 raw log 的窗级 [lat]/[lat-instant]/[pace]/[npu-async]
汇总到 `VELA_INSTANT_data.json`）；`tools\instant_diag.py`、`tools\instant_shot.py`（截图 sanity）。
`XMX_INSTANT_DBG=1` 有逐段 debug 行（默认关）。`[instant] 外推帧 N 张：t[0]=…` 只打一次。

---

## 3. 实测（DDA 假窗口 1920×1080 60fps，rife_npu，XMX_LAT_PRESET=…）

方法同上一轮：`tools\vela_lat_live.py`（fg=1 config+ auto=0 window="XMX Fake Game Live"，
`XMX_FOCUS_PAUSE=0`，DDA 回退），每轮取最后 4 个 2s 窗；下表除 out 外均为 4 窗中位。
out 是工具 summary 的 out_fps 中位（`[main] 渲染` 的 lowfps_win_frames/2s）。

| tag | 设置 | out fps | `[lat]` 旧口径 ms | **`[lat-instant]` ms** | CB1wait ms | gap ms | `[pace]` p90 | >12ms /240 | <4ms | drain |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| zero_ctl_r2 | zero (lag1,d1)，同轮 control | 120.0 | **22.75** | – | 0.95 | 7.26 | 9.04 | 7 | 5 | 0 |
| inst_r2 | instant（**旧提交序**，仅参考） | 120.0 | 21.88 | 13.98 | 3.12 | 6.55 | 13.11 | 54 | 23 | 0 |
| inst_r3 | instant（CB1 先入队后提交真帧） | 119.75 | 22.31 | 15.03 | 2.17 | 7.11 | 12.78 | 36 | 9 | 0 |
| inst_r4 | instant（20s） | 119.5 | 22.00 | 14.63 | 2.08 | 6.74 | 12.74 | 42.5 | 3 | 0 |
| inst_r5 | instant（最终 exe，9s；t[0]=1.528） | 120.0 | 20.41 | 12.70 | 3.01 | 5.56 | 13.20 | 59.5 | 16 | 0 |
| buffered_ctl_r2 | buffered (lag2,d2) 回归 | 120.0 | 55.64 | – | – | 7.37 | 8.60 | 0 | 0 | 0 |

- **instant 最终代码（r3–r5，12 个窗）**：`[lat-instant]` 中位 **14.29**（11.47–15.97）；
  `[lat]` 中位 **21.91**（18.48–24.34）；zero 同轮 `[lat]` **22.745**。
  → **真帧提交提前 8.45 ms（−37%）**（用同一个“源帧时间戳→提交”口径对比 zero 的 `[lat]`；
  instant 的旧 `[lat]` 只低 ~0.8ms，不能表现收益）。
- out **120**、drain **0/0**、无 stall/backoff/guard 额外触发；`[lat-instant]` n=120–121/窗。
  `grab gap` 5.6–7.1ms（DDA 固有）；`[npu-async] epoch` 6.6–7.8ms（zero 9.86）。
- **节奏代价**：`[pace]` 提交调用间隔 p90 12.74–13.20（zero 9.04），>12ms 36–60/240（zero 7），
  且 <4ms 小间隔也变多（3–23/窗）。这是 present worker **调用起始时刻**的间隔代理，不是 scanout
  实测；它说明我们只是把 real/ext 两个 present 按 FIFO 丢进去，**没有 Vela 的 vblank 对齐 pacer**
  （0.28 里 zeroLagGen 的入队唤醒 + targetVb 逻辑没搬）。显示节奏是否可接受要 WGC 真游戏/相机拍。
- `buffered_ctl_r2` 55.64ms（上轮 52.4 同量级；环境漂移）；out 120 drain 0 ⇒ 非 instant 路径无回归。
- 截图 sanity：`instant_shot.png`（1920×1080，instant 运行中）画面正常（fakegame 色块/文字无黑屏、
  无整屏垃圾）。**没有做 14-case 画质评测 / 无 GT 对比**，外推画质未知（见 §4）。
- 限制：仅 DDA 假窗口（本机从 workspace 起 WGC 恒 0x80070005），没有测 WGC 真游戏；每轮 1 次
  （inst r3/r4/r5 三次重复），非随机化；t[0] 随源间隔 EMA（1.5~1.53）；旧 [lat] 还含 DDA gap
  ~6ms；无 scanout 计时。

---

## 4. 没做 / 风险

- **外推画质未评审**：t>1 只做了 Vela 0.28 的简化版（cur flow-warp），没有 Vela 的
  `tBlend=.88`、sharpWeight、ghost 抑制、OOB/occ、3x `advectFlow` 等。RGB 边缘伪影/几何拉伸
  未知。上一轮「需改 shader+画质评测」的担忧仍成立；本轮只算“机制可行性已验”。
- **没搬**：`nextRealReady/isCut` 的 skip gate（我们的同步循环里 Finish 时下一真帧还没到，基本
  用不上；真 WGC 并发下可加）；`zeroLag` 的 quality 档/参数联动（0.28 line 5398/5401/5437）；
  Vela 的 3x/4x zeroLag 细节（我们按同一公式给出 1.333/1.667 等，未 benchmark）；
  `zeroLagGen` 的 outThread pacer 细活（wakePred、targetVb 累计）。→ 所以 [pace] 抖。
- 仅 rife 后端（`interp.frag` 的 rife 分支才有 t>1 路径）；IFRNet/块匹配路径未加外推，
  renderer 会在不是 rife 时自动关 instant。
- `[lat-instant]` 是“源帧 ts → 真帧 CB queue submit 成功”，不含 worker 实际 vkQueuePresentKHR
  的阻塞/scanout；只能作为相对指标。

---

## 5. 产物 / 哈希 / 收尾

- `VELA_INSTANT.md`（本文）、`VELA_INSTANT.diff`（4 文件：main.cpp / vk_renderer.cpp /
  vk_renderer.h / shaders\interp.frag；`54E53E33…`）、`VELA_INSTANT_data.json`。
- 新 exe `xmx_framegen.exe` = `release\xmx_framegen.exe` = **`AA5A82B7…D4FF47`**；
  源 hash：main `C6F8AD33…`、vk_renderer.cpp `D9DBDA40…`、vk_renderer.h `4C0CC160…`、
  interp.frag `7D287A5F…`。
- 备份 `backup-instant\`：改前 main.cpp/vk_renderer.cpp/vk_renderer.h/interp.frag/config.ini/
  xmx_framegen.exe（`90D38225…`）。
- raw：`live_exp_vela\{inst_r2,inst_r3,inst_r4,inst_r5,zero_ctl_r2,buffered_ctl_r2}_dda_1_rife_npu.raw.log`
  + `.fakegame.out` + `vela_live_*.json`；`instant_shot.png`；`tools\instant_summary.py`、
  `instant_diag.py`、`instant_shot.py`。
- selftest：`cadence_selftest.txt` / `lowfps_selftest.txt` 最终二进制重跑 PASS（13:00）。
- **收尾状态**：config.ini 已从 `backup-instant\config.ini` 还原（SHA 与备份同为
  `56957239…`；fg=0，lag=1，auto=1，无 window 行——接手时原样）；无 xmx/xmx_fakegame 进程
  （只有 ZZZ 1768 在）；无 gpu-bench.lock；main/installed exe 仍 `89A32923…` 未动。
- 复现：
```
cd xmx-framegen-gpu
$env:XMX_FG_BACKEND='rife_npu'; $env:XMX_LAT_PRESET='instant'
.\xmx_framegen.exe            # 需先让 config fg=1（测试时临时改，完事还原）
```
  等价：`XMX_LAT_PRESET=zero`（lag1+d1 旧顺序）、`fast`（lag1+d2）、`buffered`（lag2+d2）。
  Instant 要求 `XMX_FG_BACKEND=rife_npu|rife_gpu` 且 present worker 开。
