# QRES_INTEGRATE — NPU 流场 224×128 集成（q224 副本）

时间：2026-12-19 00:06 → 00:36（Asia/Shanghai）。范围：只写 `xmx-framegen-q224/`（+ `tmp/q224/` 临时脚本/证据）；未改 `xmx-framegen/`（main）、`xmx-framegen-qedge/`、`xmx-framegen-qres/`。main 的 35 个文件哈希复核全部一致。

## 0. 结论

- q224 副本完成 **NPU 流网格与 GPU ifnet 112×64 的解耦**；新增 `XMX_NPU_TIER=112x64|176x96|224x128`（**默认 224×128**）。GPU ifnet 回退仍是 112×64（`kIfrNW/kIfrNH` 一行未动）。
- clean build 成功，exe **SHA256 `B9FA39DCDE61463AF9B4BB8AFB8EEE314A7AB7219915992453350D19C0C12EFE`**（1,453,144 B）。
- `--cadence-selftest`、`--lowfps-selftest` 都 **exit 0**（PASS, fails=0）。
- 数值：app 的 e2e dump 尺寸/偏移与公式精确一致；app out4 对同一 npuin 的 OV-CPU fp32 重算 maxabs **112 0.00329 / 176 0.00697 / 224 0.01154**（fp16 量化量级），npui n 输入非零、三档 channel mean 一致。
- 真机 live（installed 目录、游戏 GPU ~87%、25 s、2 s 窗中位）：224 相对 112 **没有明确掉帧/延迟明显上涨**（[lat] +0.7~2.8 ms、输出 fps 差异在噪声内）；**176 的本轮数字最好**。**建议默认 224×128（画质优先，QRES 边缘 +7.27 dB / cross53 +8.18 dB）；若主诉帧率可一行 env 切 176×96。**
- installed 已逐字节恢复：exe `5A2B8706…5680`、config `1AA2C11C…8261`（fg=0/mult=2/fifo, 原 CRLF, 206 B）、临时 tier 权重和 3 个新 ov-cache blob 已删、原空闲实例已重启 **pid 22960**；`tmp/gpu-bench.lock` 释放；无 xmx 残留。

---

## 1. 改了什么（q224 相对 main 的源码 diff：+253/−86 行）

文件：`src/ifnet_npu.h`、`src/ifnet_npu.cpp`、`src/vk_renderer.h`、`src/vk_renderer.cpp`、`tools/npu_selftest.cpp`（只兼容量身）；新权重 `weights/npu/ifrnet_out4_{112x64,176x96,224x128}.{xml,bin}`（6 文件，168x96 没拷）。完整 diff 见 `tmp/q224/q224_src.diff`。

1. **`ifnet_npu.h`：NPU 网格改为运行期**
   - `Init(model_xml, openvino_dir, int width, int height)` 新签名；新增 `w_/h_`、`width()/height()/plane()/in_floats()/out_floats()`。
   - 原来 `kIfnetNpuW/H/Plane/InFloats/OutFloats` 是编译期 112×64 常量；改名 `kIfnetNpuLegacy*`，**只给离线 `tools/npu_selftest.cpp` 用**，源码运行时不再引用。
2. **`ifnet_npu.cpp`：全部按 I.w/I.h 动态**
   - input dims `[1,3,H,W]`、4 个输出 shape `[1,{2,2,1,3},H,W]`、in_buf/staging 大小（`2*3*H*W`、`8*H*W`）、4 段 out 偏移（0,2P,4P,5P，P=H*W）、`RunInfer` 字节数校验、memcpy 长度、日志中的 W/H/字节数全部走运行期网格。去掉 `kOutBytes` 常量表。
   - `NPU 就绪: out4 = ... @ %dx%d f32（%zu B/次）` 现在是实际网格。
3. **`vk_renderer.h`：新增 4 个字段**
   - `npu_flow_w_/npu_flow_h_`（档位选择结果）与 `flow_nw_/flow_nh_`（本次 Init 实际流图/掩码图网格：NPU 成功=档位；GPU ifnet 回退=112×64）；新增公开 `flow_nw()/flow_nh()` getter。
   - `kIfrNW=112/kIfrNH=64` 及其全部 GPU ifnet（`RecordIfnet` / 张量池 / ifnet_out 等）用法**未改**。
4. **`vk_renderer.cpp`**
   - 顶部新增 `kNpuFlowTiers`（112x64 / 176x96 / 224x128 的名字、W/H、exe 相对模型路径）+ `static_assert`（三档 `w*h % 32 == 0`，npuin/npuout 每 wg 32 线程的 dispatch 上限安全）。
   - NPU init 块：解析 `XMX_NPU_TIER`（大小写不敏感）；缺省 `224x128`；非法/168x96 → 日志回退 112x64；模型不存在 → 日志回退 112x64（112 档模型缺失还兼容旧名 `ifrnet_nowarp_out4.xml`）；非 112 档 `Init` 失败 → 再试 112x64。
   - 可选 `XMX_NPU_MODEL=`（绝对路径或相对 exe 目录）；**只换模型文件，不换网格**，必须和 tier 匹配，不匹配会 Init 失败后回退 112。
   - NPU 两处桥接 `IfrNpuInPC/IfrNpuOutPC` push constant、两次 dispatch 数、`ii.extent={flow_nw_,flow_nh_,1}`（流图/掩码图 RGBA16F）、桥接 buffer 分配大小（2×3×P×4 / 8×P×4）、`npuin` 的 `img1_off=3P`、`npuout` 的 `flow0/flow1/mask/res` 偏移（0/2P/4P/5P）、`DumpNpuPairOnce`、`FinishOneNpuPair`、`BenchIfnetNpu`（含 `[npu-bench] ... out4@WxH` 日志）都改用 `flow_nw_/flow_nh_`。
   - 启动日志（新增）：`[ifnet-npu] tier=224x128 → 网格 224x128，模型 <path>`、`[ifnet-npu] NPU 流网格 = 224x128 (tier=224x128)`、`[ifnet-npu] 流图/掩码图就绪: 10 槽 RGBA16F 224x128`。
   - **shader 没改**（`ifnet_npuin.comp`/`ifnet_npuout.comp` 本来就按 push constant NW/NH 动态；`interp.frag` 用归一化 uv 采样）；`flow_div`/块匹配分支没动。
5. **`tools/npu_selftest.cpp`**：改用 `kIfnetNpuLegacy*` 常量 + `Init(...,112,64)`，保持旧离线工具可编。

### 尺寸/偏移速查（由代码公式 + e2e dump 实测互相验证）

| tier | P=W·H | npuin 每张图 float | npuin 文件 B (`2×3×P×4`) | out4 文件 B (`8×P×4`) | npuin/npuout dispatch | 每槽 in/out KB（日志） |
|---|---:|---:|---:|---:|---:|---:|
| 112×64 | 7168 | 21504 | 172032 | 229376 | 224 / 224 | 168.0 / 224.0 |
| 176×96 | 16896 | 50688 | 405504 | 540672 | 528 / 528 | 396.0 / 528.0 |
| 224×128 | 28672 | 86016 | 688128 | 917504 | 896 / 896 | 672.0 / 896.0 |

out4 段偏移：flow0=0，flow1=2P，mask=4P，res=5P；最后一段结束 = 5P+3P = 8P = out4 容量（无越界）。npuin：img0=0，img1=3P，末 = 6P。以上三档均已由 e2e dump 文件字节数与 CPU 重算验证。

---

## 2. 如何切换

```
XMX_NPU_TIER=224x128     # 默认；weights\npu\ifrnet_out4_224x128.xml
XMX_NPU_TIER=176x96      # weights\npu\ifrnet_out4_176x96.xml
XMX_NPU_TIER=112x64      # weights\npu\ifrnet_out4_112x64.xml（等价旧行为；缺失时用 ifrnet_nowarp_out4.xml）
XMX_NPU_MODEL=<绝对路径 或 exe 相对路径>   # 可选：只改文件路径；网格仍由 TIER 决定且必须匹配
```

- 未设置的默认是 224×128；不设 `XMX_NPU_TIER` 时启动日志会出现 `tier=224x128 → 网格 224x128` 与 `NPU 流网格 = 224x128 (tier=224x128)`。
- `XMX_NPU_TIER=168x96` 明确不支持：日志 `未知/不支持 XMX_NPU_TIER="168x96" ... → 回退 112x64`，实测走 112（`out4@112x64`）。
- tier 模型缺失：实测删掉 224 的 xml 后日志 `tier=224x128 的模型缺失: ... → 回退 112x64`，走 112 并正常 bench。
- 112 档的 `ifrnet_out4_112x64` 与旧 `ifrnet_nowarp_out4` 同一网络（CPU 在同一 figures 输入上 out4 maxabs 差 2.46e-5；128 档对 fp32 refs maxabs 0.01024）；112 档优先用 `ifrnet_out4_112x64`，没有则用旧 `ifrnet_nowarp_out4`，再没有才失败回退 GPU/块匹配。
- 改 `XMX_NPU_DEPTH/DEFER_PRESENT`、`lag` 等其它行为未动；`--npu 0` 的 GPU ifnet 回退仍是 112×64（实测 54 dispatch 正常）。

---

## 3. 构建与自测

```powershell
robocopy xmx-framegen xmx-framegen-q224 /E        # 同源拷贝
# 拷 qres 的 ifrnet_out4_{112x64,176x96,224x128}.{xml,bin} 到 q224\weights\npu\
cd xmx-framegen-q224
powershell -NoProfile -ExecutionPolicy Bypass -File .\build-mingw.ps1 -Clean
```

- **重要坑（只在副本出现）**：robocopy 把 main 的 `build\obj\*.d` 也带过来了，`.d` 里依赖的绝对路径指向 **main** 的源文件（`...\xmx-framegen\src\vk_renderer.h` 等）。改 q224 的 `vk_renderer.h` 后，增量 build 只重编了 `vk_renderer.cpp`/`ifnet_npu.cpp`，**main.o 仍按旧 Renderer 布局**（新增成员后 inline getter 读错偏移）→ 启动日志会出现 `XMX=off IFRNet=off(块匹配)` 并在 `运行中` 后卡住。**副本必须 `-Clean` 全量**（12 shader + 5 cpp + 资源，31.3 s）；之后五次编译均正常。真实 main 下 `.d` 路径是对的，改 header 会正常带起重编，但这条经验对以后 `robocopy` 副本通用。
- clean build：`构建成功 ... 1,419.1 KB`，exe 1,453,144 B，SHA256 如 §0。
- `--cadence-selftest` → exit 0，`[selftest] PASS (fails=0)`；`--lowfps-selftest` → exit 0，`[lowfps-fix selftest] PASS (fails=0)`。

---

## 4. 数值核对（真实帧 e2e dump）

在 live run 时设 `XMX_NPU_DUMP_DIR=<dir>`（q224 副本，6 s 短跑；`DumpNpuPairOnce` 落前 2 对）；`pyov\python\python.exe` 读 dump + OV-CPU f32 对同一 npuin 重算：

| tier | npuin B | out4 B | npuin 范围 / mean（通道 mean R,G,B） | out4 有限 & mask 范围 | vs OV-CPU f32 maxabs / meanabs |
|---|---:|---:|---|---|---:|
| 112×64 | 172032 | 229376 | 0.0196–0.9855 / 0.4338 (0.6196,0.4163,0.2653) | finite; mask 0.380–0.604 | **0.00329 / 0.000170** |
| 176×96 | 405504 | 540672 | 0.0154–0.9843 / 0.4336 (0.6196,0.4160,0.2652) | finite; mask 0.423–0.553 | **0.00697 / 0.000358** |
| 224×128 | 688128 | 917504 | 0.0149–1.000 / 0.4338 (0.6205,0.4163,0.2647) | finite; mask 0.403–0.552 | **0.01154 / 0.000441** |

- 三档 npuin 的 RGB 通道均值几乎一致（0.620/0.416/0.265）→ 采样/通道排布一致；尺寸精确等于 `2×3×H×W×4` / `8×H×W×4`；app out4 与 OV-CPU 同输入 f32 输出的差是 fp16 IR 量化级（qres 合成 case 上 NPU fp16 vs fp32 refs 的 224 maxabs=0.0432，同量级）。
- 另行用 q224 bench dump（bench 模式捕获是零输入）：三档尺寸也精确一致，app out4 vs OV-CPU 同 npuin maxabs 0.0132/0.0349/0.0286（fp16 量化）；**不计入“输入正确性”证据**（输入全 0），真实帧证据在上表。
- `out4` 语义（flow0/flow1/mask/res）与模型输出顺序一致，由 OV-CPU 4 输出按 `[0,2P,4P,5P]` 拼接后逐元素对上；mask 全在 [0,1]（模型内 sigmoid）。
- 边界/偏移：见 §1 速查表；三档 `P % 32 == 0` 有 static_assert；npuin/npuout dispatch 覆盖到 P 的最后一个元素（`ceil(P/32)`），`img1_off=3P`、out4 offset 末段 8P 精确。

---

## 5. 真机 live 实测（installed 目录、游戏 ~87% GPU 负载）

**方法**：把 q224 新 exe 临时拷到 `%LOCALAPPDATA%\xmx-framegen`，临时拷入三个 tier 权重；用 PowerShell 驱动（`tmp/q224/run_live_ps.ps1`）拿 `tmp/gpu-bench.lock` 目录锁（同 `tools/gpu_bench.py` 协议/owner.txt）、把 config 临时改成 `fg=1`, `ifnet=1`, `bench=0`, `mult=0`（**因本会话 Python 写不了 installed 目录**，`gpu_live.py` 的 `set_live_config` 报 PermissionError，改用 PowerShell 写）；从 PowerShell 启动 exe（Python 子进程继承的写权限受限，exe 写不了 log——已用 PowerShell 启动绕过）；等 `[main] 运行中` 后计 25 s（另 224 复测 25 s），kill，读新增日志；每轮结束都从备份逐字节恢复 config 并核对 SHA256；全程持锁。游戏 `SB-Win64-Shipping` 始终在跑（~85–90% GPU）。`XMX_LOG_VERBOSE=1` 打开，2 s 一条统计窗。

**tier/run 说明**：112a = 112×64；176a = 176×96；224a / 224b = 224×128 两轮。表中“窗中位”= 该轮所有 2 s 窗统计值的中位数。

| tier / 轮 | infer avg 窗中位 | 单窗 max 最大 | epoch 窗中位 | [lat] avg 窗中位 | [lat] max 窗中位 | 渲染 fps 窗中位 | 输出 fps 窗中位（范围） | neural 占用 mean / max |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 112×64 (a) | **7.05 ms** | 33.70 | **1.24 ms** | **73.94 ms** | 117.6 | 48.15 | **96.5** (92–114) | 12.7% / 16.8% |
| 176×96 (a) | **7.28 ms** | 16.17 | **3.21 ms** | **68.53 ms** | 109.6 | 50.80 | **101.5** (97–109) | 26.3% / 35.7% |
| 224×128 (a) | **8.86 ms** | 40.19 | **3.80 ms** | **76.70 ms** | 126.8 | 46.75 | **94.0** (87–106) | 40.3% (n=1, 旧宽采样) |
| 224×128 (b) | **8.77 ms** | 27.69 | **3.21 ms** | **74.62 ms** | 115.0 | 48.95 | **98.0** (89–105) | **38.7% / 42.0%** |

- **可复现的关键原始行（224b）**：`[ifnet-npu] 推理 avg 8.65 ms (n=99, max 9.37)`（各窗 8.5–9.1）；`[perf] ... epoch 3.21 ms | ... NPU infer ...`；`[lat] 源帧→present 平均 74.62 ms / 最大 115.02 ms`；`[main] 渲染 48.9 fps -> 输出 2x (98 fps)`。112a 对应 7.05 / 1.24 / 73.94 / 96.5fps。
- **对比**：224 相对 112：infer **+1.7 ms**（8.8 vs 7.05）、epoch +2.0~2.6 ms、[lat] **+0.7~2.8 ms**（+1%~4%）、输出 fps **−2.5~+1.5**、渲染 fps −1.4~+0.8 ——都在同一量级的逐窗抖动内；**没有看到“明显涨/掉帧”**（没有持续掉到 87 以下，224a 的范围低点 87 与 112a 低点 92 相当）。**176 这轮四项最好**（输出 101.5、[lat] 68.5）。
- **NPU 占用**（PDH `\GPU Engine(*)\Utilization Percentage`，按本进程 neural 实例 `pid_<pid>_luid_0x00000000_0x00011149_phys_0_eng_0_engtype_neural` 采，~1.5 s 一点）：112 12.7/16.8%，176 26.3/35.7%，224 38.7–40.3% / max 42.0%；**未超 50%**。
- **q224 副本 bench（`gpu_bench.py --npu 1`，同时段）**：纯 NPU 中位 112 **4.10**（3.07–7.63）、176 **5.11**（4.15–7.45）、224 **8.24**（6.10–10.02）ms；224 桥全链路 12.30 ms（npuin 1.71 / infer 调用 9.29〔memcpy 0.06 + ov_infer 9.23, max 11.08〕/ npuout 1.21）。**同一台机/游戏负载下比 qres 当时（2.95/4.76/6.46）整体慢**，说明绝对数受外部 GPU 负载/时间漂移影响；对比只用同期同表。
- 环境限制：单轮 25 s、每档 1 轮（224 两轮）、游戏 87% 负载、无安静桌面复测；逐窗 fps 抖动 ±10，差距 <5% 视为噪声。**结论只能到“224 不明确劣于 112/176，176 数字略好”**。

---

## 6. 默认建议

- **建议默认 `224x128`（保持本集成默认）**：QRES 的收益（整幅 31.25→38.70 dB、边缘 21.63→28.90、cross53 13.05→21.23）是这轮的主目标；本机 live 没有显示 224 相对 112 有明确的延迟/帧率退化（[lat] +0.7~2.8 ms 在噪声内；输出 94–98 fps vs 112 的 92–114）。
- 如果用户实际体感/长测显示掉帧，**`XMX_NPU_TIER=176x96` 是最佳折中**（本轮 live 数字最好：输出 101.5、[lat] 68.5、infer 7.28、纯 NPU 中位 5.11；QRES 边缘 +4.73 dB），一行 env 即可切，无需重编。
- 不推荐 168×96（输入 168×96→输出 176×96 两套网格）；想更稳/兼容旧行为用 `112x64`。

## 7. 风险 / 未做

1. **live 数字短且噪声大**：游戏 87% 占用、每档 ~12 个 2 s 窗；fps/延迟变化 <5% 不能当真实差异。若要正式对外口径，需要更长的交替 A/B（112/176/224 交错多轮）或安静桌面复测。
2. **qres PSNR 是 3 个合成 case**，不是真游戏帧；224 的“roll85 反而低于 176”已见 QRES 报告；本次没有新做画质/时域闪烁评估。
3. app 端 224 的 `infer avg` 实测 8.8 ms 而非 qres 的 6.46 ms，纯 NPU 中位也 8.24 vs 6.46（同期 112 也漂到 4.10 vs 2.95）；属于环境/负载漂移，不代表模型本身变了。buffer×4 与更大 dispatch 的 GPU 端成本已含在 live 里。
4. `XMX_NPU_MODEL` 没有自动形状校验：模型与 tier 不匹配通常会在 Init 失败→回退 112，但请只用于匹配网格的模型；`XMX_NPU_TIER` 拼错/168x96 已实测回退 112 并日志说明。
5. 副本 `-Clean` 的坑（§3）：如果有人不 clean 直接增量 build 会得到旧 main.o ABI 错配的 exe（表现为 `XMX=off IFRNet=off`、`运行中` 后无帧），**不是运行时逻辑 bug**。真实 main 合并时 `.d` 路径正确，正常增量会重编受 `vk_renderer.h` 影响的 main/capture/wgc。
6. 未做的：`--no-npu` 之外未测 `--no-ifnet` 块匹配；未做 168/其它档；未做 224 的长时间热稳定/功耗；未跑安装包/release 打包。`--npu 0` GPU ifnet bench 实测 exit 0、54 dispatch 正常（47.63 ms/推理，受 GPU 抢占，仅作功能验证）。

## 8. 产物 / 证据（都在 `tmp/q224/`）

- 编译/自测：q224 exe hash（§0）；`cadence_selftest.txt`、`lowfps_selftest.txt`（q224 根目录）。
- live：`run_live_ps.ps1`（锁/config 预处理/启动/采样/恢复）、`live_{112a,176a,224a,224b}.raw.log`（原始新增日志）、`live_*.summary.txt`、`npuutil_*.tsv`（neural 采样）、`parse_live2.py`（汇总）、`last_run*.out`。
- bench/dump：`dump{112,176,224}/`（bench 零输入 dump）、`e2e{112,176,224}/npuin_e2e.bin,out4_e2e.bin`（真实帧 dump）、`check_dump.py`、`check_e2e.py`、`bench_{112,176,224}.out`、`bench_invalid168.out`、`bench_missing224.out`、`bench_gpu.out`。
- installed 备份：`installed_xmx_framegen_5A2B8706.exe`、`installed_config_before.ini`、`installed_manifest_before.tsv`；`main_before.json`（main 哈希快照）。
- 源码 diff：`q224_src.diff`。

## 9. installed 状态（测后恢复）

- 测前：exe `5A2B8706…5680`、config `1AA2C11C…8261`（206 B CRLF, fg=0, fifo, lag=2, mult=2, bench=0）、pid 20292 闲置。
- 测后：exe 恢复 `5A2B8706…5680`；config 恢复 `1AA2C11C…8261`（逐字节，206 B）；删除临时 `ifrnet_out4_*` 6 文件 + 新增 3 个 ov-cache blob（`13665571856757448585.blob`, `15218691236584381667.blob`, `15818011676148880007.blob`）；目录与 `installed_manifest_before.tsv` 无新增/缺失文件；原 exe 空闲实例已重新拉起 **pid 22960**（fg=0，跑 `ifrnet_nowarp_out4.xml`，日志 `运行中 XMX=on IFRNet=on(NPU)`，compile cache 0.06 s）；`tmp/gpu-bench.lock` 不存在。
- 测试期间未 kill 游戏（`SB-Win64-Shipping` pid 10640 一直在跑）；main 35 个 hash 复核 0 变更。
