# POOL_FIX — WGC 帧池发现不足 → held 耗尽死锁（2026-12-19 12:31–12:45）

负责人：子智能体 pool-fix。副本：`xmx-framegen-pool`（从 main `xmx-framegen` 复制，只改 `src/wgc_capture.cpp` + `src/main.cpp`）。

## 1. 根因（已复核）

log session 129701（xmx 12:28:30 启动，游戏 12:28:33 才启动）里：

```
[wgc-zc] 池纹理发现: 4 张, 1922x1119 (持有帧 4)
[capture] WGC 零拷贝模式: 4 张池纹理 1922x1119
[vk] 已导入抓屏纹理 x4 1922x1119
[grab] WGC 帧池耗尽 held=4/4 → 没有可归还的帧（泄漏！）   ← 之后一直重复
```

旧 `WgcCapture::InitZeroCopy` 的发现循环：`while (tex_count_ < kMaxTex && GetTickCount()-t0 < 4000 && held_n < 16)`
—— 固定 4s 到点就退出，且只要 `tex_count_ >= 2` 就接受。游戏刚启动、前 4 秒只交付 4 张池纹理时，
零拷贝带着 4 张的**残缺帧池**进入以 kSlots=10 环形槽写死的流水线 → held=4/4 占满帧池 → 永远 `GrabTexture` 不到 →
`[grab] 帧池耗尽` 每 2s 只打一行告警、没有任何处置 → 卡死（按 F 只出 toggle 行，因为抓帧/渲染循环没产出）。
重启后游戏已在跑 → `池纹理发现: 10 张` → 正常 110–118fps。历史 58239 的 `1 张` 是同类坏例。

## 2. 改法（diff：`POOL_FIX.diff`，+100 / -17）

### 2.1 `src/wgc_capture.cpp`（InitZeroCopy 纹理发现，约 727–830 行）

- **发现窗口加长/重试**：原 4s 固定窗口改成分段：前 4s 不足 `kMaxTex` → 打日志「继续等」，
  总上限默认 **12s**（`XMX_WGC_DISCOVER_MS`，clamp 500..60000）。
  日志：`池纹理发现: 4 张 < 需要 10 → 继续等（已等 4000 ms，总上限 12000 ms，XMX_WGC_DISCOVER_MS）`
- **不足不再硬撑**：到总上限仍 `< kMaxTex=10` → 打「警告: 池纹理发现不足 N/10 张 … 放弃零拷贝，回退 WGC+拷贝」，
  `InitZeroCopy` 返回 false → `Capture::InitWgc` 走既有 `wgc_.Shutdown()` → WGC+拷贝模式（不再带残缺池进零拷贝）。
  成功日志带耗时：`池纹理发现: 10/10 张, 1922x1119 (持有帧 10, 耗时 156 ms)`。
- **测试钩子**（仅环境变量开启，正常不设 = 原行为）：
  - `XMX_WGC_TEST_STALL_MS=<ms>`：前 ms 内最多只接受 4 张（模拟窗口刚启动只交付 4 帧，之后补齐 6 张）。
  - `XMX_WGC_TEST_LIMIT_TEX=<N>`：发现上限 N 张（模拟永远凑不够 → 应回退 WGC+拷贝，不进入残缺零拷贝）。
  - `XMX_WGC_DISCOVER_MS=<ms>`：发现总上限（测试用短值）。

### 2.2 `src/main.cpp`（池耗尽自愈，约 1837–1846 / 1967 / 2985–3035 行）

- 删掉旧「只在 `!grabbed` 里每 2s 打一行告警」的块；改成**每轮主循环都检查**（抓没抓到都算）：
  `zero_copy && held_count() >= texture_count()` 连续 **≥1.0s** → 主动 `rebuild_for_resize("WGC 帧池耗尽")`
  （`renderer.Shutdown()`→`capture.Shutdown()`→`InitWgc` 重新发现 10 张→重建渲染器）。
- **退避**：自愈后若仍耗尽，下次触发前按 1→2→4→8s 退避（`poolHealNextT/Backoff`）；稳定 10s 未再耗尽 → 退避归零。
  重建失败走既有 `rebuild_due` 重试门（`t_rebuild_retry`、`rebuild_fails`）。
- 重建成功时在 `rebuild_for_resize` 末尾清 `poolExhaustSince`（重新计连续时长）。
- 测试钩子 `XMX_TEST_POOL_EXHAUST_AT=<秒>`：到点后进入一次性「假耗尽」状态（Grab 照常成功，只走自愈判定 →
  1s → rebuild → 清假标志 → 恢复正常），用来端到端验证自愈链路。

## 3. 验证

### 3.1 编译 + 离线自测

- `powershell -ExecutionPolicy Bypass -File xmx-framegen-pool\build-mingw.ps1 -Clean`：**成功**（退出码 0，12 着色器 + 5 C++）。
  后续两处改动增量构建成功；最终 exe = `592189D7…93E0C`（1,464.1 KB）。
- `xmx_framegen.exe --cadence-selftest` → exit 0（PASS fails=0）。
- `xmx_framegen.exe --lowfps-selftest` → exit 0（PASS fails=0）。

### 3.2 live 短测（全部在最终 exe 上；持 `tmp/gpu-bench.lock`；装到 installed 路径 + installed config fg=1；
全程没动游戏 33952，测完恢复原 exe 8EB40B13 并重启）

测试环境：1922×1119 ZenlessZoneZero（pid 33952，未重启）、120Hz present=fifo、NPU、mult=2。
每个 case 用 `tools/pool_live_test.ps1 -Mode all` 跑；日志快照在 `pool_tests/`。

| case | 环境变量 | 关键现象 | 结果 |
|---|---|---|---|
| normal（10 张正常路径，25s） | 无 | `池纹理发现: 10/10 张 … 耗时 156 ms` → `WGC 零拷贝模式: 10 张池纹理`；`[grab] 帧池耗尽` 0 次 | 首窗 115→111 fps；后因本机 CPU 争用掉到 82/91/…/41（见 3.3） |
| stall（模拟先 4 后 6） | `XMX_WGC_TEST_STALL_MS=6000`, `XMX_WGC_DISCOVER_MS=12000` | 4s 日志 `4 张 < 需要 10 → 继续等（已等 4000 ms，总上限 12000 ms）`；6000ms 时 `10/10 张 … 耗时 6000 ms` → 零拷贝 10 张 | 关闭原 4s 硬截断后成功拿到 10 张；渲染 116/118/115 fps |
| limit（永远只有 4 张） | `XMX_WGC_TEST_LIMIT_TEX=4`, `XMX_WGC_DISCOVER_MS=1500` | `警告: 池纹理发现不足 4/10 张（等了 1500 ms）→ 放弃零拷贝，回退 WGC+拷贝` → `零拷贝初始化失败，退回 WGC+拷贝模式` → `InitWgc: 设备已建好` → `共享纹理（10 槽）` | 回退后正常出帧 124/116/106 fps；`帧池耗尽` 0 次；**不再死锁** |
| heal（假耗尽 → 自愈） | `XMX_TEST_POOL_EXHAUST_AT=6.0` | `[grab] WGC 帧池耗尽 held=6/10（0.00s，模拟）` → `持续 1.02s → rebuild_for_resize("WGC 帧池耗尽")（第 1 次自愈，退避 1s）` → `[resize] WGC 帧池耗尽: …` → `池纹理发现: 10/10 张 … 156 ms` → `[resize] 重建完成: 1922x1119（耗时 0.72 s）` | 重建后继续出帧：116/119/110/116/117/117 fps；整条自愈链路生效 |

日志节选（`pool_tests/pool_test_*.log`）：

```
normal:  [wgc-zc] 池纹理发现: 10/10 张, 1922x1119 (持有帧 10, 耗时 156 ms)
stall:   [wgc-zc] [test] STALL: 前 6000 ms 只交付 4 张（当前 4 张）→ 暂停取帧，之后继续发现
         [wgc-zc] 池纹理发现: 4 张 < 需要 10 → 继续等（已等 4000 ms，总上限 12000 ms，XMX_WGC_DISCOVER_MS）
         [wgc-zc] 池纹理发现: 10/10 张, 1922x1119 (持有帧 10, 耗时 6000 ms)
limit:   [wgc-zc] 警告: 池纹理发现不足 4/10 张（等了 1500 ms，总上限 1500 ms）→ 放弃零拷贝，回退 WGC+拷贝（不带着残缺帧池进零拷贝）
         [capture] 零拷贝初始化失败，退回 WGC+拷贝模式
heal:    [grab] WGC 帧池耗尽持续 1.02s → rebuild_for_resize("WGC 帧池耗尽")（第 1 次自愈，退避 1s）
         [resize] 重建完成: 1922x1119（耗时 0.72 s）
```

### 3.3 关于 normal 的 fps（环境噪声，非回归）

最终 normal 的 12 个 2s 窗输出：`115, 111, 82, 91, 90, 82, 41, 60, 57, 74, 62, 82` fps；同一次测试里：
- 修复前基线（installed 8EB40B13，旧 29100 在 12:30 启动后的 50 个窗）开头是
  `110,114,114,116,118,117,115,115,115,116`，随后也出现 `75,82,111,115,114,90,96,…,98,101` 的波动；
- 本次测试结束恢复的**原版 8EB40B13 实例**（pid 21256，未改代码）最近 7 窗：`117,117,117,105,65,79,89` —— 同样掉。
- 当时 CPU 总利用率 71–83%（8 核；ZenlessZoneZero ~43% + xmx ~12% + MCMOSDInfo ~9% + 多 DSH agent 进程），
  `[perf] npuin` 从 ~2ms 涨到 15–30ms、`CB1wait` 10–33ms、present worker 阻塞 36–125ms（源窗口仍 ~50fps）。
  → 是主机 CPU 争用/游戏场景负载，修复代码在 normal 路径只在每轮多做 10 次指针比较（且 `帧池耗尽` 0 次、自愈 0 次），
  并没有走到重建分支。**「20–30s 稳定 out 110–118」本轮在争用环境下没能复现到**；首窗 115–117 与基线一致。
  （另两次 normal 复测：`116,117,111,102,95,84,88,97,63,90,84,95` 与 `117,116,112,74,95,93,93,71,98,98,90,77`，同一趋势。）

## 4. 风险 / 边界

- **启动等待变长**：窗口始终凑不满 10 张时，最多等 12s 才回退 WGC+拷贝（旧 4s）；回退后是拷贝路径，功能正常但开销更高。
  可用 `XMX_WGC_DISCOVER_MS` 调（clamp 500..60000）。若游戏真的 0fps 不再出新帧，最坏多等 8s 才回退。
- **自愈重建有一次性卡顿**：实测 0.72–1.07s（WGC 重新发现 ~0.16s + 渲染器重建）。只有 `held_count>=texture_count`
  连续 1s 才触发，正常路径 0 次；若真有其它泄漏源，会按 1/2/4/8s 退避反复重建并逐次打日志（不会卡死，但会周期性卡顿）。
  本修复只消灭「发现不足却接受残缺池」这个触发源，不修其它可能的泄漏（当前无证据）。
- **测试钩子**是环境变量开关、默认不生效；发版文件不带任何钩子的默认值改动。
- normal 性能未能在本机当前高负载下拿到 20–30s 全程 110–118 的干净样本；详见 3.3。

## 5. 现场恢复状态（测试结束）

- installed exe：`8EB40B13E4EE898C6410A287E9FAB7BB944838B8222585485DA2ADEAC3D76547`（原样）
- 12:44:06 最后一次恢复并重启：installed config 按 lead 指示设为 `fg=1`（hash `CA4E55B3…EDBD`），installed 实例 pid 21256。
  短测前实际是 12:32 F 键后的 fg=0，原样备份在 `tools/installed_backup/config.ini`（hash `4757A39D…5544`）。
- **12:44:34 又出现一次真实 F 键 toggle**（日志 133359-133360 `[toggle] … held=6/10` → `[main] 插帧 关闭`，
  非测试钩子、非 harness），config 随之变回 `fg=0`（hash `4757A39D…5544`）。按 lead「中途出现用户 toggle 就停手」的要求，
  harness 早已结束，我没有再改回 fg=1、也没有再动实例；installed 实例 21256 仍活着（fg=0 时只在主循环 sleep，属用户选择）。
  若需要继续插帧，按一次 F 或把 config fg 改 1 后重启即可。
- 游戏 ZenlessZoneZero pid 33952 全程存活；`tmp/gpu-bench.lock` 已释放；最后一次 harness 结束后再未运行任何测试。
- 副本产物 hash（SHA-256）：
  - `xmx_framegen.exe`：`592189D7D3A4D5D962E1A96AACDBFFECDE6F7682D146174C2DF914EB7AA93E0C`
  - `POOL_FIX.diff`：`88D5E4F38B7C62E56AA277968109E1DB187C286CB82687BAE686F1BC64FDB53C`

## 6. 复现 / 文件

```
xmx-framegen-pool/
  POOL_FIX.md / POOL_FIX.diff
  src/wgc_capture.cpp  (发现窗口 + 不足回退 + hooks)
  src/main.cpp         (池耗尽 1s 自愈 + 退避 + XMX_TEST_POOL_EXHAUST_AT)
  tools/pool_live_test.ps1  (短测 harness：lock → 装 exe → 4 case → 还原 installed + fg=1 → 重启)
  tools/make_pool_diff.py
  tools/installed_backup/   (短测前 installed exe/config 备份)
  pool_tests/               (最终 4 个 pool_test_*.log + pool_live_result.txt + pool_live_stdout.txt)
```

复跑：`powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-pool\tools\pool_live_test.ps1 -Mode all`
（会短暂停掉 installed xmx 再恢复；全程持 lock；只停 `xmx_framegen.exe`，不碰游戏；检测到用户 toggle/resize 即中止并还原）。 
