#requires -Version 5.1
<#
.SYNOPSIS
  xmx-framegen 环境自检。
  分两组检查：「能跑吗」（目标机器：Windows / Arc GPU / Vulkan 运行时 / 显示器）
  和「能编吗」（当前唯一入口 build-mingw.ps1 的依赖：xmx-framegen-cs\vendor 的
  MinGW w64devkit + glslc + Vulkan headers/libvulkan-1.a、openvino、NPU 模型、python）。
  不再检查 MSVC / cmake / 系统 Vulkan SDK —— 旧 MSVC+CMake 构建已废弃（迁到 legacy/）。
  不需要管理员权限。

.EXAMPLE
  pwsh -File .\check-env.ps1
#>
param(
  [switch]$Quiet  # 只输出失败项
)

$ErrorActionPreference = "Continue"
$script:pass = 0
$script:fail = 0
$script:warn = 0

function Say($level, $msg) {
  switch ($level) {
    "PASS" { $script:pass++; if (-not $Quiet) { Write-Host "[PASS] $msg" -ForegroundColor Green } }
    "WARN" { $script:warn++; Write-Host "[WARN] $msg" -ForegroundColor Yellow }
    "FAIL" { $script:fail++; Write-Host "[FAIL] $msg" -ForegroundColor Red }
    "INFO" { if (-not $Quiet) { Write-Host "[INFO] $msg" -ForegroundColor DarkGray } }
  }
}

function Section($title) {
  if (-not $Quiet) {
    Write-Host ""
    Write-Host "=== $title ===" -ForegroundColor Cyan
  }
}

# ---------------------------------------------------------------- 能跑吗

Section "运行环境（目标机器）"

# 1) Windows 版本：WDA_EXCLUDEFROMCAPTURE 需要 10.0.19041+
$build = (Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion').CurrentBuild
$ver = [version]"10.0.$build"
if ($ver -ge [version]"10.0.19041") {
  Say PASS "Windows 10.0.$build（>= 19041，WDA_EXCLUDEFROMCAPTURE 可用）"
} else {
  Say FAIL "Windows 10.0.$build 太旧，需要 10.0.19041+（WDA_EXCLUDEFROMCAPTURE）"
}

# 2) 显卡 + 驱动（走注册表，WMI 在受限环境里会被拒绝）
$base = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}'
$gpus = @()
Get-ChildItem $base -ErrorAction SilentlyContinue | ForEach-Object {
  $p = Get-ItemProperty $_.PSPath -ErrorAction SilentlyContinue
  if ($p.DriverDesc) { $gpus += [pscustomobject]@{ Name = $p.DriverDesc; Ver = $p.DriverVersion } }
}
if ($gpus.Count -eq 0) {
  Say WARN "读不到显示适配器信息（可能需要管理员，或注册表结构不同）"
} else {
  foreach ($g in $gpus) {
    if ($g.Name -match 'Intel.*Arc') {
      Say PASS "GPU: $($g.Name)  驱动 $($g.Ver)"
    } else {
      Say INFO "GPU: $($g.Name)  驱动 $($g.Ver)"
    }
  }
  if (-not ($gpus | Where-Object { $_.Name -match 'Intel.*Arc' })) {
    Say FAIL "没有 Intel Arc 显卡：XMX 路径跑不起来（本工具只支持 Arc / Xe2）"
  }
}

# 3) Vulkan 运行时 + cooperative matrix（XMX 的入口）
$vk = Join-Path $env:SystemRoot "System32\vulkaninfo.exe"
if (-not (Test-Path $vk)) {
  Say FAIL "找不到 vulkaninfo.exe：没有安装 Intel 显卡驱动（或 Vulkan 运行时）"
} else {
  $summary = & $vk --summary 2>$null | Out-String
  if ($summary -match 'apiVersion\s*=\s*([\d.]+)') {
    Say PASS "Vulkan 运行时 $($Matches[1])"
  } else {
    Say WARN "vulkaninfo 没输出 apiVersion"
  }

  # 完整输出里查 cooperative matrix（--summary 不含扩展列表）
  $full = & $vk 2>$null
  $coopLine = $full | Select-String -Pattern 'VK_KHR_cooperative_matrix' | Select-Object -First 1
  $coopFeat = $full | Select-String -Pattern 'cooperativeMatrix\s*=\s*true' | Select-Object -First 1
  $f16 = $full | Select-String -Pattern 'shaderFloat16\s*=\s*true' | Select-Object -First 1

  if ($coopLine -and $coopFeat) {
    Say PASS "XMX: VK_KHR_cooperative_matrix 已支持（$($coopLine.Line.Trim())）"
  } else {
    Say FAIL "XMX: 没有 VK_KHR_cooperative_matrix，只能走 --no-xmx 的普通光流路径"
  }
  if ($f16) { Say PASS "shaderFloat16 = true（f16 矩阵乘可用）" }
  else { Say WARN "shaderFloat16 不可用：cooperative matrix 的 f16 路径不可行" }

}

# 4) 显示器刷新率（EDID 首选时序）—— 决定 2x 插帧有没有意义
function Get-EdidRefresh {
  param([string]$pnpId, [string]$instancePath)
  $p = Get-ItemProperty (Join-Path $instancePath "Device Parameters") -ErrorAction SilentlyContinue
  $e = $p.EDID
  if (-not $e -or $e.Count -lt 128) { return $null }
  # 第一个 detailed timing descriptor 在 54..71
  # 注意：PowerShell 5.1 里 [byte] -shl 8 会按 byte 宽度截断得到 0，
  # 必须先转 [int] 再移位，否则像素时钟永远算成 1.39MHz。
  $pc = ([int]$e[54] -bor ([int]$e[55] -shl 8)) * 10      # 单位 10kHz
  $ha = [int]$e[56] -bor (([int]$e[58] -band 0xF0) -shl 4)
  $hb = [int]$e[57] -bor (([int]$e[58] -band 0x0F) -shl 8)
  $va = [int]$e[59] -bor (([int]$e[61] -band 0xF0) -shl 4)
  $vb = [int]$e[60] -bor (([int]$e[61] -band 0x0F) -shl 8)
  # 像素时钟 < 10MHz 说明这不是一个合法的 detailed timing descriptor
  if ($pc -le 1000 -or ($ha + $hb) -le 0 -or ($va + $vb) -le 0) { return $null }
  $hz = ($pc * 1000.0) / (($ha + $hb) * ($va + $vb))
  return [pscustomobject]@{ Width = $ha; Height = $va; Hz = [math]::Round($hz, 1); PnpId = $pnpId }
}

$monitors = @()
Get-ChildItem 'HKLM:\SYSTEM\CurrentControlSet\Enum\DISPLAY' -ErrorAction SilentlyContinue | ForEach-Object {
  $pnp = $_.PSChildName
  Get-ChildItem $_.PSPath -ErrorAction SilentlyContinue | ForEach-Object {
    $m = Get-EdidRefresh -pnpId $pnp -instancePath $_.PSPath
    if ($m) { $monitors += $m }
  }
}
if ($monitors.Count -eq 0) {
  Say WARN "解析不到显示器 EDID，无法判断刷新率（程序运行时会用 DXGI 再查一次）"
} else {
  foreach ($m in ($monitors | Sort-Object Hz -Descending -Unique)) {
    if ($m.Hz -ge 100) {
      Say PASS "显示器 $($m.PnpId): $($m.Width)x$($m.Height) @ $($m.Hz) Hz —— 2x 插帧有意义"
    } elseif ($m.Hz -ge 75) {
      Say WARN "显示器 $($m.PnpId): $($m.Width)x$($m.Height) @ $($m.Hz) Hz —— 收益有限"
    } else {
      Say FAIL "显示器 $($m.PnpId): $($m.Width)x$($m.Height) @ $($m.Hz) Hz —— 60Hz 屏上 2x 插帧等于没开，只会加延迟"
    }
  }
}

# 5) 磁盘空间（Arc 140V 与系统共享内存；构建/日志需要空间）
try {
  $cs = [System.IO.DriveInfo]::new('C')
  $freeGb = [math]::Round($cs.AvailableFreeSpace / 1GB, 1)
  if ($freeGb -ge 5) { Say PASS "C: 剩余 $freeGb GB（构建需要约 5 GB）" }
  else { Say WARN "C: 只剩 $freeGb GB，可能不够装 SDK" }
} catch {
  Say INFO "读不到磁盘信息"
}

# ---------------------------------------------------------------- 能编吗

Section "构建环境（build-mingw.ps1：MinGW w64devkit + glslc + Vulkan + OpenVINO/NPU）"

$proj   = $PSScriptRoot
$ws     = Split-Path $proj
$vendor = Join-Path $ws 'xmx-framegen-cs\vendor'
$gxx    = Join-Path $vendor 'w64devkit\bin\g++.exe'
$glslc  = Join-Path $vendor 'VulkanSDK\Bin\glslc.exe'
$vkHdr  = Join-Path $vendor 'vulkan-headers\vulkan\vulkan.h'
$vkLib  = Join-Path $vendor 'vk-import\libvulkan-1.a'
$ovDir  = Join-Path $proj 'openvino'
$ovInc  = Join-Path $ovDir 'include\openvino\c\openvino.h'
$ovDll  = Join-Path $ovDir 'openvino_c.dll'
$npuXml = Join-Path $proj 'weights\npu\ifrnet_nowarp_out4.xml'
$npuBin = Join-Path $proj 'weights\npu\ifrnet_nowarp_out4.bin'
$gpuBin = Join-Path $proj 'weights\ifrnet_f16.bin'

if (Test-Path $gxx) {
  $gxxVer = (& $gxx --version 2>$null | Select-Object -First 1)
  if ($LASTEXITCODE -eq 0 -and $gxxVer) { Say PASS "MinGW g++: $gxxVer  [$gxx]" }
  else { Say WARN "g++ 存在但 --version 失败: $gxx" }
} else {
  Say FAIL "缺 MinGW g++: $gxx（build-mingw.ps1 依赖 xmx-framegen-cs\vendor\w64devkit）"
}

if (Test-Path $glslc) {
  $glslcOut = (& $glslc --version 2>&1 | Out-String).Trim()
  $glslcVer = @($glslcOut -split "`r?`n")[0]
  if ($glslcVer) { Say PASS "glslc: $glslcVer  [$glslc]" }
  else { Say WARN "glslc 存在但 --version 失败: $glslc" }
} else {
  Say FAIL "缺 glslc: $glslc（build-mingw.ps1 依赖 xmx-framegen-cs\vendor\VulkanSDK）"
}

if (Test-Path $vkHdr) { Say PASS "Vulkan headers: $vendor\vulkan-headers" }
else { Say FAIL "缺 Vulkan headers: $vkHdr" }

if (Test-Path $vkLib) { Say PASS "Vulkan 导入库: $vkLib" }
else { Say FAIL "缺 Vulkan 导入库: $vkLib（用 gendef + dlltool 生成）" }

if (Test-Path $ovInc) { Say PASS "OpenVINO C 头: $ovInc" }
else { Say FAIL "缺 OpenVINO C 头: $ovInc" }

if (Test-Path $ovDll) {
  $ovCount = @(Get-ChildItem $ovDir -Filter *.dll -ErrorAction SilentlyContinue).Count
  Say PASS "OpenVINO 运行时: $ovCount 个 DLL 在 $ovDir（含 openvino_c.dll）"
} else {
  Say FAIL "缺 OpenVINO 运行时: $ovDll（NPU 路径需要；也可用 --no-npu 回退 GPU ifnet）"
}

if ((Test-Path $npuXml) -and (Test-Path $npuBin)) {
  Say PASS "NPU 模型: weights\npu\ifrnet_nowarp_out4.xml/.bin"
} else {
  Say WARN "缺 NPU 模型 weights\npu\ifrnet_nowarp_out4.xml/.bin（能构建，但运行时 NPU 回退 GPU ifnet / 块匹配）"
}

if (Test-Path $gpuBin) { Say PASS "GPU ifnet 权重: weights\ifrnet_f16.bin" }
else { Say WARN "缺 GPU ifnet 权重: weights\ifrnet_f16.bin（npu=0 / NPU 回退会走块匹配）" }

# build-mingw.ps1 里 python 的路径（调 tools\embed_shaders.py 用）
$py = Join-Path $env:LOCALAPPDATA 'Programs\DeepSeek Harness\resources\runtime\primary-runtime\dependencies\python\python.exe'
if (Test-Path $py) {
  Say PASS "python（embed_shaders.py）: $py"
} else {
  $pyCmd = Get-Command python.exe -ErrorAction SilentlyContinue
  if ($pyCmd) {
    Say FAIL "build-mingw.ps1 硬编码的 python 不存在: $py（PATH 上有 $($pyCmd.Source)，需改脚本或补路径）"
  } else {
    Say FAIL "找不到 python（build-mingw.ps1 调 tools\embed_shaders.py 需要）: $py"
  }
}

# NPU 设备（可选；没有则 npu=1 自动回退 GPU ifnet）
try {
  $npus = @(Get-PnpDevice -Class ComputeAccelerator -ErrorAction Stop | Where-Object { $_.Status -eq 'OK' })
  if ($npus.Count -gt 0) { Say PASS "NPU 设备: $($npus[0].FriendlyName) [$($npus[0].Status)]" }
  else { Say WARN "未发现 ComputeAccelerator 设备（NPU）；npu=1 会回退 GPU ifnet" }
} catch {
  Say INFO "查不到 NPU 设备（Get-PnpDevice 不可用；不影响构建）"
}

$pyov = Join-Path $ws 'pyov\python\python.exe'
if (Test-Path $pyov) { Say INFO "NPU 自测 python（build-npu-selftest.ps1 用）: $pyov" }
else { Say INFO "未找到 pyov python（仅 NPU 自测用，构建不需要）" }

# ---------------------------------------------------------------- 总结

Section "结论"
Write-Host ("通过 {0} / 警告 {1} / 失败 {2}" -f $script:pass, $script:warn, $script:fail)
if ($script:fail -eq 0) {
  Write-Host "可以继续。" -ForegroundColor Green
} else {
  Write-Host "先把上面的 [FAIL] 解决掉；构建环境缺项见 build-mingw.ps1 的 xmx-framegen-cs\vendor 依赖。" -ForegroundColor Yellow
}
exit [int]($script:fail -gt 0)
