# QRES_NEXT — 更高 NPU 流场档探索（中途收尾，未集成）

时间：2026-12-19 00:38 → 00:43（Asia/Shanghai）。
**中途接到 lead 的方向变更**（用户改口「往降低延迟和提升流畅度走」）：停止推更高流场档，未做集成/未改默认。
本次只写了 `xmx-framegen-qres/`（新脚本、新 5 档 ONNX/refs/IR、新报告/JSON）和 `tmp/qres_next_*` 日志；
**没有创建 `xmx-framegen-qnext/`**，没有改 `xmx-framegen/`（main）和 installed；installed 仍是
q224 exe `B9FA39DC…EFE`（1,453,144 B）、config 206 B、pid 27552 在跑，`tmp/gpu-bench.lock` 已释放。

## 0. 结论（先看这里）

- **没有可宣布的赢家**：NPU 计时一轮都没拿到（见 §2 事故），无法按「中位 ≤10–12 ms + 边缘 ≥+0.3–0.5 dB」判定。
- **448×256 不能上 NPU**：placement 查询 1061/1061 节点全 NPU，但 `compile_model(xml,"NPU")`
  直接失败（`FeasibleAllocation Pass failed : Scheduler failure, cannot schedule anything and there is no
  buffer to spill`），未产生可运行 executable、无 out4 dump、无耗时。
- **256×144 / 288×160 / 336×192 / 384×208 这 4 档在 NPU 上编译成功**（dev=NPU，out4 已 dump），
  但**没有计时**。PSNR（fp32 refs，3-case 等权，vs 224×128）：
  **边缘加权 +1.38 / +2.17 / +5.43 / +6.04 dB**，整幅 +1.54 / +2.86 / +6.02 / +6.58 dB。
  - `288×160` 的 `cross53` 单例边缘加权反而**低于 224**（21.053 vs 21.230，−0.177 dB；shader 变体 −0.163）。
  - `336×192` 的 cross53 ref 只 +0.745 dB，shader 变体 −0.125；均值大涨主要来自 roll42/roll85。
  - 想看 cross53 改善，只有 `384×208` 在同量级（+2.20 ref / +0.96 shader），但**延迟完全没测**。
- **建议：保持 224×128 默认（现状），本批不选任何新高档**。按新方向（延迟/流畅度）更不应在无计时的情况下
  把 256/288/336/384 塞进默认；448 已证明不可编译。若后续仍想做「画质档」，可先给已编译成功的 4 档补测延迟。

## 1. 产物 / 全量放置（导出、转换、fp32 refs）

5 个新档都是 W/H 为 16 的倍数且 `out_grid == in_grid`（没有 168×96 那种 in/out 不一致）：
256×144、288×160、336×192、384×208、448×256。ONNX 均由同一 `IFRNetOut4(embt_const=0.5)` 导出，
IR fp16 约 10.5 MB/档；`query_model(model,"NPU")` 都是 **1061 / 1061 节点 NPU（100%）**。

| tier | ONNX/IR | refs | placement | NPU compile（本轮） | NPU median/max |
|---|---|---|---:|---:|---:|
| 224×128（基线） | 原有 | 原有 | 1061 NPU | 4.51 s 成功（out4 dump） | — 未测 |
| 256×144 | 新 | 新 | 1061 NPU | 4.33 s 成功（out4 dump） | — 未测 |
| 288×160 | 新 | 新 | 1061 NPU | 4.34 s 成功（out4 dump） | — 未测 |
| 336×192 | 新 | 新 | 1061 NPU | 4.66 s 成功（out4 dump） | — 未测 |
| 384×208 | 新 | 新 | 1061 NPU | 4.97 s 成功（out4 dump） | — 未测 |
| 448×256 | 新 | 新 | 1061 NPU | **失败（FeasibleAllocation）** | — 不可用 |

- `compile_s` 只是这轮尝试里的编译墙钟（同一个 lock 窗口内），**不是推理延迟**。
- 新 IR：`weights/npu/ifrnet_out4_{256x144,288x160,336x192,384x208,448x256}.{xml,bin}`；
  新 ONNX：`build/npu-res/models/ifrnet_out4_<tag>.onnx`；新 refs：`build/npu-res/refs/<tag>_ref.npz`。
- 已有 4 档（112×64 / 168×96 / 176×96 / 224×128）的 ONNX/refs/IR 未被改写；
  `bench.json`（23:58）、`psnr.json`（23:58）、`psnr_npu.json`（23:59）、`out/` 时间戳未变。
  `ir_meta.json` 只**追加**了 5 个新档（原 4 档键保留）。

## 2. 延迟测量：尝试了一轮，但在编译阶段中止，无任何计时样本

`npu_bench_next.py` 的设计是：一次持锁 → 编译全部 tier → 各档 out4 dump → 3 轮交错计时（每轮每档 20 次）。
**该轮在编译阶段就失败**：按顺序 224 / 256 / 288 / 336 / 384 编译成功后，`448×256` 编译抛 RuntimeError，
脚本中止（`bench_next.json` **未生成**，无 `round_medians`/`median_ms`）。`finally` 已释放
`tmp/gpu-bench.lock`（实测不存在）；没有重试、没有单独给 256–384 补计时（收到 lead 消息后停止）。
因此本报告**没有**「tier → NPU median/max」数字，也不能拿旧 224 的 6.46 ms 当同场基线外推新档。

- 失败日志：`tmp/qres_next_bench.log`（可检索 `448x256` 无 compile 行、`FeasibleAllocation Pass failed`）。
- 已成功的 out4 dump：`build/npu-res/out_next/{224x128,256x144,288x160,336x192,384x208}/<case>_out4.bin`
  （3 case × 5 档 = 15 文件，f32，flow0|flow1|mask|res 逐平面，大小 = 8·W·H·4 B）。
- 以后若要补测：`pyov\\python\\python.exe xmx-framegen-qres\\tools\\npu_res\\npu_bench_next.py --iters 20 --rounds 3 --allow-busy --wait-idle 0 --tiers 224x128 256x144 288x160 336x192 384x208`（去掉 448）。

## 3. PSNR（fp32 refs，3-case 等权，口径与 `eval_psnr.py` 完全一致，基线是同表 224×128）

`ref` 主变体；Δ 为 vs 224×128 同变体。整幅/边缘加权/edge-band（dB）：

| tier | 整幅 | 边缘加权 | edge-band | Δ整幅 | Δ边缘 | Δedge-band | shader 边缘加权 | Δshader边缘 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 224×128（基线） | 38.697 | 28.898 | 28.802 | — | — | — | 28.328 | — |
| 256×144 | 40.237 | 30.281 | 30.439 | +1.540 | **+1.383** | +1.637 | 29.719 | +1.391 |
| 288×160 | 41.561 | 31.069 | 32.038 | +2.864 | **+2.171** | +3.236 | 30.444 | +2.116 |
| 336×192 | 44.712 | 34.330 | 35.009 | +6.015 | **+5.432** | +6.207 | 33.213 | +4.885 |
| 384×208 | 45.272 | 34.941 | 35.838 | +6.575 | **+6.043** | +7.036 | 33.699 | +5.371 |
| 448×256（不可编译） | 47.864 | 37.401 | 38.450 | +9.167 | +8.503 | +9.648 | 35.326 | +6.998 |

分 case 边缘加权（ref / 括号 Δ vs 224；后面是 shader 变体的 Δ）：

| tier | roll42 | roll85 | cross53 |
|---|---:|---:|---:|
| 224×128 | 32.024 | 33.440 | 21.230 |
| 256×144 | 33.274 (+1.250) | 35.071 (+1.631) | 22.497 (+1.267；shader +0.696) |
| 288×160 | 36.396 (+4.372) | 35.758 (+2.318) | **21.053 (−0.177；shader −0.163)** |
| 336×192 | 40.332 (+8.308) | 40.682 (+7.242) | 21.975 (+0.745；shader −0.125) |
| 384×208 | 40.342 (+8.318) | 41.050 (+7.610) | 23.430 (+2.200；shader +0.962) |
| 448×256 | 44.072 (+12.048) | 40.446 (+7.006) | 27.686 (+6.456；shader +2.679) |

要点：
- 3-case 均值上所有新档都超过「边缘 ≥ +0.3–0.5 dB」门槛，**但均值被 roll42/roll85 主导**；
  用户最关心的准星/方块轮廓（cross53）在 288 反而退步、336 只微升（ref）且 shader 变体为负，384 才 +2.20。
- 「NPU 实际 fp16 out4」复算（`out_next/` 有 dump 的 5 档）与 fp32 refs 差值 ≤0.06 dB，排序不变：
  边缘加权 224 28.923；256 30.301（+1.378）；288 31.063（+2.140）；336 34.325（+5.402）；
  384 35.048（+6.125）。448 无 NPU 输出可算。见 `psnr_next_npu.json`。
- 3 个 case 都是合成本帧（roll42 / roll85 / cross53），非游戏实帧；PSNR 只用于相对排序。

## 4. 复现命令 / 新增文件

```powershell
# 导出 ONNX + fp32 refs（py310）
py310\python\python.exe xmx-framegen-qres\tools\npu_res\export_next.py
# IR fp16 + placement（pyov）
pyov\python\python.exe xmx-framegen-qres\tools\npu_res\convert_ir.py 256x144 288x160 336x192 384x208 448x256
# PSNR（py310）
py310\python\python.exe xmx-framegen-qres\tools\npu_res\eval_psnr_next.py
py310\python\python.exe xmx-framegen-qres\tools\npu_res\eval_psnr_next.py --npu --tiers 224x128 256x144 288x160 336x192 384x208
# bench 尝试（pyov，3 轮交错；本轮在 448 编译失败）
pyov\python\python.exe xmx-framegen-qres\tools\npu_res\npu_bench_next.py --iters 20 --rounds 3 --allow-busy --wait-idle 0 --tiers 224x128 256x144 288x160 336x192 384x208 448x256
```

新脚本（都在 `xmx-framegen-qres/tools/npu_res/`，原 5 个脚本未改）：
`export_next.py`、`npu_bench_next.py`、`eval_psnr_next.py`。
新数据：`export_meta_next.json`、`psnr_next.json`、`psnr_next_npu.json`、`out_next/`（15 个 out4 dump）、
`ir_meta.json` 追加 5 档、`weights/npu/ifrnet_out4_{256x144,288x160,336x192,384x208,448x256}.{xml,bin}`、
`models/ifrnet_out4_<tag>.onnx`、`refs/<tag>_ref.npz`。
日志：`tmp/qres_next_export.log`、`tmp/qres_next_convert.log`、`tmp/qres_next_psnr.log`、
`tmp/qres_next_psnr_npu.log`、`tmp/qres_next_bench.log`。

## 5. 未做 / 限制

- **未做集成**：没有 `xmx-framegen-qnext/`，没有改 tier 表/默认档/权重部署，没有 build，没有翻 installed，
  没有动游戏（SB-Win64-Shipping 一直在跑）；`xmx_framegen.exe` 仍是 `B9FA39DC…EFE`（pid 27552）。
- 没有 NPU 延迟数字（中位/max 均缺）；没有 live 对比；没有时域闪烁指标。
- 「256–384 没有超预算」**无从判断**；不能根据 224 的旧 6.46 ms 外推。
- 448×256 的失败是 NPU 编译期（调度/内存分配），非 ONNX 导出或 placement 查询问题；未尝试换编译器配置。
