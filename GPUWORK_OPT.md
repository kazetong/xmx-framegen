# GPUWORK_OPT — 每对（2x）GPU pass 构成 + 去掉全屏 prevcopy（task-53）

> 副本：`xmx-framegen-work/`（从 main `xmx-framegen/` = `70DFC6A1` 复制；**main 未动**）。
> 最终 exe：`xmx-framegen-work/xmx_framegen.exe`，1,437,582 B，SHA256
> **`320E761BD6D9FCE12BA3950E6B55C7A95CE70B27DCE650E43CC00A03C6DFB216`**。
> 改动：`src/vk_renderer.h`、`src/vk_renderer.cpp`、`src/main.cpp`（+diff 154 行，
> `xmx-framegen-work/GPUWORK_OPT.diff`；未改 shaders/weights/build）。
> 开关：**`XMX_PREV_DIRECT`（默认开；`=0` 回旧的全屏 prev 拷贝）**；只影响 WGC 零拷贝路径，DDA 不变。
> 证据：`tmp/gpuwork/`（`ab.py` 测试器、`runs/*.log.txt|summary.json|gpu.json`、`analysis.json`、
> `dumpB2/`、`analyze_dump.py`、`cadence_selftest.txt`、`lowfps_selftest.txt`、
> `installed.*.bak` 原字节备份）。

---

## 0. 结论（先看这个）

| 项 | 结果（installed 目录 WGC，fg=1 / present=immediate / auto=1 / mult=2 / lag=2） |
|---|---|
| 改了什么 | **删掉每对一次的 1920×1080 全屏 `vkCmdCopyImage`（capture → prev_image_）**：uPrev 直接绑「上一对渲染帧的 WGC 池纹理」，main 用 rel 列表把它保活到消费它的那一对 present fence 完成；`XMX_PREV_DIRECT=0` 回旧路径 |
| xmx 3D GPU 计数（Get-Counter GPU Engine，逐秒） | 旧路径 **4.17%**（mean，n=66）→ 新路径 **2.87%**（mean，n=62）＝ **−31%**；中位 4.30 → 2.67（clean 同 exe 一对：4.42 → 2.72，−38%） |
| [perf] prevcopy（GPU 时间戳 ts2−ts1） | 中位 **3.36 ms → 0.00 ms**（max 25.39 → 0.26）；**全屏拷贝/对彻底消失** |
| [perf] 合计 = npuin+prevcopy+epoch | 中位 **11.50 → 7.93 ms/对**（−3.6 ms/对） |
| 折算真 GPU 工作 | 4.17%×2s÷94 对 ≈ **0.89 ms/对** → 2.87%×2s÷94 对 ≈ **0.61 ms/对**（省 ≈0.28 ms/对 ≈ 1.3 个百分点 GPU）；`prevcopy` 的 3.36ms 是饱和 GPU 下的「排队 wait」，不是纯拷贝时间 |
| 输出 fps / bad 窗（<80） | **没看到可靠的提升，也没看到明确回归**：池化 out 中位 80.0 → 77.0；bad80 21/42(50%) → 22/39(56%)；out 均值 75.6 → 75.7；lat 中位 78.0 → 76.0。机器被游戏占 ~87–90% 3D、总 ≈96%，省 1.3pp 不够改变 bad 窗（噪声大，见 §4） |
| 质量/数值验证 | 用 `XMX_NPU_DUMP_DIR` 落盘 npuin 输入对：**新路径 pair2.in0 == pair1.in1 逐位相等（21504/21504）**，与旧路径结果一致；pair1.in0 != pair1.in1（mean|Δ|=0.159，位相等 4/21504）→ uPrev 真的是上一对帧、不是当前帧。**验证中抓到并修掉一个真 bug**（§5） |
| 自测 | `--cadence-selftest` PASS、`--lowfps-selftest` PASS；3×24s+2×16s 新路径运行日志 0 条 失败/重建/异常 |
| installed | 测完逐字节恢复（exe `70DFC6A1` / config 原字节），重启 idle 实例；锁已释放（之后 opt-sat 正常取锁测试） |

**建议**：`XMX_PREV_DIRECT` 默认开（env=0 一键回旧）；这是纯减 GPU 工作量的改动（−31% xmx 3D、−1.3pp GPU、每对 −3.6ms [perf] 排队），但**不能指望它单独修 bad 窗**（GPU 96% 满载时余量太小）。合 main 前建议 lead 复审 WGC 纹理保活/释放逻辑（§3 生命周期）。

---

## 1. 每对（2x，NPU 异步 depth=3）的 GPU pass 构成（读 main/`vk_renderer.cpp`/shaders）

| 阶段 | 命令 | 规模 / 数据量 | 说明 |
|---|---|---|---|
| CB1 `StartNpuPair` | **npuin** `ifnet_npuin.comp` | 7168 线程（112×64），每线程对 uPrev/uCur 各 1 次 `texture()` 双线性 → 写 in-buf 2×[3,64,112] f32 = 172 KB（host-visible，给 OpenVINO） | [perf] npuin = ts5−ts4 |
| CB1 | **prevcopy** `RecordPrevCopy` → `vkCmdCopyImage` | **1920×1080 B8G8R8A8 = 8.3 MB 读 + 8.3 MB 写**，capture_image_[slot_tex] → prev_image_[slot]，随后全命令屏障 | **本次删掉的就是它**；每槽 prev_image_ 让 10×8.3MB=83MB 显存常驻 |
| CB2 `FinishOneNpuPair` | **npuout** `ifnet_npuout.comp` | 7168 线程：out4 f32（5.7×7168 floats）→ ifnet_flow_image_ / ifnet_mask_image_（2×112×64 RGBA16F ≈ 114 KB） | 极小；数据量 <60KB 写 |
| present CB（每输出帧一个 fullscreen draw） | **interp.frag** `pad==2` 合成帧 | 1920×1080 全屏：`texelFetch(uCur)` + `texelFetch(uPrev)`（diff/A3 早退）+ `texture(uFlowRef/uMaskRes)`（112×64 双线性）+ warp `texture(uPrev)`/`texture(uCur)`（各 4 texel 双线性）+ A1 clamp + A2 logistic；写 swapchain 8.3 MB | 2x 时每对 1 次（另 1 次是真实帧）；相对最贵 |
| present CB | **interp.frag** `use_flow==0` 真实帧 | 全屏 `texelFetch(uCur)` → swapchain（8.3MB R + 8.3MB W） | 2x 每对 1 次；1x 每对 1 次 |
| 1x 路径 (`frames==1`) | 只有 present CB 的真实帧 blit + 原先的 prevcopy | **改动前 1x 也每帧做 prevcopy（16.6MB 拷贝）+ 全屏 blit**；改动后 1x＝只剩 blit（prev 直采同样生效） | 见 §3.4 |

`[perf]` 口径提醒：`npuin/prevcopy` 是 GPU 时间戳相减（含被游戏抢占时的排队），不是纯 GPU 工作；
`epoch` 是 CPU 墙钟（infer 3.3 + CB2 录制/提交等）。「合计」= 三者相加（不含与 infer overlap 的 presblk）。
真 GPU 工作要用 GPU Engine 计数反推（§4.3）。

---

## 2. 基线（main 70DFC6A1，2×24s，A_base1/2；与 C_old 同场）

- `[perf]`：npuin 中位 2.43、**prevcopy 中位 3.23（mean 3.39, max 9.63）**、epoch ~3.7（NPU infer 3.3）、合计中位 9.96 ms/对。
- `[main]`：渲染 47.3/47.1 fps → 输出中位 84/78.5；bad80 5/13、7/14；`[lat]` 72.2/67.9 ms。
- GPU：xmx 3D mean 5.57 / 4.41%（采样稀疏/22）；游戏 3D 86–90%，DWM 等 ~2.3%。
- 注：本次会话机器一直处于「游戏 88–90% 3D + 总 ≈96%」的饱和态，`prevcopy` 读数从 0.2 → 25ms 大幅波动（排队效应）。

---

## 3. 改动：prev 直采（eliminate prevcopy）

### 3.1 原理
旧：`RenderPair(slot)` 末尾 `RecordPrevCopy` 把 `capture_image_[slot_tex_[slot]]` **整幅拷到** `prev_image_[slot]`；
下一对（slot+1）的 uPrev（binding 0）绑的是 `prev_view_[slot]`。→ 每对 16.6MB 拷贝。
新：**uPrev 直接绑上一对渲染帧的 WGC 池纹理**（`capture_view_[prev_hold_tex]`），不拷贝。
`RecordPrevCopy` 在 `prev_direct_active_` 时直接 return（该对不再做 `vkCmdCopyImage`）。

### 3.2 代码
- `Renderer::SetSlotPrevTexture(slot, tex)`（vk_renderer.cpp）：`vkUpdateDescriptorSets` 改 desc_set_[slot] 的 **binding 0** → `capture_view_[tex]`，置 `prev_direct_active_=true`（调用方保证该槽 present 已 retire，无在飞 CB 用此 set）。
- `Renderer::RecordPrevCopy`：`if (prev_direct_active_) return;`（`prev_image_`/`prev_view_` 仍保留为旧路径用；`ResetHistory()` 清 `prev_direct_active_`）。
- `main.cpp`：
  - 新增 `prev_hold_tex`（上一对渲染帧的池纹理下标）+ `static const bool prev_direct_on = EnvFlag("XMX_PREV_DIRECT", true);`。
  - 渲染前（zero-copy 块，在 `TryRetirePresent(r)` 自旋、`SetSlotTexture(r, frame_tex[r])` 之后）：
    `if (prev_direct_on && prev_hold_tex >= 0) renderer.SetSlotPrevTexture(r, prev_hold_tex);`
  - 渲染成功后：在 rel 列表里把旧 pin 的 `rel_slot` 改成**消费它的本对 r**（释放改由本对 present fence 门控），再把 pin 推进为 `frame_tex[r]`。
  - rel 循环：`rel_tex[i] == prev_hold_tex` 的条目不 retire/不 ReleaseTexture（留在 rel 里）。
  - rel_n≥4 的强制回收：从第一条**非 pin** 开始选 k（原来固定 0）。
  - 重置点：`rebuild_for_resize`（rel_n=0 处）、fg 开关切换、渲染失败重建 `renderer.Init`、capture Recreate 后 `renderer.Init` → `prev_hold_tex = -1`（新 renderer `prev_direct_active_=false` → 自动走旧拷贝，直到下一对重新绑）。

### 3.3 生命周期（关键，供复审）
`prev_hold_tex` 的 WGC 帧在 rel 里被跳过、不提前 `ReleaseTexture`；等下一对（消费者）渲染时，把它的 `rel_slot` 改成消费者 r；rel 循环只有在
`TryRetirePresent(r)` 成功（消费者 present CB 的 fence 已 signaled，含 `NpuSlotPending` 检查）时才 `ReleaseTexture`。
因为 NPU 异步 depth=3（present 可能晚 2 对才提交），旧 pin 会被保活到消费者那对的 present 完成——这正是 dump 验证能逐位对上的原因。
DDA 路径不调用 `SetSlotPrevTexture` → 仍走旧 prevcopy；`XMX_PREV_DIRECT=0` 同理完全回旧。

### 3.4 1x 路径
改动前 `frames==1`（guard 1x / backoff level2）仍走 `RecordPrevCopy`（16.6MB 拷贝）+ 全屏 blit；改动后 prev 直采生效 → 1x 每帧只剩真实帧 blit（省一整次全屏拷贝）。本次 24s 窗里 B_final3 有 3–4 个 1x 窗、C_old3 有 3 个，都被覆盖。
（`interp.frag` 在 use_flow=0 时首行读完 cur 就 return，不读 uPrev，因此 1x 下 uPrev 绑定不影响画面。）

---

## 4. 实测 A/B

方法：`tmp/gpuwork/ab.py`——取 `tmp/gpu-bench.lock`（mkdir+owner.txt）→ 备份原字节 → 把候选 exe 装到 `%LOCALAPPDATA%\xmx-framegen\xmx_framegen.exe`、config 临时设 fg=1/present=immediate/auto=1/mult=2/lag=2/capture=wgc → 跑 24s（XMX_LOG_VERBOSE=1）→ 每秒 `Get-Counter '\GPU Engine(*)\Utilization Percentage'`（按 pid + engtype 聚合）→ 解析新增日志 → 杀 xmx（不碰 SB）→ 恢复 exe/config 原字节 + 重启 idle 实例 → 释放锁。A/B 交替（B1,C1,B2,C2 … B3,C3）。

### 4.1 逐轮（24s 窗；`xmx 3D` = GPU Engine 计数器 mean %）

| run | 组 | 窗数 | out 中位 | bad80 | bad100 | render med | npuin med | prevcopy med/max | 合计 med | lat med | srcEMA | xmx3D mean |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| A_base1 | main 70DFC6A1 | 13 | 84.0 | 5 | 9 | 47.3 | 2.85 | 2.25 / 9.63 | 9.83 | 72.2 | 59.9 | 5.57 |
| A_base2 | main 70DFC6A1 | 14 | 78.5 | 7 | 13 | 47.1 | 1.62 | 3.71 / 9.09 | 9.99 | 67.9 | 40.4 | 4.41 |
| C_old1 | work, `XMX_PREV_DIRECT=0` | 14 | 82.0 | 6 | 12 | 46.6 | 2.45 | 4.70 / 25.39 | 11.76 | 77.0 | 55.2 | 4.67 |
| C_old2 | 同上 | 14 | 59.0 | 11 | 12 | 43.0 | 0.79 | 2.87 / 13.18 | 10.86 | 97.7 | 57.0 | 3.42 |
| C_old3 | 同上（final exe） | 14 | 90.0 | 4 | 10 | 46.6 | 3.19 | 3.36 / 10.28 | 11.03 | 69.2 | 56.2 | 4.42 |
| B_direct1 | work, 默认（pre-fix build） | 13 | 76.0 | 9 | 12 | 47.0 | 3.18 | 0.00 / 0.16 | 8.82 | 77.7 | 53.9 | 2.87 |
| B_direct2 | 同上 | 12 | 83.5 | 6 | 9 | 47.8 | 3.05 | 0.00 / 0.00 | 7.10 | 71.4 | 58.5 | 2.51 |
| B_final3 | work 默认（final 320E761B） | 14 | 77.5 | 7 | 13 | 43.9 | 3.64 | 0.00 / 0.26 | 7.54 | 76.6 | 56.1 | 2.72 |
| B_dump / B_dump2 | 16s dump 验证（不计入 A/B） | 10/10 | 98.5 / 68.0 | — | — | — | — | 0.00 | — | — | — | 3.98 / 2.22 |
| C_dump | 16s dump 验证 | 10 | 99.0 | — | — | — | — | 4.35 / 8.14 | — | — | — | 5.14 |

### 4.2 池化（A base=2 轮 27 窗；C old=3 轮 42 窗；B direct=3 轮 39 窗）

| 指标 | A main | C old (env=0) | B direct (默认) | B vs C |
|---|---|---|---|---|
| xmx 3D mean %（n=采样秒） | 4.41 (n=22) | **4.17** (n=66) | **2.87** (n=62) | **−31.2%** |
| xmx 3D median % | 4.16 | 4.30 | 2.67 | −38% |
| prevcopy med / mean / max ms | 3.23 / 3.39 / 9.63 | 3.36 / 4.80 / 25.39 | **0.00 / 0.01 / 0.26** | 消除 |
| npuin med ms | 2.43 | 2.22 | 3.27 | +1.05（排队从 prevcopy 窗口挪进 npuin 窗口） |
| [perf] 合计 med ms | 9.96 | 11.50 | **7.93** | −3.57 ms/对 |
| out 中位 / 均值 | 80.0 / 79.1 | 80.0 / 75.6 | 77.0 / 75.7 | −3.0 / +0.1（噪声内） |
| bad80（<80） | 12/27 (44%) | 21/42 (50%) | 22/39 (56%) | 无改善 |
| lat med ms | 71.8 | 78.0 | 76.0 | −2.0 |
| 源 EMA med | 59.9 / 40.4 | 55–57 | 54–58 | 同期相当 |

> B_direct1/2 是「修 binding bug 之前」的 build，但 pass 结构/工作量与 final 相同（bug 只影响 uPrev 的值）；且两者 xmx 3D 与 final 一致（2.87/2.51/2.72）。
> clean 同 build 单对 B_final3 vs C_old3：xmx 3D 2.72 vs 4.42、prevcopy 0 vs 3.36、合计 7.54 vs 11.03；但 out 77.5 vs 90.0、bad80 7 vs 4 —— 这两轮都触发了 lowfps 退避/1x（B 4 个 1x 窗、C 3 个），窗口序列差异主导了 fps。

### 4.3 怎么读这些数
- xmx 3D 计数省下的 **≈1.3 个百分点**（4.17→2.87%）= 每 2s 省 ~26ms GPU。配对/秒 ≈ 47 → 省 **≈0.28 ms/对**；与 8.3MB×2 拷贝在 ~40–60GB/s 的 0.28–0.42ms 量级吻合（[perf] 的 3.36ms 多出来的是饱和下的排队等待）。
- 改完后 xmx 3D 只剩 ~2.9%（≈0.61ms/对，含 npuin/npuout/interp 合成/真实帧 blit）：**剩下的最大头是 interp.frag 全屏合成**（见 §6），省 1.3pp 改变不了 96% 饱和下的 bad 窗；bad 窗里真正贵的是「排队」不是拷贝本身。
- `npuin` 中位反而 2.22→3.27 是口径现象：`ts1` 是 npuin 之后、`ts2` 是 prevcopy 之后，删除后原先落在 ts1..ts2 的排队时间被算进 ts4..ts5；看 `合计` 和 GPU 计数才是净效果。

---

## 5. 正确性 / 数值验证

1. **npuin 输入对 dump 等价性**（`XMX_NPU_DUMP_DIR`；用临时带索引的调试 build，最终已 revert，仅日志文件名不同）：
   每对 in0 = 112×64 双线性下采样(prev)、in1 = 下采样(cur)，各 3×64×112 f32 = 21,504 floats。
   - 旧路径（`XMX_PREV_DIRECT=0`，`tmp/gpuwork/dumpC/`）：`pair2.in0 == pair1.in1` **逐位 21504/21504 相等**（mean|Δ|=0, max=0）；`pair1.in0 != pair1.in1`（mean|Δ|=0.0066，位相等 2129/21504）。
   - 新路径（final, `tmp/gpuwork/dumpB2/`）：`pair2.in0 == pair1.in1` **逐位 21504/21504 相等**（mean|Δ|=0, max=0）→ 与旧路径一致；`pair1.in0 != pair1.in1`（mean|Δ|=0.159，max 0.797，位相等 4/21504）→ uPrev 确实是上一对帧（不是当前帧/不是坏图像）。
   - 旧路径与新路径的 in0 值域/均值正常（min≈0.01，max≈0.99，均值 ~0.35–0.41）。
2. **验证抓到并修掉的真 bug**：第一版 `SetSlotPrevTexture` 有 `if (prev_direct_active_ && slot_prev_tex_[slot]==tex) return;` 缓存短路；`slot_prev_tex_` 零初始化 → 首次 prev 纹理下标=0 时被误判「已绑过」，跳过 vkUpdateDescriptorSets，uPrev 留在初始化时的旧 prev_view_（未初始化/全 0）。dump 显示 **pair2.in0 全 0**（mean=0）→ 定位 → 去掉短路（每次调用都更新）→ dump 通过。**如果没有数值验证，这个 bug 只会表现为偶发画质错误**。
3. 自测：`xmx_framegen.exe --cadence-selftest` → **PASS (fails=0)**；`--lowfps-selftest` → **PASS (fails=0)**。
4. 运行：B 路径 3×24s + 2×16s 运行，日志无「失败/重建/异常」行；期间经历 guard/退避 1x 切换、3 帧分数节拍（B_direct1 有 3× 窗）→ 无崩溃、无 NPU 异步失败；正常窗口 out 110–114fps。
5. 未做：离线逐像素 PSNR（没有真 120fps 参考）；但 prev 输入逐位等价 + interp 读到的 uPrev 内容与旧路径同源，语义上等价。interp 的渲染结果是同一 shader 同一输入（uPrev 内容与旧 prev_image_ 相同帧）。

---

## 6. 其它候选（结论 + 为什么没做）

| 候选 | 评估 |
|---|---|
| ① 消除 prevcopy（**已做**） | −31% xmx 3D、prevcopy→0、[perf] 合计 −3.6ms/对；见上 |
| ② npuin+prevcopy 合成一个 dispatch | prevcopy 已删 → 无意义；npuin 单 dispatch 7168 线程 ~0.1ms 量级，合并只剩 dispatch 开销 |
| ③ npuout 是否必要 | 7168 线程写 2×112×64 RGBA16F（≈114KB）→ 极小；融进 interp 要把 `texture()` 双线性换成 buffer 手工双线性（更贵/易错）。不做 |
| ④ interp.frag 全屏合成（**剩余最大项**） | 改完 xmx 3D 仅剩 ~2.9%/0.61ms 每对，其中 interp 合成 + 真实帧 blit 占大头。A2 的 log/exp：t 在 60fps 时是 1−D/T̄ = 0.5–0.62，不是恒定 0.5，跳过收益小；A1 clamp 是 min/max 不值钱。960×540 先合成→DWM 放大：overlay 尺寸/清晰度/UI 风险，需另做质量验证，本时间盒未做。真实帧改 `vkCmdCopyImage`（省 shader launch）需改 layout/wait stage，收益 ~0.1–0.2ms，风险中，未做 |
| ⑤ 1x 时跳过不必要 pass | 随 ① 一起得到：1x 不再 prevcopy，只剩真实帧 blit；其余（npuin/NPU/npuout）1x 本来就不跑 |
| ⑥ 减少 shader/采样 | A3 静态早退/A1/A2 已固化；flow/mask 是 112×64 小纹理；大幅减少需动画质（未做） |

**下一步建议**：若还想从 GPU 侧省，先给 interp 的合成 pass 加 GPU 时间戳确认占比（现在测不到），再决定是 (a) 真实帧 blit 换 copy，(b) 只在 bad 窗降合成分辨率/跳 A1-A2（需画质验证），或 (c) 把 GPU 侧仅剩的 ~2.9% 当作「已接近底线」，转去 opt-sat 的调度/节流方向（bad 窗主因是 96% 饱和下的排队）。

---

## 7. 复现
```
# 1) 构建
cd xmx-framegen-work; powershell -ExecutionPolicy Bypass -File .\build-mingw.ps1
# 2) A/B（自动取锁/装 exe/改 config/采样 GPU/恢复/重启 idle）
py = C:\Users\xiaozheng\AppData\Local\Programs\DeepSeek Harness\resources\runtime\primary-runtime\dependencies\python\python.exe
& $py tmp\gpuwork\ab.py --exe xmx-framegen-work\xmx_framegen.exe --seconds 24 --label B
& $py tmp\gpuwork\ab.py --exe xmx-framegen-work\xmx_framegen.exe --seconds 24 --label C --env XMX_PREV_DIRECT=0
# 3) 池化统计
& $py tmp\gpuwork\analyze.py
# 4) dump 等价（需临时带索引 dump 的 build；见 §5）
& py310\python\python.exe tmp\gpuwork\analyze_dump.py tmp\gpuwork
```
> 注：`py310\python\python.exe` 在本会话**写不了** `%LOCALAPPDATA%\xmx-framegen`（PermissionError；DSH 自带 python 可以）→ `ab.py` 用 DSH runtime python；py310 仍可读日志/算统计。
> 跑 exe 必须用 installed 目录（workspace 目录 WGC 会 0x80070005），`ab.py` 已处理。
