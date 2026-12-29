# xmx-framegen

用 Intel Arc 的 **XMX（Xe Matrix Extensions，走 Vulkan cooperative matrix）** + **Intel NPU 的 IFRNet 学习型插帧** 给任意窗口化的游戏做 **2x~4x 帧生成** 的独立小工具。

不注入 DLL，不碰游戏进程，不需要游戏本身支持任何 SDK。

## 项目速览（GitHub 首页版）

**xmx-framegen** 在 Windows 上抓取当前窗口化游戏画面，用 Intel Arc 的 XMX 矩阵单元（Vulkan cooperative matrix）与 Intel NPU（OpenVINO 上的 RIFE / IFRNet 学习型光流）生成中间帧，再通过置顶、点击穿透的覆盖层输出到 120Hz 屏幕。

| 项 | 说明 |
|---|---|
| 平台 | Windows 10 2004+；游戏须为**无边框窗口化** |
| 硬件 | Intel Arc（Xe2，`VK_KHR_cooperative_matrix`）+ Intel AI Boost NPU + 120Hz 及以上屏幕（60Hz 上插帧无意义） |
| 默认后端 | RIFE-NPU（RIFE 4.15 lite flow-only，160×288 流场网格，OpenVINO 2026.5.1，NPU f16） |
| 可选后端 | `XMX_FG_BACKEND=ifnet_npu`（IFRNet NPU）、RIFE GPU、XMX 块匹配（`--no-ifnet`）、GPU IFRNet（`--no-npu`） |
| 当前版本 | v11.12（2026-12-21）；exe SHA256 `B44A9166…34190A` |
| 代码 | C++（MinGW-w64）+ 12 个 GLSL 着色器，约 1.1 万行 |
| 许可 | 尚未添加 LICENSE |

### 实测数据（摘录，完整见下方 §一）
- 绝区零 1080p：输出 ~117fps、`[lat]` ~38.5ms（224×128 流场 / depth2 配置）
- 2x pacing：present 间隔 p90 34.3 → 19.4ms，`[lat]` 64 → 56.5ms；启动 t90 18.8s → 3.45s
- 1x / 原生直通：60.16fps、477/477 显示（v11.12）
- 已知不足：1080p 满载下稳定 60→120 尚未做到；延迟高于原生；3x/4x 未充分验证

### 快速开始
1. 到本仓库的 **Releases** 下载 `xmx-framegen-v11.12.zip` 并解压（exe、OpenVINO 运行时 DLL、权重都在包里；仓库只收源码与权重）。
2. 双击 `install.cmd` 安装到 `%LOCALAPPDATA%\xmx-framegen`（会建桌面快捷方式、可选开机自启）。
3. 游戏设为**无边框窗口化**；`config.ini` 里 `capture=wgc`、`window=<标题或进程名>`、`mult=2`（默认 `auto=1` 会自动跟随前台游戏窗口）。
4. 热键：`Ctrl+Alt+F` 开关插帧、`Ctrl+Alt+S` 监控面板、`Ctrl+Alt+Q` 退出。

详细用法、配置项与故障排查见 [使用说明.md](使用说明.md)（这是 v11.4 时期的用户文档，以 §一 为最新状态）。

### 从源码构建
```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\check-env.ps1   # 可选：环境自检
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\build-mingw.ps1  # 唯一构建入口
```
- 工具链：`xmx-framegen-cs/vendor/` 下的 MinGW-w64 g++ 16.2、Vulkan SDK glslc、Vulkan headers 与 `libvulkan-1.a`（不在本仓库内，见 [ENVIRONMENT.md](ENVIRONMENT.md)）；OpenVINO 头文件在 `openvino/include`；Python 3.10。
- 运行时需要 `openvino/` 的 DLL 与 `weights/`，见 Release 包。

### 目录结构
| 路径 | 内容 |
|---|---|
| `src/` | `main.cpp`（主循环/配置）、`vk_renderer.*`、`wgc_capture.*`、`capture.*`、`ifnet_npu.*`、`rife_gpu.*` 等 |
| `shaders/` | `interp.vert/.frag`、`flow*.comp`、`ifnet_*.comp`、`refine_xmx.comp` 等 12 个着色器 |
| `weights/gpu/` | RIFE 4.15 lite flow-only 的 OpenVINO IR，4 档流场网格（96×160 … 192×320） |
| `openvino/include/` | OpenVINO C 头文件（仅构建期用） |
| `docs/` | [IFRNET.md](docs/IFRNET.md) 等专题文档；[docs/README.md](docs/README.md) 是文档地图 |
| 顶层 `*.md` / `*.diff` | 逐次实验报告与改动补丁（开发日志，最新在最前） |
| `build-mingw.ps1` 等 | 构建 / 自检 / NPU 数值自测脚本 |
| `V11_VERIFY_data/` | v11 验证数据 |

### 文档导航
- **当前状态 / 完整版本卡**：下方 §一（逐日追加，最新在最前，**唯一「当前」入口**）
- [使用说明.md](使用说明.md)：面向用户的使用说明
- [docs/README.md](docs/README.md)：文档地图与推荐阅读顺序
- [ENVIRONMENT.md](ENVIRONMENT.md)：本机环境与工具链
- 注：文中提到的 `release/`、`openvino/*.dll`、`xmx_framegen.exe` 不在 git 仓库中，统一由 Releases 提供。

---

## 一、先看结论（当前 = v10 = v9 简化版，2026-12-17）

**当前 exe：xmx_framegen.exe SHA256 B44A9166…34190A（main = installed = release，1,606,107 B；2026-12-21 03:06 **v11.12**：1x（guard_force / 手动 mult=1）也走原生直出（隐藏 overlay、停 Grab/present）→ 60.16fps、477/477 显示，修掉 1x 掉帧/闪动。上一版 261E566D…B94C v11.11：2x pacing（present worker 等 due：p90 34.3→19.4ms、lat 64→56.5ms）+ 启动快路（启动 depth1 慢→直接 depth3：t90 18.8s→3.45s）。上一版 BA2A95B0…7A7C v11.10：3x 闪动/延迟：T_PAIR 默认开 + 3X_CEIL=90（2×src≥90→固定2x，<45→分数节拍）+ fast response + srcpause grace 挡 depth3 的修复。上一版 FF7D1706…22CC3 v11.9：RE9 游戏内菜单/源暂停不再误触退避 → 关菜单后 1–2 窗回 100+fps 不卡死（`MENU_FIX.md`）。上一版 BF2E1CCE…193D v11.8：flow 网格默认 160×288（+2.18 dB，NPU 1.37×）+ rife 常数先验 mask 0.58（+0.72 dB，零成本）。上一版 A63E0310…E5E1 v11.7：等价 shader 优化（mask odds 去 log/exp + UI guard 4 邻域 fetch 挪到 wd 门后）→ xmx3D 4.40→3.74（−0.66pt/−15%）、out/lat 不变。上一版 8F04FFE8…BFA7 v11.6：depth3 自适应后把 `bo_win_steps_ms` 14→25（depth3 的 `[perf]` steps 14–15ms 是正常值，旧阈值每 ~15s 误触 level2 原生直通）→ out 99.6→107.8、最低窗 104、0 退避。上一版 28CDFA00…2DB5 v11.5：RE9 GPU-bound 自适应 depth：depth1 短探测失败 → 自动 `set_npu_async_depth(3)` 再试 → 2x 回来（out 中位 103fps、CB1wait 1.4ms）；默认仍 depth1 zero。上一版 ED5AD81B…16EF v11.4：回前台(focus resume)也保留 GPU 饱和退避（原来 focus_reset_runtime 清成 level0 → alt-tab 回来重新硬插 2x → 20fps 约 2s 的「卡住」）。前一版 5582DBA7…064C v11.3：RE9 退避改「原生直出」（level2 隐藏 overlay、停 Grab/RenderPair/present，游戏自己上屏）+ 短探测（hold 到期只试一对 2x，pair_wall>25ms 立刻回退）。前一版 5BCD657A…360C v11.2：RE9 掉档修复——GPU-bound 时默认开 backoff 优雅降到 1x（55fps）、1x 保持指数 2.5→5→10→20s、NPU keep-alive（防 497ms 冷启动）、软复位保留退避。前一版 80B129BA…4F70 v11.1 UI 守卫默认开；949B5E6A…B0C2 v11.0：**默认 = RIFE-NPU 低延迟**（RIFE 4.15 lite flow-only 128×256，NPU f16+NPU_TURBO，XMX_LAT_PRESET=zero = lag1/depth1，WGC 零拷贝 → [lat] 7.2ms；旧 IFRNet 用 XMX_FG_BACKEND=ifnet_npu 回退））。** 前一版 `A4813FD6…220D`（13:35 v10.15 失焦暂停+present-stall watchdog）、`375B78C0…10CC`（13:05 v10.14 224×128/depth2 + 采集 EMA 面板）、`592189D7…3E0C`（12:40 v10.13 pool 自愈）、`8EB40B13…6547`（12:20 v10.12 early_mean）、`8DB410D6…E303`（11:35 v10.11 low-overhead capture）、`198F66D8…DFAB`（11:05 present-queue）、`EA224176…701A`（10:30 v10.10 分数节拍）、`E47574A4…A30B`（09:40 v10.9 present worker + 176×96）、`B9FA39DC…C12EFE`（v10.8）、`5A2B8706…5680`（v10.7）、旧 `6112559C…798F`（含 P0）。
v10 = v9 + **代码简化**（净 −311 行 17,181→16,870；env **27→11**（v10.2–v10.7 低帧/诊断又扩回 **22**，全表见 §八）；默认日志 5 行/2s = −68% 行/−66% 字节，`XMX_LOG_VERBOSE=1` 看明细；删 sync-NPU MVP / t_mode 1/2 / 死 API；修 `WgcCapture::Shutdown` 不清 `size_changed_`；日志误名修；**行为不变**，见 `SIMPLIFY_CODE.md`）。
**2026-12-17 晚追加（v10.1，同 hash 线）**：`window=` 匹配扩展到**类名/进程名**（Unity 游戏窗口标题常为空，如绝区零 `zenlesszonezero.exe`）；**`auto=1`（默认）自动跟随前景游戏窗口**——0.5s 巡检、前景候选稳定 ≥1s 才切（排除 Chrome_WidgetWin / DeepSeek Harness / explorer / steam 等 + 面积 ≥屏 60% 或全屏），切后复用 resize 重建（~1.8–1.9s）；目标关掉/最小化后自动重选；`XMX_AUTO_TARGET=0` 或 config `auto=0` 关；`window=` 变成初始提示。见 `AUTO_TARGET.md`。
**2026-12-17 深夜追加（v10.2）**：**低帧自适应分数节拍**（`LOWFPS_CADENCE.md`）——按本对真实 dt 用 Bresenham：`acc+=dt/D; n=clamp(floor(acc),2,6)`（D=8.33ms@120Hz）→ 60→2（不变）、50→2/3、40→3、30→4、25→4/5、20→6；t_i=i·D/dt 对齐显示槽；`kMaxPresentFrames` 4→6；**guard 默认关**（`XMX_FPS_GUARD=1` 才开 8/12+2s）。实测 60fps 回归 119fps/`[lat]` 49.1；旧 v10 源 42–46→96–101fps → 新 39–44→**117–120fps**；加载 8fps→6x 41–59fps；低帧 `[lat]` 58–67→86ms（多 present 进 FIFO）。`XMX_LOWFPS_AUTO=0` 回旧。
**2026-12-17 深夜追加（v10.3，`LOWFPS_FIX.md`）**：v10.2 的 4–6 帧在 GPU 饱和时会正反馈崩（StellarBlade 1080p：源读数被 drain 拉低→4–6 倍→present 阻塞 49→758→1516ms→输出 12–25fps）。修复：**真源到达 EMA**（drain 丢的帧也回时间戳；cadence 不再用 span dt）、**压力退避**（掉队→frames=2→1x，2.5s 迟滞、逐级恢复）、**guard 默认开**（真源 <12 2s→1x，≥18 2s→恢复）、`kMaxPresentFrames` 回 **4**、真源分档 cap（≥30→4、22–30→3、<22→2）、近 2x 区固定 2 帧+滞回；`XMX_LOWFPS_AUTO=0` / `XMX_LOWFPS_CAP=2..4` / `XMX_LOWFPS_BACKOFF=0`。注：StellarBlade 1080p 游戏自身就占 ~88–90% GPU（+DWM/xmx/DSH ≈ 97%），**`present=immediate` 实测明显更稳**（58→116、50→100、55.8→112；FIFO 时曾掉到 32–51 1x），但仍偶有 dips；1282×759 更稳。
**2026-12-18 凌晨追加（v10.4，`SAT_OPT.md` + `GPUWORK_OPT.md`）**：StellarBlade 1080p GPU 饱和（~96%）下的三连优化——① **`XMX_PREV_DIRECT`（默认开）删掉 `prevcopy`**：uPrev 直接绑上一对 WGC 纹理（rel 保活）→ xmx 3D GPU **4.17%→2.87%（−31%）**、prevcopy 3.4→0ms（数值逐位一致；`=0` 回旧）；② **压力退避默认关**（`XMX_LOWFPS_BACKOFF=1` 才开）——实测 1x 不省时间（pair 23.5→24.4ms）只把输出砍半（85→41），**bad 窗是退避自己造成的**：默认 3 轮 bad 5/9、11/12、9/12（out 中位 52–60）→ 关掉 0/12、4/12（out 88–92、1x 窗 0）；<12fps guard 仍开；③ **`XMX_NPU_DEPTH`**：轻载时曾把默认 3→2（out 110 / bad 0/22 / `[lat]` 45）；**但重载（GPU 98% 饱和）重测：depth2 中位 ~80（45–110 抖）→ depth3 中位 95 / min 73 / bad 1/23；depth4 中位 60 / bad 12/14 → 默认改回 3**。最终默认（immediate+backoff off+depth3+prevcopy direct）重载 27 窗：**median 95、min 60、bad<80 2**（轻载 24 窗曾 median 110 / bad 0）。进程/线程优先级、Vulkan queue HIGH 实测无收益（env 保留）；mailbox 该 surface 不支持。
**2026-12-18 晚追加（v10.5，`TOGGLE_FIX.md` + rel-fix）**：两个真 bug——① **toggle 卡死 = WGC 零拷贝帧池泄漏**（`插帧 关闭` 时 `pending[]=false` 但已 Grab 未渲染的 `frame_tex[c]` 没人 `ReleaseTexture` → 每次关闭漏 1 张；池 10 张、稳态占 3 张 → **第 7 次关闭耗尽** → GrabTexture 永远 false → 主循环 Sleep(1) 空转、日志停/CPU 静/overlay 旧帧）。修：toggle 清 pending 前逐个 `ReleaseTexture`（+清 frame_tex/frame_src_ts）、`held_count()` 池耗尽告警、`XMX_TOGGLE_TEST_AT=秒,…` 测试钩子；② **「帧稳不住」直接原因 = `rel_n>=4` 强制回收块的隐藏等待**：`WaitFence+while(!TryRetirePresent) Sleep(0)` 未计进 [loop other]，饱和态 48–70 次/2s × ~20ms = **1160ms/2s（loop other 900–1500）** → pair 变 25–30ms → 30–45fps 正反馈。修：**rel 4→8 + WGC 帧池 10→12（后者是 P0 根源，v10.6 已回滚为 10）**。实测（重载）：**loop other 900–1500→3–5ms、`[main] 渲染` median 114（145 窗），<80 的仍 20 窗**（数据出处 `TOGGLE_FIX.md` §追加1；npuin 6–20ms 为游戏占 ~90% GPU 的残留争用）；残留 dips 55–77 是 npuin 5–10ms。**20:19 再加 rel 兜底加固（`REL_FIX.diff`，hash 6112559C）**：`rel_n>=8` 时先找**已可立即 `TryRetirePresent`** 的非 pin 条目（非阻塞、不 WaitFence），全在途才退回旧阻塞兜底 + `[rel]` 限频日志；重跑事故重放 18 toggles → 归还 9/历史重置 9、渲染 110–113fps；22s 饱和窗 out min 95/med 112、loop other 0–7ms（一次 48）；两个 selftest PASS。`XMX_PREV_DIRECT` 默认开、depth 3、immediate。
**2026-12-18 深夜追加（v10.6，`pool-10-hotfix`）**：代码审查发现 v10.5 rel-fix 的「WGC 池 10→12」只扩了 WGC 侧——渲染器只导入 `Capture::kSlots=10` 张（`vk_renderer.cpp:1387` clamp；日志「已导入抓屏纹理 x10」），`GrabTexture` 返回 idx 10/11 时 `SetSlotTexture/SetSlotPrevTexture` **静默跳过** → 该对沿用已归还 WGC 的 stale 纹理 = 偶发错帧/残影（约 2/12 grab，fps 不变所以当天复测没暴露）。修法：`kMaxTex` 回 **10**（**保留** rel 4→8 + 非阻塞回收——涨帧率主体是这两个，池 12 的「余量」在 Vulkan 侧本来就是 0，实测 held 1–4）；两处绑定加一次性越界告警日志；「kMaxTex ≤ kSlots」约束写死进 `wgc_capture.h` 注释。新 exe `EB9691DA…AB7E00`（22:32），cadence/lowfps selftest 双 PASS（fails=0，exit 0）。**未做**：游戏内错帧 A/B 与 toggle 重放复测（需 GPU 空闲 + 真游戏）、release/ 与 installed 切换。
**2026-12-18 深夜追加（v10.7，`TOGGLE_FIX.md` §追加）**：评审后的一批结构性修复（不改算法）——① **槽数唯一真相**：`kCaptureSlots`（common.h）派生 `Capture::kSlots`/`kPipelineSlots`/`WgcCapture::kMaxTex`，P0 从此不可复发，`FillCaptureCfg` 加回归哨兵日志；② **P1×2 修复**：rebuild 失败不再 `break` 退进程 → 主循环顶部**指数退避重试门**（1→8s、12 次才放弃，期间热键/消息泵照常）；所有无界忙等封顶（`WaitFence` 3s、槽 r present spin 1s、rel 阻塞兜底 3.5s → 超时按 stall 调度重建，宁错帧不卡死）；③ **`prev_image_` 10×8MB≈83MB 改懒分配**（`XMX_PREV_DIRECT` 默认开时完全不占；拷贝路径首次用时按槽建+补挂 desc binding 0）；④ **OpenVINO CACHE_DIR**：`weights\npu\ov-cache`，启动/resize/切窗重复 compile 命中缓存（预期 1.5–1.8s→~0.2–0.5s，首跑不变）。exe `9FB8629D…7F4F`（1,449,552 B，22:49），双 selftest PASS（exit 0）；构建脚本增量化（build-opt，不改变产物）。
**2026-12-19 凌晨追加（v10.8，`QRES_INTEGRATE.md` + `QRES_EVAL.md` + `QEDGE_SIM.md`）**：**「准星/人物边缘闪动」** 的根因 = NPU 流场只有 112×64（1080p 下 1 texel≈17px，2px 准星细线根本进不了网格）→ 两路并行验证后**采用模型侧**：
  - **NPU 流场上 112×64 → 224×128**（`XMX_NPU_TIER=112x64|176x96|224x128`，默认 **224x128**；`XMX_NPU_MODEL=` 可指路径；缺模型/168x96 → 回退 112）。**离屏 PSNR（3 case 均值）**：整幅 31.25→**38.70**（+7.45）、边缘加权 21.63→**28.90**（+7.27）、准星 case cross53 边缘 13.05→**21.23**（+8.18）；176×96：**+4.24/+4.73**（4.76ms）。NPU 纯 infer：112 2.95 / 176 4.76 / 224 6.46ms（本机游戏负载下 7.05/7.28/8.8）；neural 占用 12.7→40%；live 25s×（GPU 87%）：224 vs 112 `[lat]` +0.7~2.8ms、输出 fps 在噪声内（94–98 vs 96.5），**建议默认 224（画质优先）**、帧率优先切 176。
  - 集成：NPU 流网格 runtime 化（`IfnetNpu::Init(w,h)` + `Renderer::flow_nw_/flow_nh_`；GPU ifnet 回退仍固定 112×64）；`npuin`/`npuout` 按 NW/NH 动态（shader 未改）；3 档权重在 `weights\npu\ifrnet_out4_*.xml/.bin` + ov-cache；`app out4 vs OV-CPU f32` maxabs 0.00329/0.00697/0.01154。
  - **qedge（合成侧边缘感知/HUD 保护）未采用**：仿真 PSNR −0.14dB（边缘 −0.18），HUD 判据 `g≥0.5` 恒真 → 误放行（roll85 新增白点）；最佳 RES-only 仅 +0.03dB → 不合并（改动仅在 `xmx-framegen-qedge` 副本）。数值：`QEDGE_SIM.md`、`QRES_EVAL.md`。embt/t 条件化：权重列全 0，改 t 输出 maxdiff=0 → 需重训，未做。
**2026-12-19 上午追加（v10.9，`PRESENT_WORKER.md` + `tmp/lat-matrix/LATENCY_MATRIX.md`）**：用户方向改为**降延迟 + 提流畅度** →
  - **present worker 线程**（`XMX_PRESENT_WORKER=1` 默认；`=0` 回旧）：`vkQueuePresentKHR` 移出主循环（present 请求 deque，`queue_mu_` 串行 submit/acquire/present，acquire timeout=0 轮询；`present_worker_done_` 门防提前复用；Shutdown/Reset 先排空+join）。worker 开 → **defer 默认 0**（`XMX_NPU_DEFER_PRESENT` 可覆盖）。
    实测（224 fifo 重载 3 对交错）：**主线程 present 阻塞 3.01→0.00ms、presblk 6.05→0**、worker 阻塞 3.63、等锁 0.68；out 94.5→93.0（噪声内）、**CV 9.9→7.9%**；真显估 96.4→**83.9**（−12.5ms，FIFO 无撕裂）；toggle/rebuild 已测不崩。
  - **默认 NPU 档 224×128 → 176×96**（`XMX_NPU_TIER=224x128` 可切回画质优先）；**config 保持 `present=fifo`**。依据（`LATENCY_MATRIX.md`，28 run/13 组合/275 窗）：8a = 176/d3/immediate 真显 95.1→75.0（−20.1ms）、CV 6.7→5.6%、<90 10%、bad<80 0、out 94.5；**FIFO 无撕裂最佳 = 176 d3 fifo defer0（worker 开）≈81.9–83.9ms**；depth2 全线掉流畅度（8c 57.6ms 但 <90 42%）。队列数据：`[lat]` 76.06(224 fifo)→75.00(8a)、infer 8.9→6.6、presblk 6.09→0、epoch 3.19→6.93、pace 阻塞 3.04→0.78。**不要**：depth2 / defer0+depth2。lag=1 更差（Qwen 实测 out 110→95）不做。
  - **⚠ immediate 实测不可用（2026-12-19 09:52 用户反馈「体感上插帧没生效」）**：immediate 下同一对的两帧 present 间隔 **p50 0.37ms**（背靠背、不等 vsync）→ 第 1 帧还没扫到就被第 2 帧盖掉 → 实际只显示 ~60fps（计数器仍报「2x 110」）。**必须用 FIFO**（两帧排到相邻 vblank）。已切回 `present=fifo`（worker 仍在 → defer=0，延迟约 −12ms、无撕裂）。当前实机 FIFO+worker+176：median 110、min 102、`[lat]` 57.7。
**2026-12-19 10:30 追加（v10.10，`PACE_SMOOTH.md`）**：用户反馈「帧节奏不够平滑，偶尔有一两帧卡手」。诊断：源 50–60（中位 55.5）→ 2x=110 而屏 120；`lowfps_cadence.h:68` `ratio<2.5` 把 **48–60 硬编码固定 2 帧**（防 60 边缘凑 3 帧）→ 55fps 时 18.2ms 只填 2 个 vblank → 空槽；另 `[pace]` max 中位 43.7ms（≈5 vblank 空洞，多伴 drain）。修：`Step` 加 `fixed2_min_fps`（默认 **59.5**，env `XMX_PACE_FRAC_MIN_FPS`；`=0` 回旧）——**只有 EMA≥59.5 固定 2 帧；48–59.5 走 Bresenham 2/3**（55→2.14 帧/对 → 117.5）；governor frac 滞回 enter 59.5/exit 60.0；`XMX_PACE_HEADROOM` 0.98；selftest 加用例；`[pace]` 增 `>20ms` 字段。
  - A/B（同场 25s×2，源 54.4）：out 98.8→**103.6**（+4.8%，到达率归一 0.917→0.971）、frames avg 2.010→2.177、>20ms **10.07→8.74%**、>40ms 1.42→1.16%、空槽 21.2→16.4/s、presblk 0、退避 0。**60fps 无退化**（600 对全 2；3 帧最早 dt=17.27ms）。
  - 但同一 exe 在 57–60 源/GPU 更满载时 A/B：frac on vs off = 109 vs 109（同）；**pair/src 掉到 ~0.91**（drain ~8 帧/2s、worker 阻塞 4–5ms、等锁 ~2ms）→ 只要 GPU 满载，target-120 的收益被 FIFO 背压吃掉。**immediate 已证不可用（体感 60）** → config 仍 `present=fifo`。要再平滑需降 GPU 负载（降分辨率/画质）或更深改造（present 独立 queue / queue_mu_ 争用）。
**2026-12-19 11:05–11:35 追加（v10.11：`PRESENT_QUEUE.md` + `CAPTURE_EFF.md`）**：用户「采集还是很不稳定 → 重构更高效/低开销采集 / XMX 做采集？」。
  - **present 独立 queue**（`XMX_PRESENT_QUEUE=1` 默认）：family0 graphics/compute queueCount=1 不够 → 用 **family1（compute-only, queueCount=4, surface present=yes）的 queue0** 给 worker 做 `vkQueuePresentKHR`；swapchain 改 `SHARING_MODE_CONCURRENT {fam0,fam1}`；`swapchain_mu_` 串 acquire↔present；`queue_mu_` 只剩 submit。A/B ABBA 30s×4：**等锁 5.45→0.00 ms/对**（新增等交换链锁 1.86）、**渲染 47.75→49.80fps（+4.3%, p=.010）**、out 103.48→**107.00**（+3.4%, p=.018）、out/源 1.885→1.994、**drain 13.59→10.50/窗（−22.7%, p=.007）**、`[lat]` 80.5→74.4、单帧 14.54→10.83。
  - **低开销采集**（`XMX_WGC_EVENT=1` 默认：手写 4 槽 WinRT delegate `FrameArrived`→SetEvent + `MsgWaitForMultipleObjectsEx` 替 `Sleep(1)`；`XMX_WGC_FENCE_BATCH=3` 默认：每 3 次 Grab 才 `q->Signal` 一次）。`[loop2-pair]` 实测采集 3.39ms/对里 **qsignal 3.21（95%）**、try .012、drain .156、COM ~.002、WaitCopy 0.000。ABBA 8×30s：**grab+copy 3.06→1.72 ms/对（−44%, p=.0005）**、qsignal 105→53.6/窗、iter −2.0%、`[lat]` 68.0→65.3（−3.9%）、fps 52.31→53.30（+1.9%）、out 113.05→113.42/drain 4.98→4.58（ns）。
  - **XMX 做采集：不** —— WGC 是 composite/copy；唯一矩阵味 npuin 下采样已在 GPU compute；采集 95% 是 D3D12 Signal API（非算力）；GPU 96% 满 → 换引擎只是同一 die 抢资源。**缩采探针（未合）**：WGC frame pool 1280×720/960×540 可行（零拷贝正常）→ fps 54.7/56.7、lat 66.1/61.3、drain 3.6/2.8、画质未评。
  - 合并后实机（8DB410D6，10 窗）：113–116、median **114**、min 109、src 55.5、`[lat]` 65.5。
**2026-12-19 12:20 追加（v10.12，Frayxel 借鉴：`FRAYXEL_MEANCAND.md` + `tmp/frayxel-eval/README.md` + `FRAYXEL_HUD.md`）**：用户给了开源项目 [shiquc/Frayxel-Frame-Generation](https://github.com/shiquc/Frayxel-Frame-Generation)（GPU 分层块匹配双向光流 + 三候选 [warpA/warpB/原图均值] + 121 参数融合 + 白色 HUD 规则 + Canny 边缘 MAE）。三路试验：
  - **新建 14 case 合成评测集**（`tmp\frayxel-eval\`：pan/rotate/zoom/多速前景/细杆/文字/白&红准星/遮挡/粒子/快速转向；解析 GT 640×480）+ 176/224 refs + shader-correct baseline：mean whole **25.69**（旧 3 例 35.44 → 老评测太容易）、EW 17.86、Canny MAE 10.37。最差：`zoom_gate` 21.48 / `rot_dial` 23.44 / `text_fixed` 24.04 / `particles` 24.69 / `text_small` 25.51；Canny 最差还有 `thin_rods`/`turn_fast`/`xhair_white_shift`/`xhair_red`。**224×128**：mean +2.36、Canny −2.57，但 xhair_red −0.86 / thin_wires −0.61 / turn_fast −0.30 / particles −0.09 变差。⚠ 修了 `qedge_sim` 的 **+0.5px warp 偏移**（旧 qedge 的 baseline 绝对 PSNR 偏低；相对结论不变；新 baseline 已 shader-correct，与 `eval_psnr` 逐位一致）。
  - **白色 HUD 规则（Frayxel 原文）：无净收益**（白准星 baseline 已被 A3 保成 MAE 0；shift/文字不触发；`snow_roll42`/`snow_slow21` 误触发 −0.26/−0.11dB）→ 实现留副本 `frayxel-hud`，**默认 `XMX_HUD_WHITE=0`** 不启用。
  - **`early_mean`（胜出，已合 main，默认开；`XMX_MEANCAND=0` 回旧）**：A3 早退里 `flowPx<0.5 & diff>0.003` 的像素原直接输出 cur(t=1) → 改 `mix(prev(p),cur(p),tt)`（t=.5 即 (A+B)/2）。**176×96 17 case：Δwhole +1.951dB / Δedge +2.334 / ΔCanny MAE −1.356（14 正 3 不变 0 负）；224×128：+1.714/+2.000/−0.989（13 正 4 不变 0 负）；legacy 3 例逐位不变；改善 296,326px vs 变差 187,847px**。通用「active 像素均值门控」手工规则全负（oracle 上界 +3.21dB → 需 learned scorer，未做）。
  - 结论：Frayxel 可借且有效的是「**均值候选**」（作为小位移/不可靠区的回退）；白色 HUD 规则与我们已固化的 A3 重叠、误触发雪地；全分辨率 GPU 光流因 GPU 已 96% 满未试。实机未复测（部署时游戏已关）。
**2026-12-19 12:40 追加（v10.13，`POOL_FIX.md`）**：用户切到绝区零报「卡住了」——**WGC 池纹理发现只得到 4 张**（xmx 12:28:30 启动、ZZZ 12:28:33 才起 → 游戏窗口头 4 秒只出 4 帧；历史也有过 1 张）→ 流水线 `held=4/4` 耗尽 → Grab 永远失败。修：① 发现窗口 4s→**总 12s**（`XMX_WGC_DISCOVER_MS` 500..60000；4s 不足打「X 张 < 需要 10 → 继续等」）；到上限仍 <10 → 警告 `return false` → 走既有 **WGC+拷贝回退**（不再接受残缺池）；② **耗尽自愈**：每轮检查 `held_count()>=texture_count()` 连续 ≥1s → `rebuild_for_resize("WGC 帧池耗尽")`（重发现），退避 1/2/4/8s，稳定 10s 归零；③ hooks `XMX_WGC_TEST_STALL_MS`/`XMX_WGC_TEST_LIMIT_TEX`/`XMX_TEST_POOL_EXHAUST_AT`。验证：stall 6000ms→10/10 →116/118/115；limit=4→拷贝回退 124/116/106 无死锁；heal 1.02s→重建 0.72s→116–119；normal 10/10 172ms、117/118/117/117/118。
**2026-12-19 13:05 追加（v10.14，`tmp/zzz-tune/ZZZ_TUNE.md`）**：用户（绝区零）「延迟高、人物边缘稳定性差、采集过山车」。ZZZ 时 GPU 只 ~68%（ZZZ 3D 60% + xmx）→ 不再饱和 → **A/B（30 run×24s，316 窗）**：
  - **默认 tier 176×96 → 224×128**：边缘 Canny MAE **10.37→7.80（−24.8%）**、mean PSNR **25.69→28.05（+2.36）**；infer 6.51→7.27、epoch 6.89→7.66。
  - **默认 depth 3 → 2**：**`[lat]` med 55.72→39.28（−16.4ms，−29.5%）**、out 117[110–119]、bad<80 0/33、sd 1.89、src 58.9、presblk 0、worker阻塞 0.40、等锁 0。矩阵：176/d3 55.72｜176/d2 38.80｜224/d3 55.92｜**224/d2 39.28**｜112/d3 52.95。depth2 代价：sd 0.93→1.60（176）/0.81→1.89（224）、out min 114→111 / 116→110。**重载（SB GPU 98%）时 depth3 更稳（旧数据）→ 重载可 `XMX_NPU_DEPTH=3`**。
  - **面板「采集 fps」改真源 EMA**（原 0.5s 抓帧计数 → 天然过山车+被 drain 拉低；现与「源窗口 … fps」同一 EMA，输出 = EMA×帧数）。
  - 部署实测（7 窗）：out 117（min 113）、**`[lat]` 38.5ms**（前 56.9）、tier=224x128/depth=2 确认。
**2026-12-19 13:35 追加（v10.15，`FOCUS_PAUSE.md`）**：用户「采集帧数突然很低」两次复现：① 失焦（前台=DeepSeek Harness）时 src 20–33fps、npuin 20–81ms、CB1wait 73–117ms、worker阻塞 max 924ms；② 13:26 **前台=ZZZ 也发生**（GPU 采样器：ZZZ GPU 仅 11–12%、xmxNPU 34–40%）：源 55→42→32，**呈现 284.7ms**、worker阻塞 83.5、npuin 4.2→14.3、CB1wait 17.24、渲染 25.2fps、out 66、drain 29 帧/窗；之前 117–118。F 关→开后恢复。→ 共同点：**FIFO present 阻塞（190–285ms）后流水线不自恢复**。
  - **失焦暂停**（`XMX_FOCUS_PAUSE=1` 默认，`XMX_FOCUS_PAUSE_MS=500`）：`GetForegroundWindow()!=目标` 连续 ≥500ms → 不 Grab/RenderPair/present，归还 pending WGC 帧、ResetHistory/gov/清 cadence/guard/源帧 EMA；回前台立刻恢复+清状态。实测自然失焦触发 `[focus] 失焦 ≥500ms → 暂停`，暂停 6s 内无渲染行（evt=0、grabpoll=0）。
  - **present-stall watchdog**（`XMX_PRESENT_STALL_WATCHDOG=1` 默认）：单对呈现>100ms / 2s worker阻塞 max>100ms / 1s 渲染<20fps 任一 → `[present-stall] 触发 → toggle 式软复位`（停 500ms、归还帧、清 history/gov/EMA）；8s 内再次 → `rebuild_for_resize("present-stall watchdog")`。钩子实测：4 次软复位 + 4 次 rebuild（0.86–1.25s）后稳定 117fps / 呈现 7.7–8.2ms。**风险：钩子复位后 stall 又复发 2–3 轮才稳（约 21s）；无「不干预」对照，不能证明比自然恢复快**；env `XMX_PRESENT_STALL_WATCHDOG=0` 可关。
  - 诊断：`[fg] fg=game/zenlesszonezero.exe hwnd_match=1 iconic=0 visible=1 paused=0 forced=0 | evt=… grabpoll=…`（2s）、`[srcgap] dt=258ms fg=deepseek_harness.exe match=0`（源帧间隔>150ms 时）。`XMX_FOCUS_TEST=1` / `XMX_PRESENT_STALL_TEST_AT=秒,秒` 为测试钩子。
  - 部署（7 窗）：out 117（min 109）、`[lat]` 41.2、`[fg] fg=game hwnd_match=1 paused=0` ✓。
**2026-12-19 15:55 追加（v10.16，`LOWFPS_STAB.md`）**：用户「**跑不满60帧的游戏插帧效果很差**」——《鸣潮》Client-Win64-Shipping 1920×1080，源 32–45fps。前 127 窗其实正常：frac 节拍 2.7x → out **117–119**。15:38:39 游戏自身大卡顿（`[srcgap] dt=233→991→375→500ms fg=client-win64-shipping.exe match=1`）→ watchdog **绝对阈值误伤**（`1s 内渲染 1.9fps<20`）→ 软复位 19 次 + rebuild 12 次 → out 崩到 **30–67** 且不恢复。吞吐归因（好窗 vs 坏窗）：npuin 0.15→13.79ms、CB1wait 0→24.74、epoch 9.88→34.33、out 117→63、pair rate 40.7→22.4/s、drain 0→36/2s、源EMA 40 一样 → **低帧 3x/4x 把 GPU 用满时游戏一卡就触发重置→重建死亡螺旋**。
  - 修（`src/main.cpp`）：① `srcgap>150ms` → watchdog **全域 grace 2.5s** 并重开 1s 窗；② 低帧（源EMA<50 / frac_on / guard / backoff）→ **关掉绝对「1s/2s 渲染 fps<20」窗判据**；③ 单对 present/worker 阈值 = `max(100,150,4×源帧ms)×max(1,frames/2)`（32fps/f=4→250ms，60fps/f=2→100ms 不变）；④ env `XMX_STALL_WD_LOWFPS=0` 回旧判据、`XMX_STALL_WD_LOWFPS_FPS=50`、`XMX_STALL_WD_GAP_GRACE_MS=2500`；新增「低帧抑制」日志。**旧日志重放 31/31 旧触发全被抑制 → 新判据 0 次触发**（开环重放，非闭环）。
  - 低帧吞吐：**建议重载时 `XMX_NPU_DEPTH=3`**（模型：CB1wait→0、pair wall 14–20ms → out ~117–120、lat +1 对）；`XMX_NPU_TIER=112x64` 应急（画质换吞吐，未测）；低帧 cap frames 无数据支持（不建议）。
  - 部署：FC4E8E76；**无 live A/B**（用户没在玩、fg=0 时部署），阈值来自日志拟合，待用户下次玩验证。
**2026-12-21 03:06 追加（v11.12，`ONEX_FLICKER.md`）**：用户报「采集赶不上原生帧、1x 也卡会闪动」。真因：guard/手动 1x 仍走旧 overlay 单帧重呈（v11.3 只把 backoff level2 改成原生直出）。修：`OnexWantNativeBypass(fg&&(mult==1||guard_force==1||backoff==2))` 扩展 nativeBypass 状态机到 1x（隐藏 overlay、停 Grab/RenderPair/present；进时 release_pending_frames + AbortNpuPendingForBypass + ResetHistory；退出 focus_reset_runtime 恢复 overlay）。live（PM）：native 60.15；old_guard1x re9 60.15 但 overlay swapchain 55.22fps、display p90 33.35ms ≥33ms 19.6%；**new_guard1x 60.16 / 477/477 显示、new_mult1 60.16 / 479/479、Independent Flip**。selftest `--onex-selftest` PASS 13/13。另：+21%（PM 校正 +15–18%）惩罚已归因 = **NPU RIFE flow infer → 平台 CURRENT_LIMIT 限频 → GPU 1.8–1.95GHz→1.30–1.65GHz**（`PENALTY_HUNT/CLOCK/TIMELINE/ABLATE.md`）；人工 GPU 负载不触发；电源方案无效；缓解（grid96）弱信号未定论。

**2026-12-21 02:12 追加（v11.11，`PACE2X.md` + `STARTUP_FAST.md`）**：① **2x pacing**（`XMX_PACE2X` 默认 1，=0 回旧）：present worker 在 count==2 的 2 帧批里，每张 present 前等到 due，`gap=src_interval_ms_/2`（CAP=2 路径=120Hz 槽 8.333ms；fixed-2x 路径=ema_pair/2≈11–12ms），迟到立即发不补 burst。ABBA live（CAP=2）：p90 34.30→19.40ms、>12ms 34.6→25.0%、>20ms 22.8→9.8%、<4ms burst 35.8→0%、out 84.8→86.8、lat 64.0→56.5ms、worker 阻塞 4.61→1.74ms。默认混合模式 p90 22.4→15.3/29.4→14.6。② **启动快路**（`XMX_STARTUP_FAST` 默认 1）：启动期 depth1 连续 2 对 pair>max(25ms,1.5×源间隔) 或首 severe 窗 → 直接 depth1→3 + gov.Reset 回 cadence（免 1x hold）；启动前 5s srcgap 不进 grace；原生直通入口清 stale stall 标记；depth1 探测失败切 depth3 后立即 BeginProbe。live t90：旧 48.96/18.76/18.77s → 新 3.72/3.45/3.36s（中位 5.4×），out_min 40→106，new 全 0 退避/0 原生直通/0 软复位。③ 固定税复测（fixedtax-alt）：DDA 更贵（1x 4.37 vs WGC 3.24pt；diag 4.43 vs 2.23；CopyResource 88% 墙钟）→ 保持 WGC；DDA 另有 target_window=nullptr→focus-pause 永远触发的 bug（未修）。

**2026-12-21 01:00 追加（v11.10，`FLICKER_FIX.md`）**：用户报 3x 延迟高 + 转视角闪动。① **`XMX_LOWFPS_T_PAIR` 默认开**：t 的 t_step 改用对周期 EMA（.367→.328，每显示槽速度 1.12/1.12/.81→1.00x）；用户确认闪动变少。② **`XMX_LOWFPS_3X_CEIL=90`**（默认 90）：`2×src_EMA≥90 → 固定 2x`、`<90 → 原分数节拍`（enter<45.0 / exit≥45.5 fps，+0.5fps 滞回；ceil 模式用 τ=0.5s 慢 EMA + enter hold 0.5s / exit hold 1.0s；初始版用 capture EMA τ≈0.1s 抖 → 阈值没生效，改 slow EMA 后才成）。③ **srcpause grace 挡 depth1→3 修复**：高负载启动时 srcpause（6s grace）→ watchdog 软复位 → srcgap → srcpause 循环 → 窗级 ObserveWindow 永远被 grace 跳过 → 70s 不升 depth3（render 20fps）；改 watchdog 也在 srcpause grace 内静默（`LowfpsStallWatchdogSuppressed`）→ 00:58 live 默认启动 9.9s 升 depth3、out 108.6 / lat 70.8 / pace p90 17.69 / >12ms 15.4% / t1 .3262。selftest [I][Islow][Ihyst][J] PASS。闪动分析：常数 mask 不是回归（flux 32.25→32.78 dB）；3x vs 2x slot PSNR 低 ~0.8dB。

**2026-12-21 00:02 追加（v11.9，`MENU_FIX.md`）**：修用户报「RE9 游戏内菜单 → 插帧卡死失效」：菜单/加载时游戏停帧被误判为 GPU 压力 → level1 → level2 原生直通 + hold 2.5→5→10→20s，关菜单后很久回不来。修：三条「源暂停」判据——acq>200ms 且 ≥0.8×pair / 单对 pair>200ms 极端 stall / srcgap 离群 >max(150ms,4×稳态EMA)（level==0、非 bypass）→ `NoteSourcePause` 清 backoff_level/probe_fails/guard/frac + 清窗口/EMA/history，跳过 ObservePair/ProbeFailNow，恢复后 6s 宽限（离群 srcgap 续期）。env `XMX_SRCPAUSE_RECOVER=0` 回旧 + `_ACQ_MS/_ACQ_FRAC/_STALL_MS/_GAP_MS/_GRACE_MS/_COOLDOWN_MS`。live：89 个 2s 窗全退避=0、out 70–116（菜单混合窗 70–85，余 101–116）；85 次 srcpause（srcgap 51 / stall 22 / acq 12）全 level 0→0；0 退避 / 0 原生直通 / 0 present-stall。真低帧 42fps（acq 15–30ms）路径不变。selftest PASS（[H] H1–H7）。

**2026-12-20 22:50 追加（v11.8，`FLOWGRID_EXP.md` + `QPATCH_EXP.md`）**：两个画质提升合并（都只离线 14-case 验证）：① **flow 网格 128×256 → 160×288 默认**（`XMX_RIFE_GRID=HxW` 可改，weights\gpu 有 96/128/160/192 模型）：14-case t=.5 **30.231→32.413 dB（+2.18）**、Canny 6.882→5.182，**14/14 胜**；NPU 4.55→6.74ms（1.371×，live 估 4.8–5.9ms → NPU ~19%）；192×320=34.172（+3.94）/8.02ms（1.858×）作 quality+；96×160 否（−3.65）。② **rife mask → 常数先验 0.58**（不再采样 uMaskRes）：**30.231→30.948 dB（+0.718）**、Canny 6.882→6.418，13/14 改善；零额外成本。t 泛化（160×288 dump）1/3 +1.03、2/3 +0.19。F/B gating、JBU 边缘引导 flow 上采样均否。未做 live（flowgrid-exp 的 live 走 DDA hwnd_match=0 未验到；qpatch 未 live）。exe BF2E1CCE…193D。

**2026-12-20 22:10 追加（v11.7，`OPT_AUDIT.md`/`OPT_PLATFORM.md`/`OPT_LIT.md`/`OPT_ALGO.md`）**：4 个独立审计。可合的 = `opt-audit` 的等价 shader 优化：① A2 mask odds 去 log/exp → `m'=m(1−t)/(m(1−t)+(1−m)t)`（精确恒等，max|Δ|2.2e-16）synth 0.435→0.360ms；② UI guard 的 4 邻域 texelFetch 挪到 wd 门后（AND 换序，判定等价）→ 0.360→0.333。合计 synth −23%、**xmx3D 4.40→3.74（−0.66pt/−15%）**、out/lat 不变。逐 pass：npuin .160 / npuout .031 / interp .435×1.68=0.73 / real .172 / present .901 对；interp 占 63%。归因更正（opt-platform PresentMon）：DWM ~2pt 不是 overlay 合成（overlay 已 MPO Hardware Composed IF 91.5%；layered=0 无差）——是 **WGC 捕获 2.2–2.5pt**；可见 overlay 只 ~0.3pt。唯一 ≥1pt lever：WGC 帧池降分辨率（720p→省~1.3pt / 540p→~1.7pt，画质未评）。opt-algo：算法/节拍无新方向（headroom 1.00–1.08 无益；cap2 等已否）。opt-lit：RIFE 4.25-lite / flow 160×288 可选做离线 A/B（未做）；LSFG4 2x 更贵；Open-Frame-gen 降级。

**2026-12-20 18:35 追加（v11.6，`EFF_SWEEP.md`）**：RE9 配置扫描（19 live cases）：default out 99.6fps / xmx3D 3.23+DWM 1.75=4.98pt / lat 68ms；**发现 depth3 自适应后有旧阈值误触**：`bo_win_steps_ms`=14ms 的「win GPU 步骤慢」判据在 depth3（steps 14–15ms 正常）下每 ~15s 误进 level2 原生直通 → 4/4 例都有 2–4 采样掉到 83–85。修：自动 depth1→3 时 `bo_win_steps_ms=25.0` → 2 例 107.8 fps / 最低窗 104 / 6.06pt / lat 70.7 / 0 退避。其它：`XMX_NPU_DEPTH=3;XMX_LOWFPS_BACKOFF=0` 106.0fps/6.40pt（env 替代，少退避保护）；cap2 85.7fps/5.60pt/lat 62.5（没复现省 GPU）；单设 XMX_NPU_DEPTH=3 → 87.1（缺 4 项阈值放宽 → 被退避钉 2x）；DEPTH=4 89.2；headroom 0.90/0.94 102–103；`XMX_LOWFPS_AUTO=0` 86.2。帕累托前沿：default(4.98pt,99.6)、v11.6(6.06,107.8)、bo0(6.40,106)。建议：**不设任何 XMX_* env**（默认最省）；要 105+ 不抖 → 用 v11.6 默认；要低延迟 → cap2。

**2026-12-20 17:05 追加（v11.5，`RE9_DEGRADE.md` §10）**：用户「re9 插帧还是会失效」→ GPU 99% 场景 depth1 短探测 5 次全失败 → 一直原生。**根因是 depth1 每对「Start 后立刻等刚提交的 CB1」把游戏排队时间吃满（CB1wait 30–44ms）**。实测：depth2 CB1wait 9–10ms → out 74–93；**depth3 CB1wait 1.2–3.4ms → 42–45 对/s → out 99–100fps**；HIGH 全局队列优先级无效（`[vk-prio] global priority HIGH` 已生效仍 22 对/s，默认改回 medium / `XMX_VK_PRIORITY=high` 才开）。v11.5 自适应：默认 depth1 zero（轻载低延迟）；`2x 短探测失败(depth1)` → `renderer.set_npu_async_depth(3)` + 放宽 depth3 轻级误报（`bo_win_drop_frac=2.0`、`bo_pair_acq_ms=1e9`、`bo_win_mild_lag=1e9`）；短探测 pair_wall 判据只在 depth1 生效；探测窗 mild 不算失败。live（17:03–17:05，无 XMX_* env）：17 个渲染窗 out 中位 **103fps**（96–106）、CB1wait 中位 **1.40ms**、无触发/无 native/无软复位。残余：depth3 不回落 depth1（轻载仍 depth3，延迟比 zero 多约 2 源帧）；depth3 下 WGC drop~14% 已放宽阈值。

**2026-12-20 16:50 追加（v11.4）**：用户「卡住了」——根因：ocus_reset_runtime(tFoc)（失焦暂停/回前台两处）没传 keep_gpu_backoff=true → alt-tab 回游戏时退避被清成 level0 → 在 GPU-bound 场景里重新硬插 2x → 20.2 对/s、48.7ms/对、43fps，约 2s 后才再触发退避。修：两处 ocus_reset_runtime(tFoc, /*keep_gpu_backoff=*/true)（回前台保留 level2 → 直接回原生直通，至多一次短探测；ResetSoftKeepBackoff 的 until=max(until, now+1.0)）。selftest PASS；exe ED5AD81B…16EF。

**2026-12-20 16:45 追加（v11.3，RE9_DEGRADE.md §9）**：用户「自动掉到 1x 了，而且很卡」→ v11.2 的 level2「1x 经 overlay 重呈」= 源 56–60 → out 52–58（drop 5–10%）+ p90 19–25ms 抖动；整窗 2x 探测每 2s 掉 40fps 也卡。改：① level2 = **真·原生直出**（隐藏 overlay + 停 Grab/RenderPair/present，pause_housekeeping 回收 rel，不会动 g_fg_on/config）；② **短探测**：hold 到期才恢复 overlay 试「一对」2x，pair_wall>25ms → ProbeFailNow 立刻回 level2（hold 2.5→5→10→20s 指数；XMX_RE9_SHORT_PROBE_MS=25）；③ 整窗 ObserveWindow 判据留作兜底。live 16:41–16:42：进原生 7 次、短探测 6 次（40–55ms 一对）、软复位 0、present-stall 0、NPU>50ms 0、overlay 渲染窗 0；原生期 ~20s 一次。残余：每 20s 一次单对 2x 探测仍有 1 帧级 40–55ms 卡顿。

**2026-12-20 16:10 追加（v11.2，RE9_DEGRADE.md）**：用户「感觉 RE9 帧生成效果差」→ 根因 **RE9 场景 GPU 94–99% 满载** → CB1wait 43ms → 19.7 对/s×2.3=46fps < 源 50 → frac_on 抑制 stall 137 次 → 不回弹（1x 直通实测 55–58fps）。修：① 默认开 XMX_LOWFPS_BACKOFF＝探到 GPU-bound 就退 1x 直通；② 探测失败 1x 保持指数 **2.5→5→10→20s**（XMX_LOWFPS_BACKOFF_ESCALATE / _MAX_S, 封顶20s）；③ Renderer::NpuKeepAlive()：1x 时每 1.5s 空跑一次防 NPU 闲置后首推 497ms 冷启动；④ ResetSoftKeepBackoff：present-stall 软复位不再清退避 streak。live（16:06–16:08, RE9）：触发 2.5→5→10→20→… 8 次、**软复位 0**、**1x 窗中位 55fps**（50–59）、6 个 2x 探测窗 39–53fps、20s 后首推 NPU 4.33ms/CB1wait 43.4（正常）。残余：2x 探测窗仍 ~40fps（GPU 饱和必然，每 20s 只有 2s 探测）。

**2026-12-20 15:20 追加（v11.1，UI_GHOST.md）**：默认开 **RIFE 静态高频 UI 守卫** XMX_RIFE_UI_GUARD=1（阈值 XMX_RIFE_UI_THR=.012 / _HF=.30 / _WD=.015；=0 关）。判据：dabs≤.012 且 cur 4邻域梯度≥.30 且 |w0−w1|≥.015 → 该像素直接 cur。离线：14-case 无 UI 30.2307→30.2076（−0.023 噪声级）/Canny 6.882→6.826；fullhud UI 区 21.10→26.39（+5.29）、whole 25.63→27.70（+2.07）；textlight UI 18.12→23.30（+5.17）；turn_fast −0.56。启动日志 [ui-ghost] XMX_RIFE_UI_GUARD=1 thr=0.012 hf=0.30 wd=0.015。未做 ZZZ 真游戏 live（假窗 live 见下）。

**2026-12-20 14:05 追加（v11.0：RIFE-NPU 低延迟为默认）**：xmx-framegen-gpu 独立实验版转正；旧 IFRNet NPU 路径保留可选（XMX_FG_BACKEND=ifnet_npu|npu）。
  - **默认后端 rife_npu**：RIFE 4.15 lite flow-only 128×256（weights\gpu\rife415_lite_flowonly_128x256.xml）→ flow 4ch + Sigmoid mask → interp.frag rife 分支纯 mask blend（无 A1/A3/res）；OpenVINO **2026.5.1**（整套 runtime 换 5.1，222MB）、NPU f16 + **NPU_TURBO** + optimization-level=2 / performance-hint-override=latency；infer 3.35–3.6ms（IFRNet 224×128 5.3–5.9）。XMX_FG_BACKEND=rife_gpu（288×160 GPU f16）仍可选。
  - **默认低延迟 XMX_LAT_PRESET=zero**：lag=1 + depth=1（代码默认；未设 env 亦生效）。
ast=lag1/depth2，uffered=lag2/depth2（旧默认）。XMX_NPU_DEPTH 显式设置仍优先。
  - **WGC 关键修复**：workspace 的 exe 带 DSH 沙箱残留 Low Mandatory Level → CreateForWindow 0x80070005 → 回退 DDA；装到 %LOCALAPPDATA%\xmx-framegen（Medium IL）→ WGC 零拷贝正常：DDA 23.06 → **WGC 7.18ms**。
  - 数字（14 case t=.5）：**30.231 dB / Canny 6.882**（IFRNet 224×128 28.05/7.79；176×96 25.69/10.33）；DDA 假窗 zero 20.6ms（gap5.4+copy6.1+render9.1）；WGC 假窗 zero **7.18ms**（4 轮 7.46/7.26/6.84/7.10，16 窗 7.245，6.46–8.31），out 118.5、lat_max 17.81、infer 3.6、CB1wait 3.68、copy 1.05；旧默认 lag2/depth2 DDA 52.4ms。
  - 试过没用：XMX_NPU_ACQ_EARLY、mailbox（驱动不支持）、present=immediate（9.8ms 但 out 150 不稳）；Vela Instant 外推（t>1）画质差（t=1.5 27.2dB vs t=.5 30.23）→ **已删该档**。见 VELA_LATENCY.md/ZERO_OPT.md/WGC_RIFE.md/RIFE_NPU_EXP.md。
默认（v11.0）：XMX_FG_BACKEND 不设 = rife_npu；XMX_LAT_PRESET 不设 = zero（lag=1, depth=1）；present=fifo。回旧 IFRNet：XMX_FG_BACKEND=ifnet_npu；旧默认档：XMX_LAT_PRESET=buffered（lag2/depth2）。
（v10.16 时的默认：ifnet=1, npu=1, lag=2；XMX_T_MODE=3；XMX_NPU_DEFER_PRESENT 自动；早 Finish off；A1/A2/A3 固定 on 已不再用于 rife 分支。）

| 项 | v9 实测（2026-12-17） |
|---|---|
| 编译 | ✅ MinGW-w64 g++ 16.2.0 + glslc；12 shader + 5 .cpp（`build-mingw.ps1`） |
| 离线 bench | NPU 桥 4.00–4.04ms/帧对（v4 bench 口径）；GPU ifnet 回退 9–11ms；块匹配 ~5ms |
| 1080p WGC **好窗** | source 57–60 → 渲染 **57–60 对/s（输出 115–120fps）**，`[lat]` **49–54ms**（r5 57.5–57.8 / 53–54；20:28 轮 59.2 / 49.4（48.8–50.6）） |
| 1080p WGC **慢窗** | 同一 exe、同一源 ≈60：渲染 **46–51 对/s（输出 92–103fps）**，`[lat]` **72–80ms**，drain 丢 14–23/2s；源率实测仍 56–59 → **不是源掉帧、不是算力**；成因是 FIFO present 阻塞 ↔ WGC 满载正反馈 |
| 延迟口径 | `[lat]` = 源帧时间戳 → RenderPair 返回；**不含** defer 的 +1 对（≈17–21ms）和 scanout（0–8.3ms）→ 默认 FIFO 真显示 ≈ 好窗 66–75ms / 慢窗 97–105ms |
| 低延迟/慢窗选项 | config 改 `present=immediate`（defer 自动 0）：present 阻塞 7→0；好窗 fps 持平、`[lat]` ~51–53；opt6 重载 gameplay 曾 52.0fps@srcEMA 59.5（**v9 未复测**）；有撕裂风险，默认仍 FIFO |
| 画质 | 默认 IFRNet on NPU；t=1−D/T̄（2x，代理仿真）；`--no-ifnet` 块匹配；`--no-npu` GPU ifnet 回退；A1/A2/A3 默认开（v8 画质 A 档） |
| GPU 占用 | xmx 3D ~3%、neural(NPU) 12–13%、re9 3D 82–94%、DWM(alpha255) 1.7–1.9%（v8/v9 采样；v5 的 16.9% 是旧值） |
| XMX / 输入 / 反作弊 | cooperative matrix 8×16×16 f16（26–30 TFLOPS 为历史基准，见 `docs/PERF_XMX.md`）；鼠标/触摸/笔穿透；不注入、不 hook |

**不能做的 / 已知限制**：1080p「稳定 60→120」**尚未做到**（好窗 57–60、慢窗 46–51，同一 exe 同源）；`lag=1` 未验证；3x/4x 的 NPU e2e 未验；无 OpenVINO 编译缓存（启动 1.5–1.8s）；缩放 1:1 未做；`t_mode3` 只对 2x、无视觉/GT A/B；慢窗成因是证据链推断、不是 VTune 定论；绝对 fps 不可跨轮比（源率/场景会漂）。

**历史**：v4 `NPU_MVP.md` → v5 `NPU_ASYNC.md` → v6 `LATENCY.md` → v7 `RESIZE_FIX.md`+`CLEANUP.md` → v8 `OPT_P0.md`/`OPT_PACING.md`/`OPT_QUALITY.md` → v9 `MERGE_V9.md` + `OPT_NPU_ASYNC.md`/`OPT_PRESENT.md`/`VIEW_MOTION.md`（v4–v8 是历史快照；v9 证据见 MERGE_V9.md 与上表；当前只看本节）。

---

## 二、这台机器的实测硬件

| 项 | 值 | 来源 |
|---|---|---|
| 核显 | Intel(R) Arc(TM) 140V GPU (16GB) | 注册表 `...\Control\Class\{4d36e968-...}` |
| 驱动 | 32.0.101.9261 / Vulkan driver 101.9261 | 同上 + `vulkaninfo` |
| Vulkan | 1.4.364 | `vulkaninfo --summary` |
| **XMX 可用性** | **`VK_KHR_cooperative_matrix` rev 2，`cooperativeMatrix = true`，`shaderFloat16`、`shaderInt8`、`shaderBFloat16CooperativeMatrix` 全为 true** | `vulkaninfo` 完整输出 |
| NPU | Intel(R) AI Boost（PCI `8086:643E`） | 设备树 |
| 屏幕 | 1920x1080 @ **120.0 Hz**（像素时钟 285.55 MHz，CVT-RB，2080×1144） | 显示器 EDID 首选时序 |

最后一行是整个项目成立的前提：**没有 120Hz 屏，2x 插帧在你眼里等于没开，只是白白多一帧延迟。** 这台机器恰好有。

---

## 三、架构

> 下图是 **XMX 块匹配路径（`--no-ifnet`）**。默认路径（`ifnet=1, npu=1`）不是 XMX IFRNet，而是把 IFRNet 放到 NPU：
> `ifnet_npuin`（112×64 下采样）→ NPU 推理 → `ifnet_npuout`（flow/mask/res 写回）→ 同一个 `interp.frag` 合成。
> 详见 §一 与 `docs/IFRNET.md` §7.2（当前）；历史见 §7.1 与 `LATENCY.md`。

```
        ┌──────────────────────────── 你的 GPU（Arc 140V）────────────────────────────┐
        │                                                                             │
游戏 ──▶│ 桌面合成 (DWM)                                                              │
        │   │                                                                         │
        │   ▼  DXGI Desktop Duplication（D3D11）                                      │
        │ 把整屏画面拷进「带 NT 共享句柄的 D3D11 纹理」                                 │
        │   │                                                                         │
        │   ▼  VK_KHR_external_memory_win32 + D3D11_TEXTURE_BIT                       │
        │ Vulkan 导入成 VkImage（零拷贝，同一块显存）                                    │
        │   │                                                                         │
        │   ├─▶ flow.comp      半分辨率 7x7 Lucas-Kanade 光流（cur → prev）             │
        │   ├─▶ refine_xmx.comp cooperative matrix 8x16x16 f16 精修  ← 这里吃 XMX     │
        │   └─▶ interp.frag    前后向一致性加权混合                                     │
        │   │                                                                         │
        │   ▼  Vulkan swapchain（FIFO，120Hz 垂直同步）                                 │
        │ 置顶覆盖层窗口（WS_EX_TRANSPARENT 点击穿透 + WDA_EXCLUDEFROMCAPTURE）          │
        └─────────────────────────────────────────────────────────────────────────────┘
```

三个关键设计决定，都是为了躲开坑：

1. **`WDA_EXCLUDEFROMCAPTURE`** —— 覆盖层是整屏置顶窗口，如果它自己被 Desktop Duplication 拍进去，就是无限套娃。这个 API（Win10 2004+）把本窗口排除在所有捕获 API 之外，从根上断掉反馈。
2. **不注入、不 hook Present** —— 换来的是「必须窗口化」这个限制。对反作弊（EAC/BattlEye/Vanguard）来说这是最安全的形态。
3. **默认 NPU 路径是异步流水线** —— `RenderPair` 拆成 Start（提交 CB1 后不等）→ Finish（等 CB1 fence → infer async → CB2 → acquire → present）；
   v9 默认 depth=3 pending FIFO、NPU 异步 infer（OpenVINO `start_async`）、defer present auto（FIFO=1 / 非 FIFO=0）、早 Finish **off**
   （`XMX_NPU_EARLY=1` 才开；见 §一 与 `MERGE_V9.md`）。DDA 采集侧仍是 v1 的「两端串行、单帧在飞」
   （D3D11 拷完先 `Flush` + 等 EVENT，再让 Vulkan 读；零跨 API 信号量）；WGC 窗口采集走零拷贝。

---

## 四、帧预算与实测耗时

120Hz 输出 → 每个**输出**帧 8.33ms，每对（真实 + 合成）16.67ms；60fps 源帧的预算是 16.67ms/对。

| 路径 | 每帧对耗时 | 说明 |
|---|---|---|
| NPU IFRNet 桥（默认，bench） | **4.00–4.04 ms** | npuin 0.33 / NPU 3.33 / out 0.33；`[ifnet-npu] 推理 avg` 在 v9 = `start_async→wait`（好窗 ~3.2ms；慢窗 7–9.5ms 含 presblk 等待，不可当 NPU 时间） |
| GPU ifnet 回退（`--no-npu`，bench） | **9–11 ms** | v3 优化结果 9.0–9.2ms（基线 33.4ms → 3.7×） |
| XMX 块匹配（`--no-ifnet`） | **~5 ms** | 光流 ~3.8 / XMX 0.85 / 合成 0.36；60→120 时 8.3ms/帧对，余量充足 |
| 端到端真游戏（v9，1080p WGC） | **好窗**：渲染 **57–60 对/s**（输出 115–120）；**慢窗**：46–51 对/s（输出 92–103） | 同一 exe、同源 ≈60；`[lat]` 好窗 **49–54ms** / 慢窗 **72–80ms**；延迟账（好窗）= gap −4.8 + lag 16.9 + age 33.75 + single 3.55；`[perf]` 合计 5.6–11.5ms 是 v6 口径 |

> 早期 v1 的设计预算（DDA 0.5~1、LK 光流 1.5~3、XMX 0.3~0.8、合成 0.5~1、合计 3~6ms）是**估算、不是实测**，
> 已作废，不要引用；以本表的实测数字为准。

**GPU 占用（v8/v9 采样）**：xmx 3D ~3%、neural(NPU) **12–13%**、re9 3D 82–94%、DWM(alpha255) 1.7–1.9%。
v5 的「3d 2.9% + neural(NPU) 16.9%」是旧值；"GPU Engine" 的 neural 其实是 NPU。

---

## 五、已知不足（按重要性）

1. **延迟仍高于原生。** 插帧本身 +1 源帧；默认 `lag=2` 再 +1 源帧（≈16.7ms）→ 好窗延迟账 = 16.9 lag + 33.75 age + 3.55 single ≈ 49–54ms（`[lat]`）；
   `[lat]` = 源帧时间戳 → RenderPair 返回，**不含** defer 的 +1 对（≈17–21ms）和 scanout（0–8.3ms）→ 默认 FIFO 真显示 ≈ 好窗 66–75ms / 慢窗 97–105ms。
   `[lat]` WGC 主用，DDA 自 v8 起也有（`LastPresentTime`，仅对照）；同模式 A/B 才可比。
2. **1080p 全屏吞吐不够稳。** v9 同一 exe、同源 ≈60：好窗 57–60→115–120、慢窗 46–51→92–103（源率仍 56–59，不是源掉帧/算力）；
   慢窗机理 = FIFO present 阻塞 ↔ WGC backlog 正反馈（证据链推断，第一因未定）；要稳用 1282×759 WGC 窗口或试 `present=immediate`。
3. **`lag=1` 未验证**（v9 代码已有 `NpuSlotPending` 保护、未实测）；`XMX_NPU_DEPTH=2` 更差（CB1wait 10.1ms、45.75 vs 52.75fps），
   默认 depth=3、早 Finish 默认关（`XMX_NPU_EARLY=1` 才开，重载实测更差）。`lag` 的 config 口径：滞后 `lag−1` 源帧（lag=2→1 源帧，lag=3→2 源帧）。
4. **`present=immediate` 不是万灵药**：好窗 fps 持平（58.8 vs 58.7）、`[lat]` 51–53ms、presblk→0，但慢窗未消失（C2 仍有 2 个慢窗）、有撕裂风险，默认仍 FIFO。
5. **3x/4x 的 NPU 端到端未验证**（只测了 2x；`interp.frag` 的 3x/4x 路径未改，用 `--mult` 需自行验画面）。
6. **无 OpenVINO 编译缓存**：每次启动 `compile_model("NPU")` 一次性 1.5–1.8s；WGC init 失败回退 DDA 后主循环
   不渲染（预存在问题，未修）。
7. **块匹配路径（`--no-ifnet`）**：XMX 权重仍是占位（近似恒等 + 平均），快速运动、遮挡、半透明粒子有伪影；
   默认已走 IFRNet，不再靠它出画质。
8. **没有缩放**：覆盖层与屏幕/窗口 1:1，游戏不是原生分辨率时会拉伸失真。

---

## 六、工具链与本机环境

早期（2026-12 之前）这台机器没有 MSVC / Windows SDK / CMake / Vulkan SDK，只能"源码给你"；现在已用**免安装的
MinGW-w64 工具链**跑通（无需 MSVC、无需管理员）：

- `xmx-framegen-cs/vendor/w64devkit/bin/g++.exe`（GCC 16.2.0）
- `xmx-framegen-cs/vendor/VulkanSDK/Bin/glslc.exe`
- `xmx-framegen-cs/vendor/vulkan-headers/` + `vendor/vk-import/libvulkan-1.a`
- `xmx-framegen/openvino/include/`（构建期 OpenVINO C 头；`openvino_c.dll` 运行时动态加载）

（`xmx-framegen-cs` 在工作区根，与 `xmx-framegen` 同级。）

构建入口只有一个：`build-mingw.ps1`（见 §七）。旧 MSVC+CMake 路径（原 `build.ps1` / `CMakeLists.txt` / `Makefile` /
`cmake/embed_shaders.cmake`）缺 WGC/IFRNet/NPU 源与 8 个 shader，**已废弃、不能构建当前版本**，已移到 `legacy/` 存档。
`check-env.ps1` 会检查两组：「能跑吗」（Windows / Arc GPU / Vulkan 运行时 / 显示器）与「能编吗」（`xmx-framegen-cs/vendor`
的 MinGW/glslc/Vulkan headers/libvulkan-1.a、openvino、NPU 模型、python）；不再查 MSVC/cmake。

---

## 七、构建

**先跑自检**（可选；输出 PASS/WARN/FAIL，「能跑吗」+「能编吗」两组）：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\check-env.ps1
```

唯一入口 `build-mingw.ps1`（MinGW g++ + glslc + 内嵌 SPIR-V）。**已增量化（v10.7 起）**：shader→spv、SPIR-V 内嵌、cpp→obj（`-MMD` 真实头依赖）、链接全按时间戳跳过——无改动重跑 ~0.4s、单 cpp 改动 ~2s、热全量 ~12s；python 优先用工作区 `..\py310\python\python.exe`（DSH 路径仅回退）。**脚本自设 `TMP`/`TEMP = tmp\gcc-tmp`**
（系统 Temp 对 g++ 不可写；手动设也可以）：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\build-mingw.ps1
# 想排查 cooperative matrix 语法问题：-NoXmx
```

脚本做的事：glslc 编译 **12 个着色器**（10 个 `.comp` + `interp.vert` + `interp.frag`）→ Python 把 SPIR-V
内嵌成 `shaders_gen.h` → g++ 编译 **5 个 .cpp**（main / capture / vk_renderer / wgc_capture / ifnet_npu）→
链到自生成的 `libvulkan-1.a`；`-I openvino\include` 只用于类型/枚举，`openvino_c.dll` 运行时动态加载。
构建成功标志：脚本打印 `构建成功`（`gpu_bench.py` 依赖该字样）。

> 旧 MSVC+CMake 三件套已移到 `legacy/`（已废弃，见 §六），不要再走。

如果 `refine_xmx.comp` 的 cooperative matrix 语法在你那版 glslc 上报错，先用 `-NoXmx` 关掉它验证主链路：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\build-mingw.ps1 -NoXmx
```

---

## 八、运行

```powershell
# 列出显示器编号
.\xmx_framegen.exe --list

# 强制倍率 1~4x（release 配置用 mult=2）。不传/0：WGC 按源帧率自适应，DDA 固定 2x
.\xmx_framegen.exe --monitor 0 --mult 3

# 固定首个合成帧时间位置（0=按帧间隔自动；一般不用）
.\xmx_framegen.exe --monitor 0 --synth-t 0.5

# 关掉 XMX 精修做对比（变成纯 LK 光流 + 直接拷贝，排查用）
.\xmx_framegen.exe --monitor 0 --no-xmx

# 默认即 ifnet=1, npu=1；--ifnet / --npu 可显式指定；显式关掉：
.\xmx_framegen.exe --monitor 0 --ifnet
.\xmx_framegen.exe --monitor 0 --no-ifnet     # 块匹配（~5ms）
.\xmx_framegen.exe --monitor 0 --no-npu       # GPU/XMX ifnet 回退（9–11ms）
.\xmx_framegen.exe --monitor 0 --capture wgc --window RESIDENT EVIL   # WGC 抓指定窗口
```

- `Ctrl+Alt+F` 开关插帧（关闭时覆盖层直接隐藏，走原生画面，零额外延迟）
- `Ctrl+Alt+S` 开关左上角监控面板
- `Ctrl+Alt+Q` 退出
- 监控面板显示：状态、当前倍率、采集/输出帧率、光流/XMX/合成各段毫秒数
- 监控面板第二行末尾有 `IFRNet` 标记时，表示当前走的是学习型插帧路径
- 游戏必须设成**无边框窗口化**（独占全屏采不到）。两条采集路径：
  - **WGC 窗口（推荐）**：`capture=wgc` + `window=<标题片段>`（release 配置：`window=RESIDENT EVIL`、`mult=2`）——
    1282×759 实测 **60→120fps**；1080p 实测好窗 57–60→115–120、慢窗 46–51→92–103（同一 exe 同源）。WGC 下 `mult=0` 可按真实源帧率自适应 1–4x。
  - **DDA 全屏**：`capture=dda`（main config 默认），用无边框全屏 1920×1080；DDA 无源时间戳 → `mult=0` 固定 2x。
    v9 的 1080p 实测走 WGC（见上）；「45–60→90–120」是 v6 的 DDA 全屏历史实测（重载时会掉）。
- 第一次跑 / 排查链路：先 `--no-ifnet`（或 `--no-ifnet --no-xmx`）确认「采集 → 覆盖层呈现」链路通，再开默认 IFRNet。
- `config.ini`：**程序会在退出/toggle/面板开关时 `SaveConfig()` 回写内存值**——进程活着时手改 ini 会被覆盖回旧值（2026-12-18 实测坑：fifo 测试被回写成 immediate）。正确姿势：先 Ctrl+Alt+Q 退出再改，改完启动；改后看日志「已读配置/present mode =」行确认生效。键：`ifnet=1` 默认开 IFRNet（`0` = 块匹配）、`npu=1` 默认走 NPU（`0` = GPU ifnet）、`lag=2` 默认、
  `mult=0` 自适应 / `1~4` 强制、`capture=wgc|dda`、`window=`、`present=fifo|immediate|mailbox`（默认 `fifo`；
  重载/慢窗可试 `immediate`，defer 自动 0、有撕裂风险）、`bench=1` 只跑 IFRNet 离线基准后退出。
- 诊断/调试参数：`--console`（保留控制台）、`--selftoggle`（每 2s 自动开关插帧，验证用）；`--cadence-selftest` / `--lowfps-selftest`（离线数值自测，跑完即退）。
  **当前生效 env 全表（22 个，全部按值解析，`=0` 关）**：
  流水线——`XMX_NPU_DEPTH=2..4`（默认 3）、`XMX_NPU_EARLY=1`（默认关）、`XMX_NPU_DEFER_PRESENT`（auto）、`XMX_PREV_DIRECT=0`（默认开）、`XMX_T_MODE=0|3`、`XMX_OVERLAY_ALPHA=254`（默认 255）、`XMX_WGC_DRAIN=0`；
  低帧——`XMX_LOWFPS_AUTO=0`、`XMX_LOWFPS_CAP=2..4`、`XMX_LOWFPS_BACKOFF=1`（默认关）、`XMX_FPS_GUARD=0`/`XMX_FPS_GUARD_FORCE=1`（默认开）、`XMX_LOWFPS_SRC_GATE=0`、`XMX_LOWFPS_TRACE=1`、`XMX_LOWFPS_DBG=1`、`XMX_LOWFPS_TEST_DT_MS`、`XMX_LOWFPS_TEST_EMA`（后五个=验证/注入用）；
  窗口/诊断——`XMX_AUTO_TARGET=0`、`XMX_TOGGLE_TEST_AT=秒,…`、`XMX_TEST_REBUILD_AT=秒,…`、`XMX_LOG_VERBOSE=1`、`XMX_NPU_DUMP_DIR=<目录>`。
  （v10 已删：`XMX_NPU_SYNC`/`XMX_NPU_NO_EARLY`/`VERIFY_LEGACY`/`XMX_SPLITK`/`XMX_DUMP_TENSOR`/`XMX_SWAP_IMAGES`/`XMX_IFNET_*`/`XMX_FPS_GUARD_LO/HI`/`XMX_WGC_DRAIN_MAX`/`XMX_OVERLAY_NOREDIR/DWM`/`XMX_T_REAL`。）

---

## 九、下一步该做什么（按性价比排序）

1. ~~**验证 `lag=1`**~~ **已实测（2026-12-18 深夜，ZZZ 1080p，fifo）**：lag=1 更差——present 背压 3.6→8.5ms/对、presblk 0.2–3.5→4.7–7.3ms、drain 丢帧窗 25/59（丢 294 帧/2min）、输出中位 110→95。**结论：游戏源稳（用户确认 60）时主循环必须留出 present 阻塞余量，队列浅了背压直接砸进循环**。默认保持 lag=2；根治 = **present worker 线程**（present 移出主循环，见 §五.2 与本项关联，优化清单 B-3）。
2. **1080p 稳 60→120**：v9 好窗 57–60→115–120、慢窗 46–51→92–103；先查 slow-window（FIFO present ↔ WGC backlog 正反馈，源未见掉帧）；`present=immediate` 可试（好窗 fps 持平、慢窗未全消、撕裂风险）。
3. **3x/4x 的 NPU 端到端验证**（当前只验了 2x）；OpenVINO compile cache（启动 1.5–1.8s）未做。
4. **WGC init 失败回退 DDA 后主循环不渲染**（预存在，未修）。
5. **缩放**：游戏分辨率 ≠ 屏幕/窗口尺寸时的覆盖层拉伸（目前 1:1）。
6. GPU ifnet 优化路线已收尾：**不再推进 planar**（v8=8.61ms，已决定不合并；主项目采用 split-K 9.0ms，见
   `docs/PLANAR_PROTOTYPE.md`）；`--no-npu` 的 GPU ifnet 保留为回退（9–11ms）。
7. DDA 采集侧跨 API 信号量 / 双缓冲（旧 TODO）：主场景已改 WGC 零拷贝，优先级降低。

---

## 十、文件

| 文件 | 作用 |
|---|---|
| `src/main.cpp` | 入口、CLI/config、覆盖层窗口、主循环（采集、lag、倍率、`[lat]`） |
| `src/capture.h/.cpp` | 采集抽象：Desktop Duplication + NT 共享纹理（DDA），WGC 转发 |
| `src/wgc_capture.h/.cpp` | Windows Graphics Capture 零拷贝采集（按窗口标题抓） |
| `src/vk_renderer.h/.cpp` | Vulkan 设备、导入、渲染管线、呈现；`RecordIfnet`（GPU ifnet + split-K）、NPU 同步/异步流水线与早 Finish |
| `shaders/flow.comp` | 半分辨率 LK 光流（块匹配路径） |
| `shaders/flow_match.comp` | XMX int8 块匹配（块匹配路径） |
| `shaders/refine_xmx.comp` | cooperative matrix 精修（XMX 块匹配） |
| `shaders/ifnet_prep.comp` | IFRNet 前处理：均值归约（shared+atomic）→ 特征物化 |
| `shaders/ifnet_conv.comp` | IFRNet 通用卷积（conv/convs2/convt）XMX 8×16×16；常量除法/合并权重/C 常驻/双缓冲/紧凑 convt/split-K |
| `shaders/ifnet_splitk_reduce.comp` | split-K 的 f32 部分和 reduce：Σ → +bias → +residual → PReLU → f16 |
| `shaders/ifnet_warp.comp` | IFRNet decoder 的 warp/cat/流累加 |
| `shaders/ifnet_out.comp` | IFRNet 输出头：双向流 + mask + 残差 → RGBA16F 图 |
| `src/ifnet_npu.h/.cpp` | **NPU 版 IFRNet**：OpenVINO C API 动态加载（`openvino\openvino_c.dll`）、`compile_model("NPU")`、host-ptr 零拷贝 infer → out4 |
| `shaders/ifnet_npuin.comp` | NPU 输入桥：uPrev/uCur 112×64 采样 → raw RGB f32（2×3×64×112）host-visible buffer |
| `shaders/ifnet_npuout.comp` | NPU 输出桥：out4 f32 → 现有 F/M RGBA16F 图（flow×(W/112,H/64)、mask 已 sigmoid、res 直加） |
| `weights/npu/ifrnet_nowarp_out4.xml/.bin` | NPU IR（9.83MB，from `tmp/npu-probe`；含 GridSample 全图，613 节点全 NPU 分配） |
| `openvino/*.dll` | OpenVINO 2026.4.1 NPU-only 运行时（10 个 DLL，121.2MB）+ `include/openvino/c` 头（构建期） |
| `weights/ifrnet_f16.bin` | IFRNet-Vimeo90K 权重（36 层，f16，9.5MB；由 `export_ifrnet_xmx.py` 导出） |
| `weights/ifrnet_layers.json` | 权重层表（偏移/形状/激活），调试用 |
| `shaders/interp.vert/.frag` | 合成与一致性加权 |
| **`README.md` §一** | **当前状态卡（v9）：默认值、好窗/慢窗数字、延迟口径、已知限制（唯一「当前」入口）** |
| `MERGE_V9.md` | v9 合并 + r5 实测证据附录；v9 默认表 §2.5 / 建议配置 §4 |
| `docs/IFRNET.md` | IFRNet 全史：§1–§6 GPU/XMX v3（历史）；§7.1 v4–v6（历史）；**§7.2 v7–v9 当前摘要** |
| `OPT_NPU_ASYNC.md` | v9 组件报告：NPU async/staging/延迟 present（历史报告；默认以 README §一 为准） |
| `OPT_PRESENT.md` | v9 组件报告：alpha255 / immediate（同上） |
| `VIEW_MOTION.md` | v9 组件报告：t-mode3 仿真（同上；v9 修正了 SynthTBase） |
| `OPT_P0.md`、`OPT_PACING.md`、`OPT_QUALITY.md` | v8 报告：WGC 有界 drain / 真实 t + 低帧保护 / 画质 A1–A3（历史；`OPT_QUALITY.md` 原在 `xmx-framegen-optq/`，已补进 main） |
| `RESIZE_FIX.md`、`CLEANUP.md` | v7 报告：窗口 resize 自动跟随 / 代码清理（历史） |
| `LATENCY.md` | v6 报告：lag=2、动态早 Finish、present-all、`[lat]`（历史；早 Finish 现默认关） |
| `NPU_ASYNC.md` | v5 报告：depth=3 pending FIFO / WGC 零拷贝（历史） |
| `NPU_MVP.md` | v4 报告：NPU 同步 MVP（历史） |
| `docs/IFRNET_VERIFY_REPORT.md` | GPU/XMX v3 数值验证（历史快照） |
| `docs/PLANAR_PROTOTYPE.md` | planar 原型 v8=8.61ms（历史，不合并） |
| `docs/PERF_XMX.md` | XMX 纯计算吞吐（历史基准；探针源码已不在） |
| `docs/XEFG_CONTRACT.md` | XeFG 契约调研（历史研究，非当前路线） |
| `docs/README.md` | 文档地图 + 推荐阅读顺序（v9） |
| `build-mingw.ps1` | **唯一构建入口**（MinGW + glslc + 内嵌 SPIR-V，见 §七） |
| `legacy/`（原 `build.ps1` / `CMakeLists.txt` / `Makefile` / `cmake/embed_shaders.cmake`） | 旧 MSVC+CMake 路径存档（已废弃，不能构建当前版本） |
| `build-npu-selftest.ps1` + `tools/npu_selftest.py/.cpp` | NPU 模型/数值自测（模型或驱动变更时用） |
| `tools/npu_dump_check.py` | NPU 桥接数值对照（`XMX_NPU_DUMP_DIR` 落盘） |
| `latency_changes.diff` | v6 相对 v5 的 unified diff（存档） |
| `check-env.ps1` | 环境自检：运行环境（GPU/XMX/刷新率）+ 构建环境（vendor MinGW/glslc/Vulkan/openvino/NPU/python） |
| 工作区 `tools/` | `gpu_bench.py`（带 GPU 锁的基准）、`gpu_live.py`、`verify_ifnet.py`、`verify_interp_mean.py`、`RESULTS.md`、`BASELINE.md` |

---

## 十一、实际踩到的坑（都已在代码里修掉）

1. **Intel 驱动要求 `SHARED_NTHANDLE` 必须与 `SHARED_KEYEDMUTEX` 同时使用**，否则 `CreateTexture2D` 直接返回 `E_INVALIDARG`。单独用 NTHANDLE 在本机 100% 失败。
2. **系统自带的 `vulkan-1.dll` 是旧 loader**，不导出 `vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR` 和 `vkGetMemoryWin32HandlePropertiesKHR`。必须用 `vkGetInstanceProcAddr` 动态解析，不能静态链接。
3. **Intel Xe2 的 cooperative matrix 只有 `M=8 N=16 K=16`**，没有 16×16×16。着色器必须按 8×16×16 写，K 只有 16，9 邻域 x 2 通道塞不下，只能取 8 个 tap。
4. **glslang 的 KHR cooperative matrix 语法细节**：需要 `GL_KHR_memory_scope_semantics` 才能用 `gl_ScopeSubgroup`；`coopMatLoad` 是 5 参数 `(m, buf, element, stride, layout)`；布局常量叫 `gl_CooperativeMatrixLayoutRowMajor`（不是 `gl_MatrixLayoutRowMajor`）；`coopMatMulAdd` 有返回值。
5. **WRL 的 `ComPtr` 不做隐式转换**：`f(comptr)` 要写 `comptr.Get()`，`f(&comptr)` 要写 `comptr.ReleaseAndGetAddressOf()`。MSVC 也一样，只是以前没编译过所以没暴露。
6. **改了类成员后必须全部重编**。只重编一个 `.cpp` 会让两个编译单元对 `sizeof(Renderer)` 的认知不一致，成员全部错位——现象是尺寸莫名其妙变成 `712x0`（正好是共享句柄的值）。
7. **GLSL 文件不能带 BOM**。带 BOM 的 `.comp` 会让 glslc 报 `#version: Desktop shaders for Vulkan SPIR-V require version 140 or higher`，误导性极强。
8. **subgroup size 是 32**（实测），所以 `local_size_x` 必须凑满 32 个 lane，一次只处理 16 个像素，另一半 lane 参与矩阵运算但不写回。
9. **`WS_EX_TRANSPARENT` 不会让点击穿透**——它只影响绘制顺序，不改变命中测试。实测：窗口带该样式时 `WM_NCHITTEST` 仍返回 `HTCLIENT`，`WindowFromPoint` 也仍命中自己，**鼠标和触摸都会被挡住**。必须在窗口过程里对 `WM_NCHITTEST` 返回 `HTTRANSPARENT`，此时 `WindowFromPoint` 才会跳到下层窗口。程序启动时会打印一行自检日志确认这件事。

**第一次跑 / 排查链路**：先 `--no-ifnet`（或 `--no-ifnet --no-xmx`）确认「采集 → 覆盖层呈现」这条最容易出错的链路是通的，再开默认 IFRNet（`ifnet=1, npu=1`）。

---

## 十二、v9 摘要与历史索引（细节见 `MERGE_V9.md`、`docs/IFRNET.md` §7.2；当前状态看 §一）

默认 `ifnet=1, npu=1, lag=2, present=fifo`；`XMX_OVERLAY_ALPHA=255`、`XMX_T_MODE=3`、`XMX_NPU_DEFER_PRESENT` auto（FIFO=1/非FIFO=0）、
早 Finish off（exe sha256 `FF6F56B7…`，**v9 历史快照**，main 与 release 同一 exe；当前 exe hash 见 §一）。版本演进与数字一眼看完（v3–v8 为历史，v9 为当前；细节以各报告为准）：

| 版本 | 做了什么 | 实测（Arc 140V / Core Ultra 7 258V） |
|---|---|---|
| v3（GPU/XMX，`--no-npu` 回退；历史） | IFRNet 全网络走 GPU cooperative matrix + split-K（`docs/IFRNET.md` §1–§6） | **9.0–9.2ms/帧对**（基线 33.4ms → 3.7×）；PSNR 102.96dB；游戏里抢 ~42% GPU（游戏 54→34.5fps） |
| v4（NPU 同步 MVP，`NPU_MVP.md`；历史） | 整张 IFRNet 移到 Intel AI Boost NPU（OpenVINO C API）；GPU 只做 112×64 下采样 + `interp.frag` | NPU 桥 bench **4.00–4.04ms**（纯 infer 2.4–2.5ms）；out4 与 pyov(NPU) **逐位一致**；1080p 合成 PSNR **68–69dB**；重载下同步 wait 掉到 20–30 对/s |
| v5（NPU 异步，`NPU_ASYNC.md`；历史） | depth=3 pending FIFO（Start 提交 CB1 不等 → Finish 取最老 pending） | DDA 60→120；CB1 wait 4.5–5.5 → **0.00ms**；**RE9 WGC 1282×759 窗口 60→120**（24 窗口平均 ~56→111、峰值 62→124）；GPU 占用 **3d 2.9% + neural(NPU) 16.9%**（旧值） |
| v6（历史，`LATENCY.md`） | **`lag` 3→2 + 动态早 Finish（快时 depth=2、忙时 depth=3）+ 一对帧一次 present 完 + `[lat]` 打点** | 1080p 全屏 **45–60→90–120**；`提交→wait` 多数 17–25ms；`[lat]` **54–142ms**（含 ~70ms 旧猜测）；1282×759 仍 60→120 |
| v7（历史，`RESIZE_FIX.md` + `CLEANUP.md`） | **窗口 resize/无边框切换自动跟随**（0.5s 检测尺寸→重建 WGC/渲染器/覆盖层；`ResetRuntimeState()` 修重建后 fence/pending 残留）+ **代码清理**（−128 行；NPU 成功不再建 76MB GPU ifnet 回退资源；去重；SaveConfig 补 4 键；删死代码/死 binding） | 20:28 真 WGC resize：1682×1089→1920×1080，重建 **4.39s**，之后好窗 57–60fps（`[resize]` 日志）；DDA selftest：blockmatch 0.26–0.30s、NPU 2.0–2.6s、GPU ifnet 0.27s |
| v8（历史，`OPT_P0.md`/`OPT_PACING.md`/`OPT_QUALITY.md`） | **WGC 有界 drain（只留最新帧，治 backlog）** + `[grab] gap`/`[pace]`/`[lat]` 口径修 + **画质 A 档**（anti-ringing clamp / mask 按 t 重加权 / 静态早退）+ **t 用真实源时间戳** + **低帧保护**(15/18.5) + **早 Finish 默认关**（drain 后 A/B 反而差） | 35fps 满 GPU 状态：`[lat]` **225→87–91ms**、渲染 **32→41fps**（early 关）；drain 关 219ms 对照；画质离线 +0.37/0.53dB；t 旧 EMA 误差 33%→修；早 Finish 默认关 |
| v9（历史，`MERGE_V9.md`/`OPT_NPU_ASYNC.md`/`OPT_PRESENT.md`/`VIEW_MOTION.md`） | **NPU 异步**（staging out4 + start_async，epoch 7.9→1.9–3.2ms；defer present auto：FIFO=1/非 FIFO=0）+ **t-mode3**（2x：t=1−D/T̄；代理仿真，无视觉验证；v9 修正了 SynthTBase）+ **overlay alpha255 默认**（DWM GPU 7.1–7.7%→1.7–1.9%）+ `present=immediate` 可选 | 1080p WGC 好窗 source 57–60 → **57–60 对/s（115–120）**、`[lat]` **49–54**；慢窗 46–51 对/s（92–103）、`[lat]` **72–80**、drain 丢 14–23/2s；`[lat]` 不含 defer +1 对（≈17–21ms）+ scanout；opt6 重载 52fps 未在 v9 复测 |
| **v10（当前，`SIMPLIFY_CODE.md`）** | **v9 代码简化**（行为不变）：净 **−311 行**；env 27→11；默认日志 5 行/2s（`XMX_LOG_VERBOSE=1` 明细）；删 sync-NPU MVP / t_mode 1/2 / 死 API / VERIFY_LEGACY / DUMP_TENSOR / SWAP_IMAGES 等；修 `WgcCapture::Shutdown` 不清 `size_changed_`（resize 后多重建 1 次）；日志误名修 | DDA 同条件：19.8→40.0fps、`[lat]` 156.5 vs 156.8、epoch 3.06 vs 3.14（同 v9）；默认 WGC 未复测（同一异步路径） |

- **`lag` 口径**（`main.cpp`：新帧=pipeK−1、`r=pipeK−lag` ⇒ 滞后 **`lag−1` 源帧**）：
  v5 config `lag=3` ⇒ **2 源帧≈33.3ms**；v6 起 `lag=2` ⇒ **1 源帧≈16.7ms**；`lag=1` 未验证（v9 代码有 `NpuSlotPending` 保护，未实测）。
- **开关/回退（现 **22** 个，全表见 §八；v10 简化 27→11 后，v10.2–v10.5 低帧/诊断又扩回；全部按值解析 `=0` 关）**：`--npu` / `--no-npu`（GPU ifnet 9–11ms）/ `--no-ifnet`（块匹配 ~5ms）；模型或 OpenVINO 缺失自动回退 GPU ifnet。
  核心：`XMX_NPU_DEPTH=2..4`（默认 3）、`XMX_NPU_EARLY=1`（默认关）、`XMX_NPU_DEFER_PRESENT`（auto：FIFO=1/非 FIFO=0）、`XMX_T_MODE=0|3`（默认 3；0=旧 t=D/dt）、
  `XMX_OVERLAY_ALPHA=254`（旧 blend 回滚；默认 255）、`XMX_WGC_DRAIN=0`、`XMX_FPS_GUARD=0` / `XMX_FPS_GUARD_FORCE=1`、`XMX_LOG_VERBOSE=1`、`XMX_NPU_DUMP_DIR`、`XMX_TEST_REBUILD_AT`。
  已删（v10 固化/移除）：`XMX_NPU_SYNC` / `ASYNC_INFER` / `VERIFY_LEGACY` / `NO_EARLY`、`XMX_T_REAL`、`XMX_SWAP_IMAGES`、`XMX_IFNET_*`（A1–A3 固定开）、`XMX_FPS_GUARD_LO/HI`、`XMX_WGC_DRAIN_MAX`、`XMX_OVERLAY_NOREDIR/DWM`、`XMX_SPLITK`、`XMX_DUMP_TENSOR`；`DEPTH=1` ≡ 旧同步 MVP（已删）。
  **重载场景**（source 40–50）可试 config `present=immediate`（+alpha255 已是默认）→ opt6 round4 实测 52fps/srcEMA 59.5（v8 前数据；**v9/v10 未复测**，52fps 为推断）；immediate 可能撕裂，默认仍 FIFO。
- **已知限制**：1080p「稳定 60→120」尚未做到（好窗 57–60、慢窗 46–51，同一 exe 同源）；`[lat]` WGC 主用、DDA 自 v8 起也有（仅对照）、同模式 A/B 才可比；3x/4x 的 NPU e2e 未验；`t_mode3` 只对 2x、无视觉/GT A/B；`lag=1` 未实测。
- 细节：模型/张量布局/修复清单见 `docs/IFRNET.md` §2–§6（GPU/XMX v3 历史）；NPU 路径 v4–v9 见 §7（§7.2 为当前摘要）、`MERGE_V9.md`（v9 证据）；历史 v4–v6 见 `NPU_MVP.md`、`NPU_ASYNC.md`、`LATENCY.md`；GPU ifnet 基准见工作区 `tools/RESULTS.md`（GPU 时代历史）。
- **v7 窗口跟随**：游戏里切「窗口模式↔无边框窗口/改分辨率」约 0.5s 后自动重建（日志 `[resize] 窗口尺寸变化: 采集 WxH / 窗口 WxH（WGC）→ 重建采集+渲染器`）；
  NPU 模式重建 ~2–3s（DDA selftest；WGC 1080p 实测 **4.39s**）、块匹配 ~0.3s；`XMX_TEST_REBUILD_AT=秒[,秒…]` 可强制 DDA 重建做测试。
  详见 `RESIZE_FIX.md`。**v7 清理**详见 `CLEANUP.md`（删死代码/死 binding/去重/修 SaveConfig 键；NPU 成功时不建 GPU ifnet 回退资源，失败/npu=0 才建）。
- **v8 延迟/丝滑（历史数据）**：`[lat]` 之前很大一部分 = **WGC 帧池 backlog**（满池拿最老帧，3–4.5 源帧 60–120ms）；drain 后
  `[grab] gap` 4–6ms、`[lat]` 225→87–91ms。**早 Finish 默认关**（drain 后 early 命中率才 43% → 30% 调用做 2 个 Finish →
  present 连发阻塞 → A/B 32→41fps）。画质 A1/A2/A3（v10 起固定开）；`t` 改真实源时间戳差
  （旧 EMA 逐对误差 54–60%→修）。低帧保护 15/18.5。
- **v9 机理（证据链，不是 VTune 定论）**：1080p 慢窗（46–51 对/s、`[lat]` 72–80ms、drain 丢 14–23/2s）与 FIFO present 阻塞 ↔ WGC backlog 正反馈相关
  （presblk 0.40→7.12、grab 0.07→4.81ms/对）；源率实测仍 56–59 → 不是源掉帧。**alpha254 让 DWM 每帧全屏 blend**（GPU 7.1–7.7%→ alpha255 1.7–1.9%）；
  **alpha255+present=immediate → opt6 round4 52fps/srcEMA 59.5**（v9 未复测重载）；NPU 异步（staging+start_async）把 epoch 7.9→1.9–3.2；
  t-mode3 修正「转视角不线性」（v8 t=D/dt + burst present → 0.52x 后 3–5x 猛跳；t=1−D/T̄：CV 0.92→0.41、离群 66%→4.4%；代理仿真、无视觉/GT A/B）。
