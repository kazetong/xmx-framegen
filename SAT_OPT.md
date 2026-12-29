# SAT_OPT — StellarBlade 1080p 满载下的调度/present/深度 A/B（task-52）

> 副本：`xmx-framegen-sat/`（从 main `xmx-framegen/` 复制；**main 未动**）。
> 新 exe：`xmx-framegen-sat/xmx_framegen.exe`，1,441,666 B，SHA256 **`CD0AFC8BFA306A47EFCD9378772424C83BE3888EA2A0204FB60EB2F373BEC441`**。
> diff：`SAT_OPT.diff`（main → sat；只改 `src/main.cpp`、`src/vk_renderer.cpp`，+75/−2 行）。
> 自测：`--lowfps-selftest` PASS (fails=0)、`--cadence-selftest` PASS（改的都是默认关闭的 env 分支，不改行为）。
> 测完 installed 已逐字节恢复：exe `70DFC6A1…BA76`、config `7EC6D03A…1498`（fg=0, 211 B）；idle 实例在跑；`tmp/gpu-bench.lock` 已释放；没有 kill SB。

---

## 0. 结论（先看这个）

| # | 项 | 结果 |
|---|---|---|
| **⑤** | **`XMX_LOWFPS_BACKOFF=0`（关 1x 压力退避）** | **唯一大赢家。** 同一坏环境下：默认 3 轮 **bad 5/9、11/12、9/12**（out 中位 52–60）→ 关退避 2 轮 **bad 0/12、4/12**（out 中位 **92、88**，min 86/40，**1x 窗=0、level2=0**）。**1x 不省时间只砍输出**：2x 窗 pair 23.5ms/out 85 → 退 1x 后 pair 24.4ms/out 41（pair 墙钟没变，输出腰斩）。|
| ① | 进程 HIGH + 主循环线程 TIME_CRITICAL | 已实现（env 开关）。实测无收益（prio1 11/15 bad，中位 54，vs 同段 base1 5/9、56；且整段环境在变差，不能断言变坏）。log 确认 `GetPriorityClass=0x80`、线程优先级已设。**不建议默认开**。|
| ② | Vulkan queue 全局优先级 `VK_KHR_global_priority` | **设备支持 LOW/MEDIUM/HIGH/REALTIME**；已实现 `XMX_VK_QUEUE_PRIORITY=1/2/3`，HIGH 成功生效。实测 queue HIGH：queue2（干净）9/12 bad、中位 60 vs base2 11/12、52；queue1（被 env 泄漏污染，见 §5）6/12、中位 84 —— **没有稳定收益**（噪声大）。代码留作可选，默认 0=off。|
| ③ | present 模式 | **mailbox 在这块 surface 上不支持**：`[vk] 支持的 present modes: IMMEDIATE,FIFO`（`mailbox 支持=0`），所以三项只能测 immediate vs fifo。好环境同场：fifo 0/12 bad、中位 111 [96–118]、lat 61；immediate 0/12、109 [87–118]、lat 56 / 0/12、112 [93–118]、lat 55 → **无差别**；坏环境只测了 immediate（bad）。**不建议据此换 present 模式**。|
| ④ | `XMX_NPU_DEPTH=2` | **好环境单轮有希望**：0/12 bad、out **118 [108–120]**、lat **33**、drop 15、prevcopy 0.16；紧邻的 depth=3 对照 base3 **109 [87–118]、lat 56、drop 73**、base4 **112 [93–118]、lat 55、drop 41**。lat −22ms、out +5–8%、CB1wait≈0、drop 少。**只有 1 轮好环境数据，未在坏环境验过**；建议再 A/B 一轮再定默认。|
| ⑥ | `timeBeginPeriod(1)` | **已在**（`main.cpp:1211-1220` 启动时经 winmm 调 `timeBeginPeriod(1)`）。无需改。|
| — | swapchain 图数 | 仍固定 8 张（`vk_renderer.cpp:438`；OPT_PACING 已测 4/5/6/8 无差别），本次未重测。|

**给 Lead 的落地建议（按性价比）**：
1. **立刻可试**：installed exe `70DFC6A1` 已支持 `XMX_LOWFPS_BACKOFF=0`，不用重编。或改 `lowfps_governor.h`：严重窗不再降 **level2(1x)**，封顶 level1(frames=2)（保留 `XMX_FPS_GUARD` 的 <12fps→1x）。本次数据里「bad 窗 19/22 是 1x」的根因就是 **1x 退避**：它不是省 CPU/GPU，而是把输出从 ~90–100 直接砍到 ~45–55。
2. `XMX_NPU_DEPTH=2` 很值得作为下一个默认候选（与 backoff=0 叠加再验）。
3. 优先级/queue priority/present 模式：本轮无证据，保持现状即可。
4. 未做：⑤ 自适应目标 90Hz（时间不够，且数据表明瓶颈是 pair 墙钟不是帧数；没有先做）。

---

## 1. 方法

- **真机**：用户 StellarBlade（`SB-Win64-Shipping`，`UnrealWindow`，1920×1080 全屏），installed 目录 `%LOCALAPPDATA%\xmx-framegen`（WGC 必须在 installed 目录跑；workspace 目录 WGC 0x80070005）。
- **每轮**：`tmp/sat/run_round.ps1` → 取 `tmp/gpu-bench.lock`（mkdir+owner.txt，测完 rmdir）→ 备份在 `tmp/sat/backup/`（= 原 exe 70DFC6A1 + 原 config）→ 装被测 exe、写 `fg=1` 的临时 config（其余同原 config：`mult=2 auto=1 capture=wgc lag=2`，present 可按轮改）→ 起进程 → **等 N 个完整 2s 窗**（数 `[lowfps] auto=` 行）→ 停 → 存日志 → **逐字节恢复 exe/config 并重启 idle 实例** → 释放锁。
- **env 显式清理**：`Start-Xmx` 先清掉继承的 `XMX_*` 再设本轮环境（曾出现 `XMX_LOG_VERBOSE` 从工具环境漏进子进程，见 §5）。
- **轮次**：每轮 12 窗 ≈ 30s（baseline1 9 窗、prio1 15 窗），紧邻 A/B 交替；分析脚本 `tmp/sat/analyze.py`（解析 `[main] 渲染` / `[perf]` / `[grab]` / `[pace]` / `[lowfps]` 每 2s 窗）。
- **指标**：bad 窗 = `out<80fps`；out 中位/min/max；`prevcopy`（[perf]）；`blk`=[pace] 阻塞 avg；drain 丢帧合计；`loop other`；`[lat]`；1x 窗 = `[lowfps] 本窗` 里出现 `1×`。
- **环境注意**：整段环境波动很大（00:11–00:21 明显坏：SB 85% GPU + xmx 15% neural；00:25 之后明显变好）。同一参数前后两轮可差 30fps，**只能看紧邻 A/B 不能只看均值**。每轮日志 `tmp/sat/logs/<tag>.log`、manifest `tmp/sat/manifest.tsv`。

### 1.1 全部轮次（按时间顺序）

| tag | exe | 本轮 env | 窗 | bad<80 | 1x窗 | out 中位 [min–max] | prevcopy 中/90 | blk 中位 | drop 合计 | lat 中位 | 结论 |
|---|---|---|---|---|---|---|---|---|---|---|---|
| base1 | 70DFC6A1 | 默认 | 9 | 5 | 4 | 56 [42–112] | 2.74/7.15 | 0.55 | 100 | 68 | 坏环境基线 |
| prio1 | sat CD0AFC8B | `XMX_PROC_PRIORITY=high;XMX_THREAD_PRIORITY=critical` | 15 | 11 | 10 | 54 [41–113] | 5.18/11.45 | 0.99 | 302 | 83 | ① 无收益 |
| queue1 | sat | `XMX_VK_QUEUE_PRIORITY=2`（verbose 泄漏污染） | 12 | 6 | 4 | 84 [49–112] | — | 0.21 | — | 71 | ② 参考（脏）|
| queue2 | sat | `XMX_VK_QUEUE_PRIORITY=2` | 12 | 9 | 7 | 60 [43–103] | 3.87/15.73 | 0.78 | 211 | 97 | ② 干净：无稳定收益 |
| **nobo1** | 70DFC6A1 | **`XMX_LOWFPS_BACKOFF=0`** | 12 | **0** | 0 | **92 [86–105]** | 4.78/5.42 | 0.34 | 199 | 73 | **⑤ 有效** |
| base2 | 70DFC6A1 | 默认 | 12 | **11** | 10 | **52 [41–102]** | 3.33/13.49 | 1.33 | 188 | 125 | 坏环境对照 |
| **nobo2** | 70DFC6A1 | **`XMX_LOWFPS_BACKOFF=0`** | 12 | **4** | 0 | **88 [40–109]** | 6.12/15.07 | 1.18 | 232 | 78 | **⑤ 复现**（40 是 131ms 单次大卡）|
| fifo1 | 70DFC6A1 | `present=fifo`（defer_present=1） | 12 | 0 | 0 | 111 [96–118] | 1.56/2.12 | 2.23 | 67 | 61 | 好环境 |
| base3 | 70DFC6A1 | 默认 immediate | 12 | 0 | 0 | 109 [87–118] | 1.40/2.24 | 0.25 | 73 | 56 | 好环境对照 |
| **depth2** | 70DFC6A1 | **`XMX_NPU_DEPTH=2`** | 12 | 0 | 0 | **118 [108–120]** | 0.16/0.26 | 0.20 | 15 | 33 | ④ 好环境有希望 |
| base4 | 70DFC6A1 | 默认（depth=3） | 12 | 0 | 0 | 112 [93–118] | 0.61/2.48 | 0.21 | 41 | 55 | 相邻对照 |

> nobo1 → base2 → nobo2 是同一坏环境里的 A-B-A：关退避时 0/12、4/12 bad；中间默认 11/12 bad。environment 的瞬时好坏只能靠这种紧邻对比吸收。

---

## 2. 头号发现：1x 压力退避 = bad 窗的制造机（⑤）

### 2.1 机制（来自日志逐窗）
默认（`XMX_LOWFPS_BACKOFF=1`）在坏环境里会进入 level2 = **1x 直通**，而 1x 并不更快：

- prio1 第 5 窗（2x，frames=2）：`out 85 fps | pair均 23.5 ms | steps 15.0 ms | drop 23/86` → 窗级 `win GPU 步骤慢` → **level=2**
- prio1 第 6 窗（1x，frames=1）：`out 41 fps | pair均 24.4 ms` → **pair 墙钟只差 0.9ms，输出直接 85→41**。
- base2 更典型：第 1 窗 2x `out 102`；第 2 窗源瞬时掉到 33fps → `win GPU 步骤慢 → level=2`；之后源回到 58–60fps，但 10 个窗里绝大多数停在 `1×`（out 41–54），只有零星 `1x+2x` 混窗才到 61。
- 反向（nobo2，关退避）：源瞬时掉到 36–43fps 时走 cadence **3 帧**，out 仍 **81/95**；一次 131ms 大卡只让一个窗到 40，下一窗 65，再下窗 109 —— **没有掉进 1x 坑**。

**为什么 1x 不省时间**：每对固定成本（WGC 拿帧/present 排队 + npuin/prevcopy/epoch；1x 时 `[perf]` 几乎只剩 `epoch 0.9ms`，但 `[pace]` 的 present 间隔 p50 17ms/p90 49ms、`呈现 31ms` 仍发生）远大于多合成一帧的边际成本。GPU 被游戏占满时，瓶颈是「每对要等 GPU/present 调度」，不是「多一帧」。于是 **1x = 白丢一半输出**。
（`XMX_FPS_GUARD`（真源<12fps → 1x）仍默认开着，nobo 轮里 guard=off 只因源没掉到 12 以下；关 backoff 不会关 guard。）

### 2.2 数字
| | 默认 backoff（坏环境：base1 5/9、base2 11/12、queue2 9/12）| `XMX_LOWFPS_BACKOFF=0`（nobo1 0/12、nobo2 4/12）|
|---|---|---|
| 窗数 | 33 | 24 |
| bad<80 | **25 (76%)** | **4 (17%)** |
| 1x 窗 / level2 | 21 / 13 | **0 / 0** |
| out 中位 | 52–60 | **88–92** |
| out min | 41 | 86（nobo1）/40（nobo2，单次 131ms 卡）|
| drop/2s | 11–18 | 17–19（更高但换来了输出帧）|
| prevcopy 中位 | 2.7–3.9 | 4.8–6.1 |

### 2.3 建议
- 不改代码：`XMX_LOWFPS_BACKOFF=0`（installed 70DFC6A1 已支持；保留 `XMX_LOWFPS_GUARD=1` 兜底真低帧）。
- 或改 `lowfps_governor.h` 的严重窗分支：`backoff_level` 上限 1（frames=2），不再降 `level2=1x`；`level2` 只留给 guard。
- 若担心旧螺旋：本轮 cadence 的 dt 已是真源 EMA（task-51 修），cap=4；nobo 轮里 3 帧对出现时也稳在 81–95，没有出现 4→6 张/对的放大。

---

## 3. 代码改动（全部默认关闭，env 开启）

### 3.1 `src/main.cpp`（+45 行，插在日志重定向之后 / PickAdapter 之前）
```
XMX_PROC_PRIORITY   = none(默认)|normal|above|high      → SetPriorityClass(GetCurrentProcess(), …)
XMX_THREAD_PRIORITY = none(默认)|normal|high|critical   → SetThreadPriority(GetCurrentThread(), …)（主循环就在 RunApp 当前线程）
```
日志：`[sat] 进程优先级(high) -> 已设置 (GetPriorityClass=0x80)` / `[sat] 主循环线程优先级(critical) -> 已设置`。
默认 `none` 不改任何东西 → 默认行为与 70DFC6A1 完全一致。

### 3.2 `src/vk_renderer.cpp`（`Renderer::CreateDevice`，+~70 行）
```
XMX_VK_QUEUE_PRIORITY = 0 off(默认) | 1 medium | 2 high | 3 realtime
```
- 枚举 device ext 找 `VK_KHR_global_priority`（Arc 140V 有，rev 1；同时有 VK_EXT_global_priority）；
- `vkGetPhysicalDeviceFeatures2` 查 `globalPriorityQuery`；`vkGetPhysicalDeviceQueueFamilyProperties2` + `VkQueueFamilyGlobalPriorityPropertiesKHR` 查支持列表（实测 `[LOW MEDIUM HIGH REALTIME]`）；
- 选 `≤请求` 的最高可用值 → `VkDeviceQueueGlobalPriorityCreateInfoKHR.globalPriority` 挂到 `VkDeviceQueueCreateInfo.pNext`；`VkPhysicalDeviceGlobalPriorityQueryFeaturesKHR.globalPriorityQuery=TRUE` 挂到 pNext 链尾（cm→f16→query）；
- 失败回退：不支持/feature=false → 普通队列；`vkCreateDevice` 拒绝 → 去掉扩展和 pNext 重试一次。
- 日志：`[vk] queue 全局优先级: 支持=[LOW MEDIUM HIGH REALTIME ] 请求=2 → 使用=HIGH (ext=VK_KHR_global_priority, feature=1)`。

### 3.3 未改
present 模式、swapchain 张数、NPU depth、governor 均未改（现成 config/env 即可调）。

---

## 4. 各项细节

### ① 进程/线程优先级（无效）
- env 生效确认：prio1 log `[sat] 进程优先级(high) -> 已设置 (GetPriorityClass=0x80)`、`[sat] 主循环线程优先级(critical) -> 已设置`。
- 15 窗：bad 11、out 中位 54 [41–113]、1x 10、drop 302、blk 0.99、loop-other 19。
- 同段 base1（9 窗）：bad 5、中位 56 [42–112]、1x 4、drop 100、blk 0.55。
- 没看到 `loop other` 降低（19 vs 20ms），也没看到 out 改善。可能 HIGH/TIME_CRITICAL 抢了游戏渲染线程的反效果无法排除（环境在变差），故 **判无收益，不默认开**。
- 注：整进程 HIGH 也会抬高 WGC 回调等线程；若将来再试，只抬主线程（`XMX_THREAD_PRIORITY=critical` 单独）更稳。

### ② Vulkan queue 全局优先级（无稳定收益）
- 支持确认：`[vk] queue 全局优先级: 支持=[LOW MEDIUM HIGH REALTIME ] 请求=2 → 使用=HIGH (ext=VK_KHR_global_priority, feature=1)`；vkCreateDevice 成功。
- queue2（干净 env，12 窗）：bad 9、中位 60 [43–103]、1x 7、prevcopy 3.87/15.73、blk 0.78、drop 211。
- 相邻 base2 默认：bad 11、中位 52 [41–102]、1x 10；base1：5/9、56 → **落在基线噪声里**。
- queue1（12 窗，**被 XMX_LOG_VERBOSE 泄漏污染**，drop/loop 字段解析不到）：bad 6、中位 84 [49–112]；且 `prevcopy` 全 0.00（原因未查清，勿引用该轮 prevcopy）。仅作参考。
- 结论：可用但无证据 → 默认 off。若后续 GPU 排队仍是瓶颈，可再配 depth=2 复测。

### ③ present 模式（mailbox 不支持；immediate≈fifo）
- `[vk] 支持的 present modes: IMMEDIATE,FIFO`（`mailbox 支持=0`）→ **mailbox 这条在这块 surface/驱动上不存在**（WSI 不给）。
- 好环境同场：fifo1 `0/12 bad`、中位 **111** [96–118]、lat 61、blk 2.23、drop 67；immediate base3 `0/12`、109 [87–118]、lat 56、blk 0.25、drop 73；base4 `0/12`、112 [93–118]、lat 55、drop 41。
  → 输出/延迟没差；fifo 下 `[ifnet-npu] defer_present=1`、blk 2.23 vs 0.25（FIFO 本来 present 阻塞，但 defer 把它藏进 infer 窗口）；`loop other` fifo 169ms vs immediate 10–18ms —— 说明 FIFO 下主循环等 present 的分布变了，但 out 没变。
- 坏环境（base1/2、queue2）只测了 immediate：都 bad。**没有坏环境下 fifo 的数据**（环境 00:25 后突然变好，来不及倒回去测）。
- 结论：不能支持「换 fifo/mailbox 改善 bad 窗」；mailbox 不可用。

### ④ NPU depth=2（好环境单轮 promising）
- 日志确认：`[ifnet-npu] 异步流水线: 开启（depth=2, lag=2）`。
- depth2：0/12 bad，out **118 [108–120]**，lat **33** [max 146]，drop 15，prevcopy 0.16/0.26，blk 0.20，CB1wait 0.00。
- 相邻 depth3：base3 0/12、109 [87–118]、lat 56、drop 73、prevcopy 1.40；base4 0/12、112 [93–118]、lat 55、drop 41、prevcopy 0.61。
- 机理：少一个在途 pair → 队列里少一份我们自己的 GPU 工作/少等一对（lat −22ms 正好约 1 对 16.7ms + 抖动）；CB1wait 仍 0。
- **只测了 1 轮好环境**（30s），没在坏环境验证；之前版本（v6/v9）曾因吞吐选 depth=3，建议再交替 A/B 2 轮、并看 bad 环境是否 CB1wait 上升。

### ⑤ 自适应目标 90Hz（未做）
时间不够。且数据指向瓶颈是「每对墙钟（present/WGC 排队）」而不是帧数：2x→1x 少一帧 pair 时间不变。降目标到 90（1.5x）省不了 pair 成本，预计无益。建议先做 ⑤（backoff=0）。

### ⑥ timeBeginPeriod(1)
已在：`main.cpp:1211-1220` `LoadLibraryW("winmm.dll")` + `GetProcAddress("timeBeginPeriod")` + `fn(1)`。无需加（也未见 `timeEndPeriod`，进程退出即释放）。

---

## 5. 坑/限制

1. **XMX_LOG_VERBOSE 泄漏**：queue1 轮启动后日志带 `[capture]/[fence]/[loop2]/[loop2]` 全量（`LogVerbose()=true`），同时该轮 `prevcopy` 全 0.00，原因未定位。之后已在 `run_round.ps1` 的启动处**清掉继承的 `XMX_*`**，queue2 起日志恢复默认 6 行/窗、prevcopy 有值。**queue1 的 prevcopy/drop/loop 数据不可用**（本报告表格已标 —）。
2. **环境漂移大**：00:11–00:21 坏（SB 85% GPU、pair 20–35ms、drain 丢 14–24/窗），00:25 后好（pair 16–18ms、drain 0–6/窗）。跨时段比较不可靠；本报告的强结论只用紧邻 A/B（nobo1→base2→nobo2）。
3. **短样**：每轮 12 窗（~28–30s）± 单个 100–1000ms 卡顿就能造 1 个 bad 窗（nobo2 的 40fps 就是一例 131ms present 卡）。要定默认请 `--repeat` 多轮。
4. **优先级、queue 优先级、depth=2 均未做多轮**（时间）；priority 只测了 HIGH+CRITICAL 组合一轮（没分开测）。
5. **`XMX_LOWFPS_BACKOFF=0` 未跑重放/selftest 组合**：它只是 env 关掉退避；`--lowfps-selftest` 默认路径 PASS 已验证，但「关退避 + 62328 螺旋重放」没单独验。
6. 测的是「用户当前 SB 1080p 场景」的单一场；其它场景/游戏需再验。

---

## 6. 复现 / 产物（都在 `xmx-framegen-sat/` 或 `tmp/sat/`）

```powershell
# 构建（增量：只重编 main.cpp + vk_renderer.cpp，复用 main 的 build 对象）
powershell -File tmp\sat\inc_build.ps1
# 单轮：取锁→装 exe+fg=1 config→跑 N 窗→存日志→逐字节恢复→重启 idle→放锁
powershell -File tmp\sat\run_round.ps1 -Tag nobo1 -Present immediate `
  -EnvSpec "XMX_LOWFPS_AUTO=1;XMX_LOWFPS_BACKOFF=0" `
  -ExePath <70DFC6A1 或 xmx-framegen-sat\xmx_framegen.exe> -Windows 12
# 汇总
py310\python\python.exe tmp\sat\analyze.py base1 prio1 queue1 queue2 nobo1 base2 nobo2 fifo1 base3 depth2 base4
```
- `SAT_OPT.diff`：main→sat（`patch -p1` 在 main 副本里应用，或只拷 `src/main.cpp`、`src/vk_renderer.cpp`）。
- `tmp/sat/logs/*.log`：11 轮原始日志；`tmp/sat/manifest.tsv`（tag/present/env/exe hash/窗数/耗时/restore ok）。
- `tmp/sat/analyze.py`（解析+汇总）、`run_round.ps1`（installed 真机驱动）、`inc_build.ps1`、`build1.log`。
- 备份：`tmp/sat/backup/installed.exe`（70DFC6A1）、`installed.ini`（7EC6D03A…）。
- **最终 installed**：exe `70DFC6A1…`、config `7EC6D03A…1498`（逐字节 = 备份）；idle 进程（fg=0）在跑；lock 已释放。
