#requires -Version 5.1
<#
  本机可用的构建脚本：MinGW(g++) + Vulkan SDK 的 glslc + 自生成 Vulkan 导入库。
  不需要 MSVC、不需要管理员权限。

  增量构建（按时间戳跳过）：
    1) 每个 shader 源 → build\*.spv：仅当源比 spv 新（或 glslc 模式变化）才跑 glslc；
    2) build\shaders_gen.h：仅当任一 .spv 比它新才跑 python 内嵌；
    3) 每个 .cpp → build\obj\*.o：g++ -MMD -MP -MF 生成 .d，按 .d 里的全部真实依赖
       （头文件）与 .o 的 mtime 比较决定是否重编——改了任何头文件，凡 include 它的
       .o 都会重编（编译器生成的依赖表，不会漏 → 无 ABI 成员错位风险，见 AGENTS.md）；
    4) 链接：任一 .o / shaders_gen.h 比 xmx_framegen.exe 新才 link。
    产物（build\ 下）被删除即自动重编；-Clean 清空 build\ 做全量。

  python：优先工作区 ..\py310\python\python.exe，不存在再回退 DSH 安装目录内的
          python（DSH 升级路径变化不影响工作区构建）。

  实测环境：
    vendor\w64devkit\bin\g++.exe          GCC 16.2.0
    vendor\VulkanSDK\Bin\glslc.exe        shaderc v2026.4
    vendor\vulkan-headers\                从 Khronos Vulkan-Headers 抓的 4+11 个头文件
    vendor\vk-import\libvulkan-1.a        用 gendef + dlltool 从系统 vulkan-1.dll 生成
  临时目录：脚本自己设 TMP/TEMP = <workspace>\tmp\gcc-tmp（系统 Temp 对 g++ 不可写；
            gpu_bench.py 的 do_build 也设同一目录）。
  输出语义（tools/gpu_bench.py 依赖）：成功必须打印「构建成功」；失败非零退出。
#>
param(
  [switch]$Clean,
  [switch]$NoXmx   # 关闭 cooperative matrix 路径（排查用）
)

$ErrorActionPreference = "Stop"
$tStart = Get-Date

$proj    = $PSScriptRoot
$csRoot  = Join-Path (Split-Path $proj) "xmx-framegen-cs"   # 工作区根（脚本所在项目的上一级）
$wsRoot  = Split-Path $proj

# g++ 在系统 Temp 里建临时文件会 Permission denied → 固定用 workspace\tmp\gcc-tmp
$gccTmp  = Join-Path $wsRoot "tmp\gcc-tmp"
New-Item -ItemType Directory -Force -Path $gccTmp | Out-Null
$env:TMP = $gccTmp
$env:TEMP = $gccTmp

$gxx     = Join-Path $csRoot "vendor\w64devkit\bin\g++.exe"
$glslc   = Join-Path $csRoot "vendor\VulkanSDK\Bin\glslc.exe"
$headers = Join-Path $csRoot "vendor\vulkan-headers"
$vkLib   = Join-Path $csRoot "vendor\vk-import"

# ---------------- python 双探测：工作区 py310 优先，回退 DSH ----------------
$pyCandidates = @(
  @{ path = (Join-Path $wsRoot "py310\python\python.exe");                    tag = '工作区 py310（优先）' },
  @{ path = (Join-Path $env:LOCALAPPDATA "Programs\DeepSeek Harness\resources\runtime\primary-runtime\dependencies\python\python.exe"); tag = 'DSH 运行时（回退）' }
)
$python = $null; $pyTag = ''
foreach ($c in $pyCandidates) {
  if ($c.path -and (Test-Path -LiteralPath $c.path)) { $python = $c.path; $pyTag = $c.tag; break }
}
if (-not $python) {
  throw ("找不到可用的 python。已尝试：`n  1) {0}`n  2) {1}`n请恢复工作区 py310\python\python.exe，或确认 DSH 安装完整。" -f `
    $pyCandidates[0].path, $pyCandidates[1].path)
}

foreach ($p in @($gxx, $glslc)) {
  if (-not (Test-Path $p)) { throw "缺少依赖: $p" }
}
if (-not (Test-Path (Join-Path $vkLib "libvulkan-1.a"))) {
  throw "缺少 Vulkan 导入库: $vkLib\libvulkan-1.a（用 gendef + dlltool 生成，见 README）"
}

$build = Join-Path $proj "build"
if ($Clean) { Remove-Item -Recurse -Force $build -ErrorAction SilentlyContinue }
New-Item -ItemType Directory -Force -Path $build | Out-Null
$objDir = Join-Path $build "obj"
New-Item -ItemType Directory -Force -Path $objDir | Out-Null

$defs = @('-DUNICODE','-D_UNICODE','-DNOMINMAX','-DWIN32_LEAN_AND_MEAN',
          '-D_WIN32_WINNT=0x0A00','-DWINVER=0x0A00','-DVK_USE_PLATFORM_WIN32_KHR')
$incs = @("-I$proj\src","-I$build","-I$headers","-I$proj\openvino\include")

function Get-Mtime([string]$p) {
  if ($p -and (Test-Path -LiteralPath $p)) { (Get-Item -LiteralPath $p).LastWriteTime } else { $null }
}

# 解析 g++ -MMD -MP 生成的 .d：返回全部依赖（头文件）路径；目标行与 phony 行以 ':' 结尾，剔除。
function Get-DepsFromD([string]$depFile) {
  if (-not (Test-Path -LiteralPath $depFile)) { return $null }
  $raw = (Get-Content -LiteralPath $depFile -Raw) -replace '\\\r?\n', ' '
  $deps = @()
  foreach ($tok in ($raw -split '\s+')) {
    if (-not $tok -or $tok.EndsWith(':')) { continue }
    $deps += $tok
  }
  if ($deps.Count -eq 0) { return $null }   # 解析不出依赖 → 视为不可信 → 重编
  return $deps
}

# ---------------- 1. 着色器 ----------------
Write-Host "=== 编译着色器（增量） ===" -ForegroundColor Cyan
$shaders = @(
  @{ src = 'flow.comp';        out = 'flow.spv' },
  @{ src = 'flow_match.comp';  out = 'flow_match.spv'; coop = $true },
  @{ src = 'refine_xmx.comp';  out = 'refine_xmx.spv'; coop = $true },
  @{ src = 'interp.vert';      out = 'interp.vert.spv' },
  @{ src = 'interp.frag';      out = 'interp.frag.spv' },
  @{ src = 'ifnet_conv.comp';  out = 'ifnet_conv.spv'; coop = $true },
  @{ src = 'ifnet_splitk_reduce.comp'; out = 'ifnet_splitk_reduce.spv' },
  @{ src = 'ifnet_prep.comp';  out = 'ifnet_prep.spv' },
  @{ src = 'ifnet_warp.comp';  out = 'ifnet_warp.spv' },
  @{ src = 'ifnet_out.comp';   out = 'ifnet_out.spv' },
  @{ src = 'ifnet_npuin.comp';  out = 'ifnet_npuin.spv' },
  @{ src = 'ifnet_npuout.comp'; out = 'ifnet_npuout.spv' }
)
# glslc 模式印章：-NoXmx 会改变 coop 着色器的输出但不动源文件 mtime → 模式变化时全部重编
$flagFile = Join-Path $build "glslc-mode.flag"
$wantMode = $(if ($NoXmx) { 'noxmx' } else { 'xmx' })
$haveMode = ''
if (Test-Path -LiteralPath $flagFile) { $haveMode = ([string](Get-Content -LiteralPath $flagFile -Raw)).Trim() }
$forceAllShaders = ($haveMode -ne $wantMode)
if ($forceAllShaders) { Set-Content -LiteralPath $flagFile -Value $wantMode -Encoding Ascii }

$shDone = 0; $shSkip = 0
foreach ($s in $shaders) {
  $srcF = Join-Path $proj "shaders\$($s.src)"
  $outF = Join-Path $build $s.out
  $tSrc = Get-Mtime $srcF
  $tOut = Get-Mtime $outF
  if (-not $tSrc) { throw "缺少着色器源文件: $srcF" }
  if (-not $forceAllShaders -and $tOut -and $tSrc -le $tOut) { $shSkip++; continue }
  $glArgs = @('--target-env=vulkan1.3', '-O')
  if ($s.coop -and -not $NoXmx) { $glArgs += '-DUSE_COOPMAT=1' }
  $glArgs += $srcF
  $glArgs += '-o'
  $glArgs += $outF
  & $glslc @glArgs
  if ($LASTEXITCODE -ne 0) { throw "着色器编译失败: $($s.src)" }
  $shDone++
  Write-Host "  glslc $($s.src) -> $($s.out)"
}
Write-Host ("  小结: 重编 {0} / 跳过 {1}" -f $shDone, $shSkip)

# ---------------- 2. 内嵌 SPIR-V ----------------
Write-Host "=== 内嵌 SPIR-V ===" -ForegroundColor Cyan
$genH = Join-Path $build "shaders_gen.h"
$tGen = Get-Mtime $genH
$needEmbed = (-not $tGen)
if (-not $needEmbed) {
  foreach ($s in $shaders) {
    $t = Get-Mtime (Join-Path $build $s.out)
    if (-not $t -or $t -gt $tGen) { $needEmbed = $true; break }
  }
}
if ($needEmbed) {
  Write-Host "  python $pyTag"
  & $python (Join-Path $proj "tools\embed_shaders.py") $build $genH
  if ($LASTEXITCODE -ne 0) { throw "嵌入失败" }
} else {
  Write-Host ("  跳过（无 .spv 比 shaders_gen.h 新；python: {0} — {1}）" -f $python, $pyTag)
}

# ---------------- 3. 编译 ----------------
Write-Host "=== 编译 C++（增量） ===" -ForegroundColor Cyan
$objs = @()
$cppDone = 0; $cppSkip = 0
foreach ($src in @('main','capture','vk_renderer','wgc_capture','ifnet_npu','rife_gpu')) {
  $cpp = Join-Path $proj "src\$src.cpp"
  $obj = Join-Path $objDir "$src.o"
  $dep = Join-Path $objDir "$src.d"
  $objs += $obj
  $tObj = Get-Mtime $obj
  $dirty = $true; $why = ''
  if ($tObj) {
    if (-not (Test-Path -LiteralPath $cpp)) { throw "缺少源文件: $cpp" }
    $deps = Get-DepsFromD $dep
    if (-not $deps) { $why = '无 .d 依赖记录' }
    else {
      $tCpp = Get-Mtime $cpp
      $dirty = ($tCpp -gt $tObj)
      if (-not $dirty) {
        foreach ($d in $deps) {
          $tD = Get-Mtime $d
          if (-not $tD) { $dirty = $true; $why = "依赖缺失 $d"; break }   # 依赖被删/移动 → 保守重编
          if ($tD -gt $tObj) { $dirty = $true; $why = "依赖更新 $d"; break }
        }
      }
      if (-not $dirty) { $dirty = $false }
    }
  } else { $why = '无 .o' }
  if ($dirty) {
    & $gxx -std=c++20 -O2 -Wall -MMD -MP -MF $dep -c $cpp -o $obj @defs @incs
    if ($LASTEXITCODE -ne 0) { throw "编译失败: $src.cpp" }
    $cppDone++
    if ($why) { Write-Host "  g++ $src.cpp（$why）" } else { Write-Host "  g++ $src.cpp" }
  } else {
    $cppSkip++
  }
}
Write-Host ("  小结: 重编 {0} / 跳过 {1}" -f $cppDone, $cppSkip)

# ---------------- 4. 链接 ----------------
Write-Host "=== 链接 ===" -ForegroundColor Cyan
# 资源：图标 / 版本信息（app.rc + 图标比 app.res.o 新才重跑 windres）
$res = Join-Path $objDir "app.res.o"
$rc  = Join-Path $proj "src\app.rc"
$ico = Join-Path $proj "src\xmx_framegen.ico"
$tRes = Get-Mtime $res
$needRes = (-not $tRes)
if (-not $needRes) {
  $tRc = Get-Mtime $rc;  if (-not $tRc) { throw "缺少资源脚本: $rc" }
  if ($tRc -gt $tRes) { $needRes = $true }
  $tIco = Get-Mtime $ico
  if ($tIco -and $tIco -gt $tRes) { $needRes = $true }
}
if ($needRes) {
  & (Join-Path $csRoot "vendor\w64devkit\bin\windres.exe") -i $rc -O coff -o $res -I (Join-Path $proj "src")
  if ($LASTEXITCODE -ne 0) { throw "windres 失败" }
  Write-Host "  windres app.rc -> app.res.o"
} else {
  Write-Host "  跳过 windres（app.res.o 已最新）"
}
$objs += $res

$exe = Join-Path $proj "xmx_framegen.exe"
$tExe = Get-Mtime $exe
$needLink = (-not $tExe)
if (-not $needLink) {
  foreach ($o in $objs) { if ((Get-Mtime $o) -gt $tExe) { $needLink = $true; break } }
}
if (-not $needLink) {
  $tGenNow = Get-Mtime $genH
  if ($tGenNow -and $tGenNow -gt $tExe) { $needLink = $true }
}
if ($needLink) {
  & $gxx -municode -mwindows -o $exe @objs "-L$vkLib" '-lvulkan-1' -ld3d11 -ld3d12 -ldxgi -luser32 -lgdi32 -lshell32 -ldwmapi
  # 注意：NPU 的 openvino_c.dll 不静态链接（运行时 LoadLibraryExW 从 exe 旁 openvino\ 动态加载），
  # 这样 DLL 缺失时进程仍能启动并回退 GPU ifnet；若静态链接，缺 DLL 会在 main 之前 0xc0000135。
  if ($LASTEXITCODE -ne 0) { throw "链接失败" }
  Write-Host "  链接完成"
} else {
  Write-Host "  跳过链接（exe 不早于任何 .o / shaders_gen.h）"
}

$elapsed = ((Get-Date) - $tStart).TotalSeconds
Write-Host ""
Write-Host ("增量统计: 着色器 {0}重编/{1}跳过 | C++ {2}重编/{3}跳过 | 用时 {4:N1}s" -f $shDone, $shSkip, $cppDone, $cppSkip, $elapsed)
Write-Host ("构建成功: {0}  ({1:N1} KB)" -f $exe, ((Get-Item $exe).Length / 1KB)) -ForegroundColor Green
Write-Host ("运行: " + $exe + " --monitor 0   (Ctrl+Alt+Q 退出)")
