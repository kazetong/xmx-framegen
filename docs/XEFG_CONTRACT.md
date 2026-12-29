# XeFG（XeSS Frame Generation）契约分析 · 修订版

> **历史快照（原文 2026-12-14 调研）** — 结论仅代表当时版本；**当前 = v9，见 `README.md` §一**。
> 本文旧默认/旧 exe 已过时：2026-12-14 XeFG 契约调研，非当前路线（当前默认是 IFRNet on NPU v9）；无后续实现。保留作证据，勿按本文配当前版本。

数据来源（全部为官方原件）：
- `intel/xess` 仓库 `inc/xess_fg/`：`xefg_swapchain.h`(23KB)、`xefg_swapchain_d3d12.h`(15KB)、`xefg_swapchain_debug.h`
- `intel/xess` 仓库 `inc/xell/`：`xell.h`、`xell_d3d12.h`
- `samples/basic_sample_frame_generation/basic_sample.cpp`（1623 行，官方集成样例）
- 集成层参考：OptiScaler `XeFG_Dx12.cpp`（commit 21416401）

> 修正：上一版我以为 FG 头文件不在公开仓库，实际上在 `inc/xess_fg/`，是公开的。
> 闭源的只有 `bin/libxess_fg.dll` 这个二进制本体。

## 一、许可：**允许再分发**

`LICENSE.txt` 原文：

> **Use and Redistribution.** You may use and redistribute the software, which is provided in binary form only,
> (the "Software"), without modification, provided the following conditions are met:
> * Redistributions must reproduce the above copyright notice and these terms of use in the Software
>   and in the documentation and/or other materials provided with the distribution.

结论：**可以随我们的工具一起分发 `libxess_fg.dll`**，条件是附带版权声明和许可文本。
禁止的是修改和反编译，不是再分发。

## 二、官方 API（`inc/xess_fg`）

### 通用（xefg_swapchain.h）

```c
xefgSwapChainGetVersion            xefgSwapChainGetProperties
xefgSwapChainDestroy               xefgSwapChainSetEnabled
xefgSwapChainSetLatencyReduction   xefgSwapChainSetLoggingCallback
xefgSwapChainSetNumInterpolatedFrames
xefgSwapChainSetPresentId          xefgSwapChainSetSceneChangeThreshold
xefgSwapChainSetUiCompositionState xefgSwapChainTagFrameConstants
xefgSwapChainGetLastPresentStatus  xefgSwapChainGetPipelineBuildStatus
```

### D3D12（xefg_swapchain_d3d12.h）

```c
xefgSwapChainD3D12CreateContext            // 建上下文
xefgSwapChainD3D12BuildPipelines           // 预编译管线（可异步）
xefgSwapChainD3D12InitFromSwapChain        // 接管已有交换链
xefgSwapChainD3D12InitFromSwapChainDesc    // 或者由它创建交换链
xefgSwapChainD3D12GetSwapChainPtr          // 取它内部那个交换链
xefgSwapChainD3D12TagFrameResource         // 每帧上报资源
xefgSwapChainD3D12SetDescriptorHeap
xefgSwapChainD3D12GetProperties / GetInitializationParameters
xefgSwapChainD3D12UpdateExternalHeapOnResize
```

关键签名：

```c
xefg_swapchain_result_t xefgSwapChainD3D12CreateContext(ID3D12Device* pDevice,
                                                        xefg_swapchain_handle_t* phSwapChain);
xefg_swapchain_result_t xefgSwapChainD3D12InitFromSwapChain(xefg_swapchain_handle_t hSwapChain,
                                                            ID3D12CommandQueue* pCmdQueue,
                                                            const xefg_swapchain_d3d12_init_params_t* pInitParams);
xefg_swapchain_result_t xefgSwapChainD3D12TagFrameResource(xefg_swapchain_handle_t hSwapChain,
                                                           ID3D12CommandList* pCmdList,
                                                           uint32_t presentId,
                                                           const xefg_swapchain_d3d12_resource_data_t* pResData);
```

## 三、★ 最关键的坑：接管后交换链会被销毁

官方样例 `basic_sample.cpp` 原文注释：

> **Important: XeSS-FG takes ownership of the native swap chain and destroys it.**
> Do not reference the application swap chain after calling `xefgSwapChainD3D12InitFromSwapChain`,
> instead obtain a new pointer using `xefgSwapChainD3D12GetSwapChainPtr`.

也就是说：把交换链交出去之后，**原来的指针立刻失效**，之后 Present 必须用
`xefgSwapChainD3D12GetSwapChainPtr` 拿到的那个。

## 四、每帧要上报的资源

| 枚举 | 有效性 | 说明 |
|---|---|---|
| `XEFG_SWAPCHAIN_RES_BACKBUFFER` | — | 后缓冲 |
| `XEFG_SWAPCHAIN_RES_HUDLESS_COLOR` | `RV_UNTIL_NEXT_PRESENT` | 不带 UI 的画面 |
| `XEFG_SWAPCHAIN_RES_UI` | — | 独立 UI 层 |
| `XEFG_SWAPCHAIN_RES_DEPTH` | — | 深度 |
| `XEFG_SWAPCHAIN_RES_MOTION_VECTOR` | `RV_ONLY_NOW` | 运动矢量 |

样例代码中每个资源都填了 `type / validity / resourceBase / resourceSize / pResource / incomingState`。

初始化参数 `xefg_swapchain_d3d12_init_params_t` 里除了 `pApplicationSwapChain`，还有：
`initFlags`、`maxInterpolatedFrames`、`uiMode`、可选的临时堆、
以及 `pPipelineLibrary`（管线缓存）。

初始化旗标：
`INVERTED_DEPTH` / `JITTERED_MV` / `HIGH_RES_MV` / `UITEXTURE_NOT_PREMUL_ALPHA`。

## 五、对我们的意义（比上一版乐观）

1. **`InitFromSwapChain` 接受我们自己的交换链** → 不需要动游戏，覆盖层自带 D3D12 交换链即可。
2. 难点只剩喂数据：
   - HUDLESS_COLOR ← 采集到的画面（我们本来就有）
   - MOTION_VECTOR ← 我们的光流（格式要对齐，注意 `HIGH_RES_MV` 旗标）
   - DEPTH ← 合成常量（能不能被接受，待实测）
   - UI ← 留空，`uiMode` 用 AUTO
3. 渲染端要从 Vulkan 换到 D3D12 —— 但 XeFG 接管交换链后，呈现节奏由它控制（含 XeLL 低延迟）。

## 六、下一步（可执行）

1. 跑官方样例 `bin/basic_sample_frame_generation.exe` + `libxess_fg.dll` + `libxell.dll`，
   确认这台机器上 XeFG 能初始化、能插帧（日志里有 XeSS-FG 的 DEBUG 输出）。
2. 若通过，写一个最小 D3D12 覆盖层探针，喂合成深度 + 我们的光流，用
   `XEFG_SWAPCHAIN_DEBUG_FEATURE_SHOW_ONLY_INTERPOLATION` 直接观察生成帧质量。
3. 只有当第 2 步效果明显优于自研管线时，才值得把整个渲染端迁到 D3D12。

## 七、实测：官方样机在本机跑通（2026-12-14）

环境：Intel Arc 140V，驱动 32.0.101.9261，Low 完整性令牌，无管理员。

```
Selected adapter: Intel(R) Arc(TM) 140V GPU (16GB)
[XeLL] Using built-in context
XeLL context created.
[XeSS-FG][AIL][INFO] Global IGCL MFG override: 1
[XeSS-FG SC][libxess_fg.dll][INFO] ExternalAIL: 7, Built-in AIL: 6
[XeSS-FG SC][libxess_fg.dll][INFO] Using external context
XeSS-FG:  libxell.dll version 1.3.2
XeSS-FG:  Required descriptor size: 405
```

结论：
1. **XeFG 在这台机器上可以初始化并运行**，没有报错。
2. 样例日志走 `OutputDebugStringA`，不是 stdout；抓取需要 DBWIN 监听器（见 `tools/` 外的 `_probe/dbwin.cs`）。
3. 样例的深度和 MV 来自它自己的渲染器（真实值），所以仍未回答
   **"喂合成深度/MV 会不会被接受"** —— 这是下一个必须验证的点。

## 八、下一步的最小验证（待做）

改造样例或自写探针（约 300~400 行 D3D12）：
- 自带交换链 → `InitFromSwapChain` 交给 XeFG；
- 每帧只喂：常量深度 + 正弦位移 MV + 我们自己的画面当 HUDLESS_COLOR；
- 打开 `XEFG_SWAPCHAIN_DEBUG_FEATURE_SHOW_ONLY_INTERPOLATION`，观察输出。

三种结果：
- 能插、无明显错误 → 覆盖层借 XeFG 可行，值得投入 D3D12 迁移；
- 报 "Depth or Velocity is not ready" 或返回错误 → 对合成输入封闭，回到自研管线；
- 能插但画面错乱 → 说明数据契约对不上（MV 单位/坐标系/深度范围），需按 `HIGH_RES_MV`、`JITTERED_MV` 逐一校准。
