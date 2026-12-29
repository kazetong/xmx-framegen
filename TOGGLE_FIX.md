# TOGGLE_FIX.md — 「连按 Ctrl+Alt+F 后卡死」根因 + 修复（task-54）

结论：**WGC 零拷贝帧池（10 张）泄漏 → 耗尽**。不是 NPU/fence 死锁，也不是 `vkUpdateDescriptorSets`。

- 每次「插帧 关闭」把 `pending[]` 清零，但**那个「已 Grab、还没渲染」的槽的 WGC 池纹理**
  (`frame_tex[c]`) 再没人 `ReleaseTexture` → 每次关闭**泄漏 1 张**。稳态持有 3 张（rel 2 + pending 1）。
- 池 10 张：**累计第 7 次「关闭」→ 9→10 耗尽** → `WgcCapture::GrabTexture` 永远返回 false
  → 主循环走 `!grabbed` 的 `Sleep(1)` 空转；`[main] 渲染` / `[perf]` / 2s 统计块**只在成功渲染里打**，
  所以日志全停、CPU 几乎不动、overlay 停在旧帧。kill+重启 = 新 WGC 会话/新池 → 立刻恢复。
- **为什么 6 连按就中**：7:50 那个 session（72300 起）此前已经「关闭」过 6 次：
  84016 / 84049 / 84076 / 84085 / 84100 / 84127（每次 +1 泄漏 → 3→9）。
  84160–84165 的 6 连按里：84160 关闭 → 9→10 池满；84161 的「开启」已经 Grab 不到新帧 →
  84162–84165 的关闭/开启当然也没有 `[ifnet-npu] 历史重置`（没走到 RenderPair）、没有任何日志。

## 修复（`TOGGLE_FIX.diff`，3 文件 / 113 行）

1. `src/main.cpp` toggle 分支（原 `for (auto& p : pending) p = false;`）：
   ```cpp
   int pending_freed = 0;
   for (uint32_t s = 0; s < Capture::kSlots; ++s) {
     if (!pending[s]) continue;
     if (capture.zero_copy()) capture.ReleaseTexture(static_cast<int>(frame_tex[s]));
     ++pending_freed;
     pending[s] = false;
     frame_tex[s] = 0;
     frame_src_ts[s] = 0;
   }
   if (pending_freed > 0) Logf("[toggle] 归还待渲染 WGC 帧 %d 张（held=%d/%d）", ...);
   ```
   （pending 帧还没被渲染/没绑描述符 → 立即 Release 安全；其它 rel 条目/ NPU pending 不动，
   原有「开启后首对 → AbortNpuPending → 历史重置」逻辑照旧。）
2. `src/main.cpp` `!grabbed` 分支：`held_count() >= texture_count()` 时限频打
   `[grab] WGC 帧池耗尽 held=%d/%d → 没有可归还的帧（泄漏！）`（以后再泄漏能立刻看到）。
3. `src/wgc_capture.h` / `src/capture.h`：加 `held_count()`（数 `frame_[]` 非空）/ 透传。
4. **测试钩子（可选、默认无作用）**：`XMX_TOGGLE_TEST_AT=<秒,秒,...>` 到点 `g_toggle_fg=true`
   ——与 `WM_HOTKEY → g_toggle_fg=true` 完全同一条路径（本机 `PostMessage` 被 UIPI 拒 err 5，
   `SendInput` 也不触发 `RegisterHotKey`，只能这样定时复现；env 不设 = 无任何行为变化）。
   对应 `[toggle-test] 到点 #n` 日志。

修复后同一重放：**held 一直 1–4**，不再涨；26 连按也稳。

## 证据（诊断构建 + 事故重放）

诊断构建 `xmx-framegen-toggle/tools/toggle-test/bin/xmx_framegen_diag_1190D82F.exe`
（640F850A + watchdog/WdPhase/toggle 前后状态/toggle 测试钩子，之后 + 本修复）；
`DIAG_vs_main.diff` 是诊断 diff 存档。

### A. 事故 session 泄漏账（原日志）
- session 起点 72300（`已读配置 fg=1`）；窗口内「关闭」= 84016, 84049, 84076, 84085, 84100, 84127（6 次），
  各自后面都有 `[ifnet-npu] 历史重置：丢弃 1 个 pending NPU 对` 并恢复正常渲染（84130–84159 ≈115–119fps）。
- 84160 关闭 / 84161 开启 / 84162 关闭 / 84163 开启 / 84164 关闭 / 84165 开启 →
  **84161 后再无历史重置、无任何日志**。基线 held 3 + 7 次关闭 = 10 → 84160 耗尽。

### B. 修复前诊断构建（640F850A base，FEC21C34）重放
- 单 6 次 80ms toggle（从 fg=1）：held 3→6 → **能恢复**（历史重置 + 119fps）→ 说明单 6 次还不到 10。
- **事故重放**：`12 次 0.4s 间隔的开关` × 6 对 + `6 次 80ms 连按`（= 事故的 6 次先前关闭 + 6 连按）：
  - 12 次后 held 8→9；#13 关闭(8.00s) held 9；#14 开启 → grab 1 帧（pipeK 320→321, pending 0x1）→ held **10/10**；
  - #15 关闭(8.16s) → held 10/10 → `pipeK` 永远卡 321、`npu_frames` 卡 299、
    后续「开启」**无历史重置、无渲染、无 [wd]**（主循环没死，是 Sleep(1) 空转 → 看门狗不触发）
    → 与用户现场（最后 84165「开启」后无日志、CPU 静止、overlay 旧帧）逐条一致。
  - `[toggle] BEFORE/AFTER` 打出 `WGC held=10/10`。
- 26 连按（6×80ms + 20×40ms）同样在 held=10 卡死（~#14 耗尽）。

### C. 修复后构建 `FBF2CD58…`（B29031AF + 修复 + 测试钩子）
| 试验（测试钩子驱动，等价热键路径） | 结果 |
|---|---|
| 事故重放：12×0.4s + 6×80ms（18 toggles） | toggles=18, 归还=9, 历史重置=8, 帧池耗尽=0；最终「开启」后渲染恢复（44.5→90，机器 GPU 95%） |
| 26 连按：6×80ms + 20×40ms | toggles=26, 归还=13, 历史重置=7, 帧池耗尽=0；**held 分布 1×2 / 2×20 / 3×4（从不 >3）**；最终 97→90fps |
| 正常开关 3 次（1s 间隔：2/3/4/5/6/7s） | toggles=6, 归还=3, 历史重置=3；恢复渲染 95fps |
| 稳态 60fps（无 toggle，10s） | 55.9→112 / 48.6→97 / 44.0→88 fps（当时 GPU 95% 被游戏占；空闲窗此前同代码 57–59→115–119） |
| `--cadence-selftest` / `--lowfps-selftest` | 均 exit 0，`PASS (fails=0)` |

> 环境说明：20:0x 验证时 GPU ~95% 饱和（游戏），所以输出 88–112 而不是 117–120；
> 18:5x–19:0x 的空闲窗同一修复构建 26 连按收尾 = 116fps、事故重放收尾 = 稳定渲染。
> 修复只动 toggle 分支（+1 个仅在 Grab 失败时调用的诊断），稳态路径无改动。

构建/文件：
- 修复 exe：`xmx-framegen-toggle/xmx_framegen.exe` — SHA256 `FBF2CD58C5F97514F0BE5F49015F3C406FBC3FA668175E6EBC8E90C1880EB363`
- 修复 diff：`xmx-framegen-toggle/TOGGLE_FIX.diff`（`xmx-framegen/src` → `xmx-framegen-toggle/src`）
- 诊断存档：`tools/toggle-test/DIAG_vs_main.diff`、`bin/xmx_framegen_diag_1190D82F.exe`、
  `bin/xmx_framegen_main_B29031AF.exe`、`bin/xmx_framegen_otherprobe*.exe`
- 复现脚本：`tools/toggle-test/{toggle_test.py,run_trial.py,trial_ps.ps1,make_diff.py,state_search*.py}`
- 备份：`installed_backup/{xmx_framegen_640F850A.exe,xmx_framegen_B29031AF.exe,config.ini.cur.bak,...}`
- **installed 已恢复**：B29031AF + 原 config（fg=1 mult=2 present=immediate lag=2 auto=1 window=zenlesszonezero.exe），
  20:05:04 起重启（pid 32728），已确认「运行中」并渲染。

## 附加发现（lead 问的 `loop other 900–1500 ms/2s`）— 不是 toggle，也不是 descriptor

用 `otherprobe` 构建（在修复构建上加计时：preStat / rebuild / cadence / settex+spin / afterRender，
并把 `afterRender` 里的 rel 强制回收单列）在 GPU 饱和态跑 24s，`[other]` 行连续 7 窗：

```
[other] preStat 0 | rebuild 1 | cadence 0 | settex+spin 1 | afterRender 1160 (其中 rel_n>=4 强制回收 1160 ms x56) ms/2s（loop other 1134）
[other] ... afterRender 1006 (强制回收 1006 ms x70) ... loop other 1036
[other] ... afterRender 1366 (强制回收 1366 ms x65) ... loop other 1325
[other] ... afterRender 1086 (强制回收 1086 ms x53) ... loop other 1117
[other] ... afterRender 1411 (强制回收 1411 ms x52) ... loop other 1383
[other] ... afterRender 1158 (强制回收 1158 ms x48) ... loop other 1158
[other] ... afterRender 1355 (强制回收 1355 ms x58) ... loop other 1396
```

- **`loop other` ≈ 100% = `main.cpp` 的 `if (rel_n >= 4)` 强制回收块**（约 2382–2397 行）：
  `renderer.WaitFence(rel_slot[k])` + `while (!renderer.TryRetirePresent(rel_slot[k])) Sleep(0)`。
  这两段不在 `sumFence`/`sumSpin` 里 → 落到 afterRender → 显示成 loop other。
  48–70 次/2s × ~20ms = 1.0–1.4 s/2s。**每对都在强制回收里等 ~20ms**。
- 同时测的其它嫌疑：`settex+spin`（`vkUpdateDescriptorSets` 的 SetSlotTexture/SetSlotPrevTexture +
  前面那个 TryRetirePresent 自旋）**≈1 ms/2s**；cadence/governor 0；preStat 0；rebuild ~1ms。
  → **不是 descriptor update 阻塞**。
- 机理（初判）：GPU 饱和时 rel 条目在顶部 rel 循环里退不掉（present fence 未到 / 槽仍 NpuSlotPending）
  → rel_n 涨到 4（`rel_tex[4]` 数组本来就定长 4）→ 之后**每对**都走强制回收并阻塞 ~20ms
  → 输出掉到 30–45fps → 源帧被压/span 拉长 → 更退不掉 → 正反馈（「帧稳不住」）。
  `Held` 基线 3 是在空闲时；饱和态 rel 3→4 很常见。
- 建议下一步（**未在本任务改动**，留给 lead/后续）：
  ① 把 `rel_tex/rel_slot` 从 4 扩到 8（或 `Capture::kSlots`）、阈值 4→8，让 rel 循环自然退休
  （池 10 张：rel≤8+pending1=9 仍安全）；
  ② 或让强制回收**非阻塞**（只回收已 retire 的；没有就放过这帧/换条目），别在每对里 WaitFence+自旋；
  ③ 查为什么 `depth=3`（B29031AF）让 rel 更易满（pending 对占槽 → 对应 rel 退不掉）。
  这条与 toggle 泄漏无关，但很可能就是 7:53 以后「一直稳不住」的直接原因。

## 风险 / 未做
- 修复最小化：只改 toggle 分支 + 新增 held 诊断；未改 NPU pending/rel/pipeK 的既有逻辑
  （诊断构建的重放证明 6/18/26 次开关后原有「历史重置」路径正常、能恢复）。
- `rel_n>=4` 强制回收（上面的附加发现）**没有修**，只定位。
- 20:0x 验证期 GPU 95% 饱和，未拿到空闲态的 117–120 复测；空闲窗数据为 116–119（诊断修复构建）。

---

## 追加（20:14–20:20）：rel-fix 复核 + 兜底加固

### 1) lead 已合入的 rel-fix（C242EB34，20:07）
`rel_tex/rel_slot` **4→8**、阈值 `rel_n>=4→8`、WGC 帧池 **10→12**（`kMaxTex=12`、`CreateFreeThreaded(...,12)`、
发现循环 `< kMaxTex`）。实测（20:07–20:16 的 session 89483，重载）：loop other 从 **900–1500 → 3–5 ms**，
`[main] 渲染` 多数 109–120fps、median 114（145 窗）；<80 的 20 窗仍存在，但 [pace] 的 loop other 已小（−139–180），
`npuin 6–20ms` → 是游戏占 ~90% GPU 的残留争用，不是 rel。**附加发现已修**。

### 2) 我又加的兜底（`REL_FIX.diff`，exe 6112559C…798F，1,442,493 B）
`rel_n>=8` 的强制回收块原来无条件 `WaitFence + while(!TryRetirePresent) Sleep(0)`：
改为**先扫一遍非 pin 条目，挑 `TryRetirePresent` 已经 true 的（真非阻塞，不 WaitFence）**；
只有全部在途（极罕见）才退回旧阻塞兜底；并加 `[rel] rel_n=8 强制回收 entry=%d 等待 %.1f ms（非阻塞/阻塞兜底）` 限频日志。
另把 `wgc_capture/capture` 里 10→12 的过时注释改对。**没有改动 lead 的 rel 8 / 池 12 参数**。

### 3) 复核数据（新 exe 6112559C，installed）
- `--cadence-selftest` / `--lowfps-selftest`：PASS（fails=0）。
- 22s 饱和窗（20:18:26，无 toggle）：out fps n=9 **min 95 / med 112 / max 116 / <80: 0**；loop other `0,4,0,7,-43,48,3,4,4`；`[rel]` 强制回收日志 0 次（rel 没顶到 8）。
- **事故重放**（12×0.4s + 6×80ms；20:18:56）：toggles=18、归还=9、历史重置=9、`[rel]` 强制回收=0、渲染 113/110fps、loop other 0/19/4。
- 全程未见 10/12 池耗尽告警；启动日志「池纹理发现: 12 张」。
- installed 已换 6112559C 并 **fg=1** 重启（pid 25276，20:19:21 起，已确认渲染）。
- 备份：`tmp/relfix-backup/`（C242EB34 exe、config、加固前 src 反推）；`xmx-framegen/REL_FIX.diff`（加固 diff）。

---

## 追加（22:2x–22:3x）：pool-10-hotfix（v10.6）— rel-fix 引入的 P0 回滚

代码审查（lead + src-audit）发现 **rel-fix「池 10→12」只扩了 WGC 侧**，渲染器侧一切仍按 10：

- `FillCaptureCfg`（main.cpp:689）只传 `Capture::kSlots=10` 个句柄；`RendererConfig::capture_handles` 本身就是 `array<HANDLE, kPipelineSlots=10>`（vk_renderer.h:35）；
- `capture_count_ = min(cfg.capture_count=12, kSlots=10) = 10`（vk_renderer.cpp:1387）→ 只导入纹理 0..9（日志 `[vk] 已导入抓屏纹理 x10`，而启动日志是「池纹理发现: 12 张」）；
- `GrabTexture` 的 idx 查找循环按 `tex_count_`(=12)（wgc_capture.cpp:693）→ 会返回 10/11；
- `SetSlotTexture/SetSlotPrevTexture` 的守卫 `tex >= capture_count_` **静默 return** → 该对沿用上一张已归还 WGC 的 stale 纹理 = 偶发画面错帧/残影。fps 完全无感，所以 20:07–20:16 的复测（只看 fps/loop other）没暴露。B29031AF（池 10）无此问题。

**修法（最小风险）**：`kMaxTex` 回 **10**（`CreateFreeThreaded` 随之 10）。rel 4→8 + 非阻塞回收**原样保留**——今天 loop other 1160→3ms、median 114 的收益来自这两项，与池大小无关；池 12 声称的余量在 Vulkan 侧为 0，实测修复后 held 1–4，10 张够。另：

1. 两个 Set*Texture 越界分支加一次性告警 `[vk] 警告：SetSlot…Texture 越界 slot=… tex=…（capture_count=…）→ 沿用旧绑定（检查 kMaxTex≤kSlots）`（防未来再单侧扩池时无声错帧）；
2. `kMaxTex ≤ Capture::kSlots` 约束写成 `wgc_capture.h` 注释；同步修正 wgc_capture.cpp:113/:545/:645、capture.h:57、main.cpp:1549 的「池 12」口径注释。

**验证**：`build-mingw.ps1` 构建成功（22:32）；exe SHA256 `EB9691DA8FAA…FCAB7E00`、1,442,615 B；`--cadence-selftest` / `--lowfps-selftest` 均 exit 0、`PASS (fails=0)`（txt 已重生成）。**未做**：游戏内错帧 A/B（需人眼盯画面 + 空闲 GPU）、18/26 连按 toggle 重放、release/ 与 installed 切换（由 owner 决定）。

**遗留（本次未动，见评审记录）**：P1×2——rebuild 失败 `break` 即进程退出（main.cpp:2065/:2753）；无超时忙等卡死消息泵（main.cpp:2303/:2396）。P2×8：REL_FIX pin 判定对象错位靠巧合兜住、`TryWaitFence` 返回值忽略、`FinishOneNpuPair` 中途失败不出队、`frame_tex` 用 0 当哨兵等。

---

## 追加（22:35–22:50）：batch-a（v10.7）——P1×2 + 结构性防复发 + 显存/启动优化

同日晚，评审后的第一批落地（不改算法，全部可回退）：

1. **槽数唯一真相（P0 防复发）**：新增 `kCaptureSlots`（common.h），`Capture::kSlots`、`kPipelineSlots`、`WgcCapture::kMaxTex` 全部改为派生——「池 12 / 导入 10」这类跨常量分叉**在结构上不再可能**；`FillCaptureCfg` 加回归哨兵日志（`[cfg] 警告：WGC 池纹理 > kSlots`）。
2. **P1-a rebuild 失败不再退进程**：4 处 `break`（selftest/WGC 尺寸/窗口尺寸/渲染失败后 Init 失败）改为置 `rebuild_due` → 主循环顶部**指数退避重试门**（1→8s，连 12 次才放弃；门内只泵消息+`Sleep(30)`，热键/Ctrl+Alt+Q 全程有效；重试走原 `rebuild_for_resize` 全量路径，含 capture 重开）。
3. **P1-b 忙等全部封顶**：`Renderer::WaitFence` `UINT64_MAX`→**3s**（超时返回 false，调用方转「GPU stall→调度重建」）；主循环槽 c / 槽 r compute fence 失败 → 限频日志 + rebuild_due + continue；槽 r present spin（原 :2305）加 **1s 上限**，超时 `gpu_stall=true` → **跳过改绑定与 RenderPair**（不碰在途 desc），纹理仍走 rel push，账目不漏；rel 阻塞兜底自旋加 **3.5s 上限**（超时照常归还+调度重建：stall 态宁错帧不卡死）。
4. **`prev_image_` 懒分配**：Init 不再预建 10×~8MB≈**83MB**；仅拷贝路径（`XMX_PREV_DIRECT=0`/DDA）首次 `RecordPrevCopy` 时按槽创建（含 UNDEFINED→GENERAL 屏障 + 补挂 `desc_set_[(slot+1)%kSlots]` binding 0——初始写 NULL view 在 `have_prev_` 门控下不会被读）。WGC 默认路径整块显存不再存在。
5. **OpenVINO CACHE_DIR**：`compile_model("NPU")` 前设 `ov_core_set_property(CORE, "CACHE_DIR", <模型目录>\ov-cache)`（可选符号，缺则无缓存编译照旧）→ 启动/resize/切窗重复 compile 命中（预期 1.5–1.8s→~0.2–0.5s）。失效处置：删目录即回全编译。

验证：构建成功，exe SHA256 `9FB8629D57ED…75FD7F4F`、1,449,552 B（22:49）；`--cadence-selftest` / `--lowfps-selftest` exit 0、`PASS (fails=0)`（两份 txt 重生成）。README §一 v10.7 段同步。
**未做**：真机 GPU-stall 注入测试（拔驱动/挂起场景）、83MB 释放后的重载基线复测（需空闲 GPU + 游戏，B 批一并）；P2×8 仍在册（pin 判定对象错位——现依赖 `rel 非阻塞扫描` 顺序，改前务必读 main.cpp:2373 注释）。
