# 延迟优化 v6 — lag=2 + 动态早 Finish + 末帧立即 present（+ [lat] 打点）

> **历史快照（原文 v6，2026-12-16）** — 结论仅代表当时版本；**当前 = v9，见 `README.md` §一**。
> 本文旧默认/旧 exe 已过时：v6 报告（exe `8010CB43…` 是 v6）；v8 起早 Finish 默认关；`[lat]` 口径后修（defer 1 对不计、DDA 也有）；v9 好窗 49–54 / 慢窗 72–80。保留作证据，勿按本文配当前版本。

> **状态（2026-12-16 更新）：** 本报告是 **v6 最终态**；代码已合并主项目 `xmx-framegen/`，exe sha256
> `8010CB4375FD862C…`（main 与 release 同一 exe）。原副本 `xmx-framegen-lat/` 已合并；
> `release/` 不再单独携带本报告。

副本：`xmx-framegen-lat/`（21:42 从主项目 `xmx-framegen` 复制，含 async depth=3 合并版；只改副本）。
目标：真游戏已 60→120 之后，进一步压「源帧→显示」延迟：
① 默认 `lag=2`；② **动态早 Finish**（快时有效 depth=2）；③ Finish 里 **frames 张一次 present 完**
（去掉末帧 `pending_present_` 延后 ~1 对）；④ WGC 源帧时间戳 → present 的 `[lat]` 打点。

---

## 0. 改动摘要（对你列的四点）

| # | 改动 | 位置 | 预期延迟收益 |
|---|---|---|---|
| ① | **lag 默认 2**：`config.ini` / `release/config.ini` 的 `lag=3`→`lag=2`（`main.cpp` 的 `g_lag` 默认本来就是 2，未动） | config ×2 | **−1 源帧 ≈ −16.7ms**（config lag 3→2：滞后 2 源帧→1 源帧；你已实测 installed lag=2 稳：62.4→125 / 55.5→111，CB1 wait 0.00） |
| ② | **动态早 Finish**：`RenderPairNpuAsync` 里 Start 后，若最老 pending 的 CB1 fence 已 signaled（`vkGetFenceStatus`，非阻塞）→ 立刻 `FinishOneNpuPair()`；否则仍按 `npu_q_n_ > depth-1` 兜底 | `vk_renderer.cpp` | 快时有效 depth=2：CB1 提交→wait 的 age 33.3ms→**~16.7ms（-1 对）**；忙时自动退回 depth=3 不掉吞吐 |
| ③ | **末帧立即 present**：异步 Finish 里 `for i < frames` 全部 `vkQueuePresentKHR`（去掉 async 路径的 `pending_present_` 末帧延后；原同步路径/单帧路径的 pending_present_ 未动） | `vk_renderer.cpp` | **-1 对 ≈ -16.7ms**（最后一帧不再等下一次 RenderPair 开头） |
| ④ | **[lat] 打点**：`wgc_capture` 把每帧 `SystemRelativeTime`（100ns）存到池纹理下标；`capture.wgc_src_time(idx)`；main 在 `RenderPair` 返回后算 `QpcNow100ns()-st`，每 2s 打 `[lat] 源帧→present 平均 X / 最大 Y ms (n=...)` | `wgc_capture.h/.cpp`, `capture.h`, `main.cpp` | 量级评测用（DDA 无源时间戳 → 不打） |

**合计预期**（相对 lag=3 + depth3 + 末帧延后）：**-33 ~ -50ms**（lag -16.7 + early finish -16.7 + 末帧 -16.7）。
吞吐目标：DDA 60→120 不退化；游戏里 fast 时 depth=2 延迟、忙时 depth=3 兜底。

---

## 1. 代码改动（相对主项目 `xmx-framegen`）

改的 7 个文件（`backup-lat/` 有原样备份 + `SHA256SUMS.txt`；`latency_changes.diff` 是 unified diff）：

```
src/vk_renderer.cpp   动态早 Finish；Finish 里 frames 张一次 present 完（去 pending_present_ 末帧延后）；
                      新增 A/B 开关 XMX_NPU_NO_EARLY=1（只关早 Finish，用于对照）
src/main.cpp          QpcNow100ns()；lat_sum/lat_max/lat_n；RenderPair 返回后算延迟；每 2s 打 [lat]
src/wgc_capture.h     WgcCapture::src_time(idx) 访问器 + INT64 src_time_[kMaxTex]
src/wgc_capture.cpp   GrabTexture() 里把 get_SystemRelativeTime 的 st 存到 src_time_[idx]
src/capture.h         Capture::wgc_src_time(idx)（DDA 返回 0）
config.ini            lag=3 → lag=2
release/config.ini    lag=3 → lag=2
```

未改：shaders、ifnet_npu.*、build-mingw.ps1、capture.cpp/wgc 逻辑、Capture 生命周期、bench 路径、
`--no-npu`/`--no-ifnet` 路径（不进 `npu_async_` 分支）。

### 1.1 动态早 Finish（`RenderPairNpuAsync` 第 3 步，原为「q_n > depth-1 才 Finish」）
```cpp
    static const bool no_early = std::getenv("XMX_NPU_NO_EARLY") != nullptr;  // A/B
    const uint32_t oldest = npu_q_[npu_q_head_];
    const bool early = !no_early && npu_q_n_ > 0 && fence_pending_[oldest] &&
                       vkGetFenceStatus(device_, fence_[oldest]) == VK_SUCCESS;
    if (early || npu_q_n_ > npu_async_depth_ - 1) {
      if (!FinishOneNpuPair()) return false;
    }
```
- 稳态（快）：call k 开头 Start(k) 后 q=[k-1,k]；`k-1` 的 CB1 是上一次调用提交的，早已 signaled →
  `early=true` → Finish(k-1) → q=[k]。**pending 常驻 1 对 → slack 1 对 ≈16.7ms**（原 depth=3 是 2 对）。
- 忙：若 `k-1` 的 fence 还没好 → 不 early → q 涨到 3（depth 上限）→ 走原来的 `q_n > depth-1` 兜底（会等，但保持 depth=3 吞吐）。

**⚠ 21:51 游戏实测发现（第一版 a7482e75）**：只按上面在 Start 后检查 → **early 一次都没触发**
（159 个窗口 `提交→wait` 全 33.1–42.0ms，没有 16–17ms）。原因：`npu_q_n_` 每次调用只 +1/−1，
一旦队列到 2 个 pending 就**回不到 1**——而 Start 后立刻查时 CB1 只有 ~10–15ms 龄，还差几 ms 没 signaled
（与 lead 之前 depth=2 实测 wait 5–8ms 吻合）。
**修法（第二版 b084dc5c，已 build）**：在 Finish **之后再补一次检查（3b）**——Finish 本身耗 3–8ms
（infer 3.3ms + CB2/提交），此时下一个 pending（1 对前提交的 CB1）往往已 signaled → 再 Finish 一对，
把 pending 从 2 吃回 1（`while (npu_q_n_ > 1 && 最老 fence signaled) FinishOneNpuPair();`）。
于是：Start 时没赶上的调用，在 Finish 后补吃 → 稳态能回到 Q=1；两处都没赶上则保持 depth=3 兜底。

```cpp
    // 3b) Finish 之后再补一次「早 Finish」
    if (!no_early) {
      while (npu_q_n_ > 1) {
        const uint32_t o2 = npu_q_[npu_q_head_];
        if (!fence_pending_[o2] || vkGetFenceStatus(device_, fence_[o2]) != VK_SUCCESS) break;
        if (!FinishOneNpuPair()) return false;
      }
    }
```
- 语义不变：`FinishOneNpuPair` 仍是 FIFO 取最老；`NpuSlotPending` / rel / present 生命周期逻辑未动。
- **A/B**：`XMX_NPU_NO_EARLY=1` 只关早 Finish（仍 lag=2 + present-all）；`XMX_NPU_DEPTH=1/2/3` 仍可用
  （注意：`XMX_NPU_DEPTH=2` 时 `q_n > 1` 会在 q=2 就兜底 finish；早期版本实测 depth=2 在忙时会 wait 5–8ms →
  现在用「早 Finish + depth=3 上限」代替它）。

### 1.2 末帧立即 present（`FinishOneNpuPair` 第 7 步）
```cpp
  // 7) 延迟优化：本对 frames 张一次 present 完——不再把最后一帧留给下一次 RenderPair 开头
  for (uint32_t i = 0; i < frames; ++i) { ... vkQueuePresentKHR(signal_sems[i], idx[i]) ... }
  // （删掉了 if (frames > 1) { pending_present_ = true; ... } 这三行——只在异步 Finish 里）
```
- `pending_present_` 的「上一轮末帧在本次开头 present」逻辑保留在 `RenderPairNpuAsync` 开头（现在恒为 false，
  无副作用）；**原 `RenderPair`（--no-npu / --no-ifnet / frames==1）的 pending_present_ 完全没动**。
- 风险：一次连续 2 次 `vkQueuePresentKHR`（FIFO）可能被垂直同步限速 → 若游戏里 60→120 不退化即 OK
  （lead 实测时看 `[main] 渲染 fps` 即可）；如退化可回退此步（见 §4 回退方法）。

### 1.3 [lat] 打点（可选，WGC 才有）
- `wgc_capture.cpp GrabTexture()`：`get_SystemRelativeTime(&st)` 的 `st` 现在存 `src_time_[idx]`
  （`INT64`，100ns）。`wgc_capture.h`: `INT64 src_time(int idx)`；`capture.h`: `INT64 wgc_src_time(int idx)`
  （DDA `zero_copy()` 为 false 时 main 不会调用）。
- `main.cpp`：`QpcNow100ns()` = `QueryPerformanceCounter * 1e7 / freq`（QPC 时基，100ns）。
  RenderPair 返回后：`st = capture.wgc_src_time((int)frame_tex[r])`（本对抓到的源帧池纹理）；
  `lat = (QpcNow100ns() - st)/10000` ms；过滤 `0 < lat < 1000`；每 2s 窗口输出：
  ```
  [lat] 源帧→present 平均 32.5 ms / 最大 45.1 ms (n=118；WGC SystemRelativeTime→RenderPair 返回)
  ```
- **口径**：WGC 帧的 SystemRelativeTime（源帧产生时刻）→ `RenderPair` 返回（此刻该对 2 帧的
  `vkQueuePresentKHR` 都已发出/返回）。**不含** 实际 scanout/显示延迟；改前后同口径可对比。
  预期数值 ≈ 源帧 timestamp→我们 Grab 的等待（~1 帧）+ 流水线（config `lag=2` ⇒ 滞后 **1 源帧≈16.7ms**；
  `lag=3` ⇒ 2 源帧≈33.3ms）+ 渲染/提交（~几 ms）；实测见 §3.0b（1080p 全屏 **54–142ms**，比按帧数推算多 ~70ms）。
  相对旧版（lag=3 + depth3 + 末帧延后）应能看到几十 ms 差异。
- 若 `SystemRelativeTime` 与 QPC 时基不对（lat 被过滤/为 0）→ 不会打 `[lat]`，不影响其它逻辑。
  （写作时本机 WGC 还不可测——对任何窗口 `CreateForWindow` 都 0x80070005；后来 lead 用真游戏测到了 `[lat]`，
  见 §3.0b；此处是当时状态。）

---

## 2. 构建结果

```
powershell -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-lat\build-mingw.ps1
→ 构建成功: xmx-framegen-lat\xmx_framegen.exe  (1,329.2 KB, 1,361,063 B)
  sha256 = 8010cb4375fd862c629fe8b3a9e57ab822b12573a215363d437f702072656b84   ← 第三版（= 最新，请用这个）
  版本史：a7482e75（第一版，lead 装 installed 测过 → 早 Finish 未触发 + [lat] 取错帧）
          → b084dc5c（加 3b 补吃）
          → 8010cb43（修 [lat]：改用 last_npu_finished_slot 那一对的源帧）
```
- 只有 `vk_renderer.cpp`（LF）、`main.cpp`（LF）、`wgc_capture.h/.cpp`、`capture.h`（CRLF 保持）、
  `config.ini`、`release/config.ini` 变了；其余文件与主项目逐字节相同。
- 备份：`backup-lat/`（7 文件 + `SHA256SUMS.txt`）。完整 diff：`latency_changes.diff`。

hash（sha256）：
```
45378f42f5e8a50d7d476eb52fc99ebc692aac76dcce831b40d4daf7574f979f  src/vk_renderer.cpp
a3a9bf58a0dae77820d273ee8058a30310c228dfd03ac7ed8c16ce524473a5f8  src/main.cpp
acc3b035c092575640446bab08f2d16f552f6a69b1d410e80d21e73e94079503  src/wgc_capture.h
e4e160ecfbcc908bef75f53a7b9933ddf85faf83ada89f79543953f3fad5ccfc  src/wgc_capture.cpp
39513c816ed3b999aa1a01905eaa042012557b500005ce48220734b3b7f4e588  src/capture.h
190d1c79be64218e1703c6e5539e6664f1a8172c2cfbdc0258ad0bf7d1297a78  config.ini
6a33ae4fba7a5dbd4f1da9a9a79445baf3219f05e1694a74bc2f05e353a3bc1b  release/config.ini
```

---

## 3. 验证状态（重要）

### 3.0 lead 的第一轮游戏实测（installed = 第一版 `a7482e75`，21:51:29 起，日志 56 个 2s 窗口）
从 `%LOCALAPPDATA%\xmx-framegen\xmx-framegen.log` 读到的（**第一版**，early 未触发）：
- `[main] 渲染`：多数 56–60 对/s → 2x 113–120 fps；少量窗口掉到 49–57 对/s（与 `[lat]` 尖峰同窗口）。
- `[ifnet-npu]`：`CB1 wait` 133/159 窗口 = 0.00ms，少量 0.2–1.9ms；infer avg 3.1–4.0ms（max 尖峰 7–16ms）；
  **`提交→wait` 全 33.1–42.0ms → 早 Finish 一次都没触发**（原因+修法见 §1.1 → 第二版 `b084dc5c`）。
- `[lat]` **第一版取错帧**（用了当前 Start 的 r 的 frame_tex = 刚抓的源帧 → 量的是"新帧年龄"不是被呈现那一对的延迟）：
  当时出的 16–28ms **作废**（时基本身 OK：数值量级合理、有区分度）。已在第三版修正为
  `renderer.last_npu_finished_slot()` 那一对的 frame_tex → 真实 [lat] 预期 ~50–60ms（depth3 未 early 时）。
  （第一版仍能看出波动：16→100ms 与掉帧窗口重合。）
- `[perf]`：光流 0.05–0.7 | XMX 0.06–0.35 | 合成 3.8–5.3 | 合计 3.95–6.04 ms。
- 等帧+拿图 0.0–0.2ms；=`present-all` 没看到明显副作用（`呈现` 3.9–16.5ms，随 vsync 抖动）。
- 没有 `[ifnet-npu] 推理失败` / `渲染失败`。

### 3.0b lead 第二轮游戏实测（installed = `8010cb43`，21:56–21:58；此时游戏是 **1920×1080 全屏**，比第一轮 1282×759 重很多）
日志（`%LOCALAPPDATA%\xmx-framegen\xmx-framegen.log`）：
- **early Finish 生效了**：`提交→wait` 从「全 33.3ms」变为 **17.2–40.0ms（多数 17–25，中位 ~22）**；
  `CB1 wait` 多数 0.0–1.3ms，忙时 2–7ms（走 depth=3 兜底，符合"快时 depth2 / 忙时 depth3"）。
- 轻窗口：`渲染 60.1 fps → 输出 2x (120 fps)`，`CB1 wait 0.00–1.25 ms`，`[perf] 光流 0.06 | XMX 0.55 | 合成 5.03 | 合计 5.64`。
- 全屏重载窗口：源 `源窗口 16.7–28.4 ms (35–60 fps)`，`渲染 44.9–60 fps → 2x 90–120 fps`；
  `[lat] 平均 54–142 ms / 最大 89–249 ms`；`呈现` 4–44ms；`[perf] 合计 5.6–11.5ms`。
- `[lat]` 口径 = 被呈现那一对的源帧 SystemRelativeTime → RenderPair 返回：
  轻窗口也读到 **108.67ms**（n=93；age 17.6–19.3、wait≈0、perf 5.64）→ 比按帧数推算的 ~38ms 多 ~70ms。
  **推断：这 ~70ms 是 WGC 的「源帧产出 → 被我们 Grab 到」延迟**（第一轮 1282×759 窗口化时由旧口径反推仅 0–10ms；
  这一轮是 1920×1080 全屏/更重，WGC 交付可能更慢）。即 `[lat]` 含 WGC 捕获延迟，与游戏模式/分辨率强相关。
  → **横向比较请用同一个游戏模式 + A/B**：`XMX_NPU_NO_EARLY=1`（关 early，应 +16.7ms 左右）、`lag=3`（+16.7ms）、
    或旧 installed（无 [lat]，看 `提交→wait` / 帧率）。

### 3.1 我这边仍未能跑 live / bench

> **说明：以下 §3.1–§3.2 写于 lead 第二轮实测之前，是当时的状态快照；§3.0b 是后来的真游戏结果，已覆盖其中「未验证」的第 1、2、6 项。**

**本轮没能跑任何 live / bench**：用户拉起的 installed 实例（`%LOCALAPPDATA%\xmx-framegen\xmx_framegen.exe`
PID 22180，21:44:33 起，config `lag=2/capture=wgc`，日志持续活跃）一直占着全局单实例 mutex
`Local\xmx-framegen-single` → 我的 exe 起不来（日志 0 行，弹「已经在运行了」MessageBox 后**挂住**——
lead 在 21:47:47 看到并 kill 了我的一个挂起实例 PID 7276；我之后又误试了几次（一次「mutex free」的
瞬时误判），已把自己启动的 `xmx-framegen-lat` 残留进程全部清掉，只留用户的 22180）。
按 lead 指示**没有再起 exe，也没有 kill 用户实例**。→ **游戏内验证由 lead 用本副本 exe / 合并后做**。
注意：以后在用户实例活着时别试启动副本 exe（会留 MessageBox 实例）。

已验证：
- 构建通过（见 §2）。
- diff 复核：改动只涉及上表 7 文件；`--no-npu` / `--no-ifnet` / bench 路径代码未动（同主项目）。
- 逻辑复核（静态）：
  - early Finish 只在 `fence_pending_[oldest]` 且 `vkGetFenceStatus==VK_SUCCESS` 时触发（非阻塞）；仍 FIFO 取
    `npu_q_[npu_q_head_]`；early 与兜底都走同一个 `FinishOneNpuPair()`，不改变 pending/rel 状态机。
  - early 的 q_n 上限仍是 `depth`（若连续不 signaled，到 `q_n>depth-1` 就兜底 Finish）→ 不会超过原
    `depth ≤ min(3, 10-lag)` 的约束（lag=2 → depth 上限 3，pending 槽 {r-1,r-2}，采集槽 c=r+2 不撞）。
  - present-all：`signal_sems[i]` 每个 image 各一份；`present_pending_[slot]=true` 仍设置（present CB 的
    fence），`TryRetirePresent` / rel 释放不变；只是不再设置 `pending_present_`。
  - [lat]：只在 `capture.zero_copy()` 且 `wgc_src_time>0` 时累计；`frame_tex[r]` 是 WGC 池下标
    （zero-copy 下 Grab 的 out_tex）；访问器带 idx 范围检查；lat 过滤 (0,1000) ms，坏值不打印。

未验证（需 lead 游戏/空档实测；其中 1/2/6 已由 §3.0b 的经验结果覆盖，其余仍无复测记录）：
1. 游戏内：lag=2 + early Finish 的 `[main] 渲染 fps → 输出`、`CB1 wait`、`提交→wait` age（预期 16.7ms）、
   `[lat]`；对比旧 installed（lag=2 无 early/无 present-all）的 `[lat]` 差。
2. DDA live 60→120 不退化（我本来要跑的；mutex 一直被占）。
3. bench（`bench=1`）：走 `BenchIfnetNpu` 同步循环，代码未改 → 应仍 ~4.0ms；未复测。
4. `--no-npu` / `--no-ifnet` 回归：代码未改，未复测。
5. lag=1：**没修/没测**（见 §5）。
6. `[lat]` 的时基假设（SystemRelativeTime 与 QPC 同基）未实测确认；若游戏里没有 `[lat]` 行，说明被滤掉，
   请把日志发我（可能需改用 QPC 与 SystemRelativeTime 的换算）。

---

## 4. 怎么回退/对比（给 lead 的快捷开关）
- 回到「无 early Finish」：`XMX_NPU_NO_EARLY=1`（仍 lag=2 + present-all）→ 与旧版对比 early 的贡献。
- 回到「depth=3 原行为」：`XMX_NPU_DEPTH=3`（无 early 时就是原 depth=3；有 early 时快时仍会 early）。
- 完全回同步 MVP：`XMX_NPU_SYNC=1`。
- 回 lag=3：config `lag=3`（或 `release/config.ini`）。
- 回「末帧延后」：把 `FinishOneNpuPair` 第 7 步的 `for (i < frames)` 改回 `for (i < frames-1)` + 补回
  `if (frames > 1) { pending_present_ = ... }`（原 async 版三行，见 `latency_changes.diff`）。
- 换副本 exe：直接拷 `xmx-framegen-lat\xmx_framegen.exe` 到 installed（1.36MB，靠 exe 旁 openvino/weights）。

---

## 5. 已知限制 / 未做

1. **lag=1 未修**：lead 现象「到运行中后无 window 日志」。我没能跑（mutex），只做了静态分析：
   lag=1 时 `pipeK++` 后 `r=(pipeK+10-1)%10 == c`（抓帧槽=渲染槽）。正常路径下 `NpuSlotPending(r)` 应为
   false（pending={r-1,r-2}），但 `r==c` 会让 `Grab(c)` / `TryWaitFence(c)` / `SetSlotTexture` / rel 对同一槽
   的操作挤在一起，我怀疑是 `while (!TryRetirePresent(r)) Sleep(0)` 或 `Grab`/`WaitCopy` 与 pending 对
   同槽时的自锁，**未定位**。不 MUST，暂不建议上 lag=1；若 lead 愿意，可在无用户实例时发我日志（`运行中`前后）。
2. **+2 对→+1 对（快时）**：early Finish 生效时 = 1 对 slack；忙时仍 depth=3（2 对 slack）。用
   `XMX_NPU_NO_EARLY` 可强制旧行为。
3. **present-all + FIFO**：2 帧连续 present 可能受 vsync 节拍影响（原先把末帧摊到下一次调用）。假设 60→120
   不退化；若退化，回退方式见 §4。
4. **`[lat]` 口径**：源帧 timestamp→RenderPair 返回；不含 scanout/显示延迟、不含 WGC 帧 pool 延迟之外的
   合成器延迟。仅 WGC 零拷贝模式有。
5. `lag=2` 下 `npu_async_depth_ = min(3, 10-2) = 3`（约束未变）；若后续要把 lag 调到 8 等，depth 会自动 clamp。
6. `XMX_NPU_NO_EARLY` 用 `static const bool`（进程内首次调用时读 env）。
