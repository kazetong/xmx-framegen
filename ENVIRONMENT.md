# 本机环境实测结论（2026-12）

所有结论都是**实际运行程序**验证过的，不是推断。

## 一、进程权限：这是所有问题的总根源

| 项 | 实测值 | 影响 |
|---|---|---|
| 完整性级别 | **Low**（`RID=0x1000`） | 受限令牌 |
| 会话 | SessionId=1，与活动控制台一致 | 在交互式会话里 |
| 窗口站 / 桌面 | `WinSta0` / `Default` | 能建窗口、能 GetDC |
| WMI (`Get-CimInstance`) | 拒绝访问 | 查硬件只能读注册表 |
| schannel TLS | `SEC_E_NO_CREDENTIALS` | **所有 HTTPS 都失败**；HTTP(80) 正常，但镜像站 301 跳 HTTPS |
| 管理员 | 否 | 装不了 VS / SDK |

**推论：从这个代理派生出来的进程，不能做桌面捕获。** 用户双击运行 exe 时并非 Low IL，届时行为会不同。

## 二、能力矩阵（本进程内实测）

| 能力 | 结果 | 证据 |
|---|---|---|
| C# 编译（csc.exe, .NET Fx 4.0） | ✅ | 编译并运行多个测试程序 |
| D3D11 设备 | ✅ | `D3D11CreateDevice` feature level 0xB000 |
| D3D12 设备 | ✅ | `D3D12CreateDevice` hr=0 |
| HLSL 运行时编译 | ✅ | `D3DCompile(... cs_5_1 ...)` hr=0 |
| GDI 屏幕捕获 (BitBlt) | ✅ | 1536x864，采样 20736 个非零像素 |
| DXGI Desktop Duplication | ❌ | `DuplicateOutput` 返回 `0x887A0001` |
| Vulkan SPIR-V 编译 | ❌ | 全盘无 glslang/glslc/dxc/fxc |
| WSL | ❌ | 未安装 |

## 三、硬件（注册表 / EDID / GDI 三处交叉验证）

- GPU：Intel Arc 140V（PCI `8086:64A0`），驱动 32.0.101.9261
- Vulkan：1.4.364，`VK_KHR_cooperative_matrix` rev2，`cooperativeMatrix=true`，f16/int8 均支持
- 屏幕：`\\.\DISPLAY1`，物理 1920x1080，**120 Hz**（`GetDeviceCaps(hdc,116)=120`，EDID 首选时序 285.55MHz/2080×1144）
- 进程 DPI 不感知，所以 GDI 报 1536x864（=1920/1.25，125% 缩放）

## 四、工具链拼图

| 需要 | 有吗 |
|---|---|
| MSVC / clang / g++ | ❌ |
| Windows SDK | ❌ |
| CMake | ❌ |
| Vulkan SDK / glslc | ❌ |
| .NET Framework 4 编译器 `csc.exe` | ✅ |
| `d3dcompiler_47.dll`（HLSL→DXBC） | ✅ |
| `DirectML.dll`（唯一的 XMX 通路） | ✅ |
| `7z.exe`（BlueStacks 自带） | ✅ |

## 五、由此确定的架构

```
GDI BitBlt (或用户正常运行时的 DXGI Duplication)
        │  BGRA8 位图
        ▼
D3D12 上传堆 → 计算管线（HLSL，运行时 D3DCompile）
        │  光流 → 精修 → 合成
        ▼
D3D12 交换链 → 置顶覆盖层窗口
```

**XMX 的处境**：Vulkan cooperative matrix 在这台机器上无法产出 SPIR-V，所以走不通。D3D12 侧唯一的矩阵加速通路是 **DirectML**（Intel 后端会用 XMX/DPAS 执行矩阵运算）。也就是说，要在这台机器上构建，XMX 只能经 DirectML 间接使用。
