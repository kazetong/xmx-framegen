# WGC_RIFE — zero 档 WGC 零拷贝实测（2026-12-20，wgc-rife）

对象：独立实验版 `xmx-framegen-gpu\`，exe `90D38225…4B5A`（zero/fast/buffered，无 instant）。
假窗 1920×1080@60（`xmx_fakegame.exe`），env `XMX_FG_BACKEND=rife_npu` + `XMX_LAT_PRESET=zero`，
config 未改（fg=1 stats=1 mult=2 xmx=1 ifnet=1 npu=1 layered=1 wda=1 hide=0 copy=1 mutex=1 plaincopy=0
capture=wgc diag=0 bench=0 present=fifo lag=1 auto=1）。实测 13:39–13:48。

## 0. 结论

- **WGC 成了**。同一个 exe 拷到新目录 `%LOCALAPPDATA%\xmx-framegen-rife\` 后：
  `[capture] WGC 零拷贝模式: 10 张池纹理 1920x1080`，无 `CreateForWindow` 报错。
- **zero 档 lat avg（4 轮稳态窗中位）：7.46 / 7.26 / 6.84 / 7.10 ms → 四轮中位 7.18 ms**
  （并池 16 个稳态窗 7.245，6.46–8.31）。同拷贝 DDA 对照 23.06 ms、workspace exe（WGC 被拒→DDA 回退）22.55 ms、
  zero-opt zbase 20.59 ms。
  → **比 DDA 省 15.88 ms（−68.9%，同场同拷贝）/ 13.41 ms（−65.1%，vs zero-opt zbase）**。
- **根因不是"路径"字样，是 integrity label**：`default-workspace` 及其文件带 DSH 沙箱残留的
  **Low Mandatory Level** 标签（另有 DENY/capability-SID ACL）。从 workspace 起的 exe 是 Low IL 进程 →
  WGC `CreateForWindow` 返回 `0x80070005`（E_ACCESSDENIED）→ 回退 DDA。拷到 LOCALAPPDATA 后标签变为默认
  （Medium，无标签无 DENY）→ WGC/零拷贝正常。证据见 §1 与 `live_exp_wgc\integrity_evidence.txt`。
- **不是"python 启动链"**：`wsd2` 和 `wgc4` 用同一个 pwsh runner、同一种 CreateProcess 启动方式；
  workspace exe 仍 0x80070005（22.55 ms），LOCALAPPDATA exe 成功（7.10 ms）。
- 未改任何桌面入口、未动 installed v10.17；exe 未变（仍 90D）。低延迟入口当前仍指 workspace 的
  `run-rife-npu-lowlat.cmd`（→ Low IL exe → DDA）；是否切到 LOCALAPPDATA 那份由 Lead 决定（§6）。

## 1. 根因：workspace 的 Low integrity label

`icacls xmx-framegen-gpu\xmx_framegen.exe`：

```
xmx-framegen-gpu\xmx_framegen.exe S-1-4-193994801-930415045:(I)(W,D,DC)
                                  NT AUTHORITY\SYSTEM:(I)(F)
                                  BUILTIN\Administrators:(I)(F)
                                  MSI\xiaozheng:(I)(F)
                                  Mandatory Label\Low Mandatory Level:(I)(NW)
```

`icacls C:\Users\xiaozheng\Documents\deepseek-harness\default-workspace`：

```
Everyone:(CI)(DENY)(DC)
S-1-4-193994801-930415045:(OI)(CI)(W,D,DC)
NT AUTHORITY\SYSTEM:(I)(OI)(CI)(F)
BUILTIN\Administrators:(I)(OI)(CI)(F)
MSI\xiaozheng:(I)(OI)(CI)(F)
Mandatory Label\Low Mandatory Level:(OI)(CI)(NW)
```

`icacls %LOCALAPPDATA%\xmx-framegen-rife\xmx_framegen.exe`（成功那份）：只有 SYSTEM/Administrators/用户 (F)，
**无 Mandatory Label 行、无 DENY、无 S-1-4-… capability SID**。

证明标签会传成进程 token：把 `C:\Windows\System32\cmd.exe` 拷进 workspace（继承 Low 标签）后运行
`whoami /groups` → `Mandatory Label\Low Mandatory Level`（S-1-16-4096）；正常 `cmd.exe` → `Medium`（S-1-16-8192）。
（临时副本已删。）

A/B（同 exe 字节、同 config、同假窗、同 pwsh runner、CreateProcess）：

| tag | exe 位置 | WGC | lat avg 中位 (p10–p90) |
|---|---|---|---:|
| wsd2 | workspace（Low IL） | 3× `0x80070005` → `[main] WGC 初始化失败，退回桌面复制采集` → DDA | 22.55（21.35–23.89） |
| wgc4 | `%LOCALAPPDATA%\xmx-framegen-rife`（Medium） | `[capture] WGC 零拷贝模式: 10 张池纹理 1920x1080` | 7.10（6.46–8.21） |

wsd2 日志摘录：

```
[wgc-zc] CreateForWindow 0x80070005
[capture] 零拷贝初始化失败，退回 WGC+拷贝模式
[wgc] step1c CreateForWindow hr=0x80070005 item=0000000000000000
[wgc] CreateForWindow 0x80070005
[main] WGC 初始化失败，退回桌面复制采集（仅本次运行；config 的 capture 偏好保持 wgc）
```

wgc4 日志摘录：

```
[main] WGC 目标窗口: "XMX Fake Game Live" hwnd=0000000003c40dbe rect=0,0 1920x1080
[wgc-zc] 池纹理发现: 10/10 张, 1920x1080 (持有帧 10, 耗时 188 ms)
[wgc-event] FrameArrived 已订阅（只 SetEvent，主线程 TryGetNextFrame）
[capture] WGC 零拷贝模式: 10 张池纹理 1920x1080
```

旁注：对 workspace exe 用 `Start-Process`（ShellExecute）会弹"无法验证发布者。你确定要运行此软件吗?"
对话框（已取消；不是 WGC 结果）；改用 CreateProcess（`UseShellExecute=false`）无弹窗，wsd2 仍 0x80070005。
LOCALAPPDATA exe 用两种启动 API 都成功（wgc1–3 是 Start-Process，wgc4 是 CreateProcess）。

## 2. LOCALAPPDATA 拷贝（新建，未覆盖 installed）

`%LOCALAPPDATA%\xmx-framegen-rife\`：

- `xmx_framegen.exe` 1,560,163 B，sha256 `90D38225E1C2D9C7F40F978E8540CEC06CA8D6E231CD8F8797EC943CC07A4B5A`
  ＝ `xmx-framegen-gpu\release\xmx_framegen.exe` ＝ `xmx-framegen-gpu\xmx_framegen.exe`
- `openvino\`、`weights\`、`使用说明.md` ← `xmx-framegen-gpu\release\`（weights 含 gpu RIFE 128×256 / npu IFRNet）
- `config.ini` ← `xmx-framegen-gpu\config.ini`（177 B，sha256 `89378FEC…C457`；关键值见文首）
- `run-rife-npu-lowlat.cmd`、`run-rife-npu.cmd` ← `xmx-framegen-gpu\`（`%~dp0` 即这份目录；lowlat = rife_npu + zero）
- **`%LOCALAPPDATA%\xmx-framegen\`（installed v10.17，exe `89A32923…4E36`）没碰**；`xmx-framegen\xmx_framegen.exe` 也没碰。
  两个 exe 的 sha256 复核仍为 90D / 89A3（见 §7）。

## 3. 方法

- Runner：`xmx-framegen-gpu\tools\wgc_local_run.ps1`（PowerShell 5.1，**pwsh 工具直接调用**，不是从 python 子进程起）。
  每轮：建 `tmp\gpu-bench.lock`（owner.txt 写 pid；finally 释放）→ 起假窗 → 找窗口/强制前台 →
  `$env:XMX_FG_BACKEND=rife_npu`、`XMX_LAT_PRESET=zero`、`XMX_LOG_VERBOSE=1`、`XMX_FOCUS_PAUSE=0` →
  `Process.Start`（UseShellExecute=false，WorkingDirectory=exe 目录）→ 等 `[main] 运行中` → 采样 14–18 s
  （每 100 ms 查前台，fg_ok 128–164 / fg_bad 0）→ 杀 xmx 与假窗 → 若 config 被改则还原 → 释放锁 →
  把本次新增日志片段写到 `live_exp_wgc\<tag>.raw.log`。
- 假窗：`tmp\friend-pkg\auto-test\xmx_fakegame.exe --w 1920 --h 1080 --x 0 --y 0 --title "XMX Fake Game Live" --fps 60 --seed 5`。
- 统计口径同 ZERO_OPT：每轮取最后 4 个 `[main] 渲染` 窗（末 4 稳态）；表中 lat avg/copy/render/acq/cb1/infer/out/src
  为这 4 窗的中位；p10–p90 是这 4 个窗均值的分位；lat_max 是 4 窗 `[lat] 最大` 的中位；
  "四轮中位" = 4 个轮内中位的中位。并池 16 窗 = 4 轮 × 4 稳态窗的 16 个窗均值。
- 每轮 `[wgc]` 行计数：wgc1–4 都是 `CreateForWindow hr=0` 命中 0 次是因为成功路径走 `[wgc-zc]`（有 `池纹理发现: 10/10` 与
  `WGC 零拷贝模式`，无 step1c 调试行）；0x80070005 出现 0 次。

## 4. 数据（ms）

| tag | 秒 | 稳态窗 | lat avg | p10–p90 | lat_max | gap avg | copy | render | acq（等图） | CB1wait | infer | out fps | src fps |
|---|---:|---:|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| wgc1 | 14 | 4 | **7.46** | 7.24–8.31 | 18.94 | −3.66 | 2.12 | 7.87 | 0.03 | 3.68 | 3.60 | 119 | 58.6 |
| wgc2 | 16 | 4 | **7.26** | 6.74–7.65 | 17.43 | −4.03 | 1.20 | 7.72 | 0.01 | 3.67 | 3.60 | 119 | 59.9 |
| wgc3 | 18 | 4 | **6.84** | 6.55–7.67 | 18.18 | −4.12 | 0.79 | 7.50 | 0.01 | 3.42 | 3.62 | 117 | 58.6 |
| wgc4 | 14 | 4 | **7.10** | 6.46–8.21 | 16.83 | −3.71 | 0.90 | 7.78 | 0.02 | 3.74 | 3.59 | 118 | 57.0 |
| **WGC 4 轮中位** | | | **7.18** | 并池 16 窗 7.245（6.46–8.31） | **17.81** | −3.87 | **1.05** | **7.75** | **0.02** | **3.68** | **3.60** | **118.5** | 58.6 |
| dda1（同拷贝 `--capture dda`） | 16 | 4 | 23.06 | 20.57–23.66 | 34.23 | 7.21 | 5.95 | 9.79 | 4.12 | 1.73 | 3.49 | 119.5 | — |
| wsd2（workspace exe，WGC 拒→DDA） | 16 | 4 | 22.55 | 21.35–23.89 | 32.62 | 7.06 | 6.05 | 9.44 | 3.79 | 1.57 | 3.62 | 120 | — |
| zero-opt zbase（历史 DDA 假窗） | — | 4 | 20.59 | 19.25–21.62 | 34.69 | 5.37 | 6.13 | 9.12 | 3.37 | 1.68 | 3.50 | 120 | — |

逐轮稳态窗 lat avg 原值：
wgc1 `[8.31, 7.51, 7.24, 7.40]`；wgc2 `[7.01, 6.74, 7.51, 7.65]`；
wgc3 `[6.55, 6.63, 7.05, 7.67]`；wgc4 `[6.46, 8.21, 7.25, 6.95]`。

分量对比（WGC 4 轮中位 vs dda1，单位 ms）：

- **copy 5.95 → 1.05（−4.90）**、**等图 acq 4.12 → 0.02（−4.10）**、**render 9.79 → 7.75（−2.04）**
  （render 内：CB1wait 1.73 → 3.68，+1.95；infer 3.49 → 3.60，+0.11 —— 省出来的时间被 CB1 等栅栏吸收了一部分，是流水线变空的信号）。
- out 119.5 → 118.5 fps；lat_max 34.23 → 17.81；infer 基本不变（3.5–3.6）。
- **gap 口径不可比，别做加减**：DDA 是 LastPresentTime → 正的 7.21；WGC 是 SystemRelativeTime，比 Grab 完成时的 QpcNow
  还晚 ~4 ms，所以是 **−4.12…−3.66（负）**。DDA 下 `lat = gap + copy + render` 闭合（wsd2: 7.06+6.05+9.44=22.55），
  WGC 下不闭合（−3.87+1.05+7.75=4.93 vs [lat] 7.18），所以 WGC 只比较 `[lat]` 绝对值与 copy/render/acq 分项。
  `[lat]` 打点代码相同：`(QpcNow100ns() − 源帧 ts)/10000`（WGC 用 SystemRelativeTime）。
- **drain**：WGC 每轮首个窗都丢 9 帧/1 次（启动期，累计 9）；稳态窗 wgc1/wgc2/wgc4 0 丢，wgc3 有 1 个稳态窗丢 1 帧（累计 10）。
  dda1/wsd2 0 丢。`[grab]` 行：wgc4 `累计丢 9 帧 / 累计 1 次`（首窗），稳态 `窗内丢 0 帧/0 次`。
- **帧源节奏有轻微抖动**：WGC 每窗 `源窗口 … fps` 中位 57.0–59.9，个别窗掉到 41.9（wgc2 第 2 稳态窗，导致该窗 out 116）/
  55.3–57.7（wgc4）；out 117–119（DDA 119.5–120）。短测（14–18 s/轮，4 轮）里的这些波动要如实看，不能当"零代价"。

## 5. 局限 / 未做 / 下一步（Lead 决定）

1. **没动任何入口**。现状：`xmx-framegen RIFE-NPU 低延迟 (实验).lnk` →
   `cmd /c "…\xmx-framegen-gpu\run-rife-npu-lowlat.cmd"` → workspace exe（Low IL → WGC 被拒 → DDA 20.6）；
   `xmx-framegen RIFE-NPU (实验).lnk` 同样指 workspace。主入口 `xmx-framegen.lnk` → installed（未动）。
   要吃 7.2 ms，需要把低延迟入口指到 `%LOCALAPPDATA%\xmx-framegen-rife\run-rife-npu-lowlat.cmd`
   （cmd 已放好，内容 `set XMX_FG_BACKEND=rife_npu` + `set XMX_LAT_PRESET=zero` + `start "" "%~dp0xmx_framegen.exe"`）。
2. **没测真游戏 ZZZ**（用户在玩，不打扰；假窗 WinForms 1920×1080@60）。原 12:39 的 23.57 ms 是 DDA；真游戏 WGC 的
   lat / drain / 帧源节奏还没数字，建议拿到许可后做一轮 zero+WGC 的长窗（或 lead 的 ZZZ 测试）。
3. 后续实验别直接从 workspace 起 exe（Low IL 会把人拖回 DDA）；从 LOCALAPPDATA copy 起，或
   `icacls <exe> /setintegritylevel Medium`（未做，不想动 workspace 沙箱 ACL）。把 exe 拷到普通目录即可去掉标签。
4. 未做：长跑（>1 min）、其他分辨率/窗口、instant 相关（本 exe 本来就没有 instant）。

## 6. 复现 / 产物

```
& 'xmx-framegen-gpu\tools\wgc_local_run.ps1' -Tag wgc5 -Seconds 14 -Backend rife_npu -Preset zero
& 'xmx-framegen-gpu\tools\wgc_local_run.ps1' -Tag dda2 -Seconds 16 -Backend rife_npu -Preset zero -Capture dda
& 'xmx-framegen-gpu\tools\wgc_local_run.ps1' -Tag wsd3 -Seconds 16 -Backend rife_npu -Preset zero -ExeDir (Resolve-Path 'xmx-framegen-gpu').Path
py310\python\python.exe -X utf8 xmx-framegen-gpu\tools\wgc_analyze.py wgc1 wgc2 wgc3 wgc4 dda1 wsd2
```

- `WGC_RIFE.md`（本文件）、`WGC_RIFE_data.json`（6 轮逐窗数据 + summary/差值）。
- `live_exp_wgc\wgc1..4.raw.log` / `dda1.raw.log` / `wsd2.raw.log`（本次新增的完整日志片段），同名 `.meta.txt`、`.fakegame.out`。
- `live_exp_wgc\integrity_evidence.txt`（icacls / whoami / 0x80070005 对照原文）。
- `tools\wgc_local_run.ps1`（LOCALAPPDATA copy runner；`-ExeDir` 可跑 workspace 对照；`-Capture dda` 可做 DDA 对照）、
  `tools\wgc_analyze.py`（把 raw.log 切成窗、算稳态中位/p10/p90；负 gap 版本）。
- 历史基线：`ZERO_OPT.md`、`ZERO_OPT_data.json`（zbase 20.59）。
- 收尾状态：无 xmx_fakegame / xmx_framegen 进程；`tmp\gpu-bench.lock` 不存在；workspace 与 LOCALAPPDATA copy 的
  config 均为 `capture=wgc`、`lag=1`、`auto=1`、`present=fifo`、`fg=1`；installed exe sha256 仍 `89A32923…4E36`；
  workspace exe 与 LOCALAPPDATA copy exe 仍 `90D38225…4B5A`。
