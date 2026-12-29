#requires -Version 5.1
# 构建 NPU 数值自测/基准小工具: build\npu_selftest.exe
#   （只编 src\ifnet_npu.cpp + tools\npu_selftest.cpp；动态加载 openvino\openvino_c.dll，不链接 OV）
$ErrorActionPreference = "Stop"
$proj = $PSScriptRoot
$ws = Split-Path $proj
$gxx = Join-Path $ws "xmx-framegen-cs\vendor\w64devkit\bin\g++.exe"
$tmp = Join-Path $ws "tmp\gcc-tmp"
New-Item -ItemType Directory -Force $tmp | Out-Null
$env:TMP = $tmp; $env:TEMP = $tmp
$build = Join-Path $proj "build"
New-Item -ItemType Directory -Force $build | Out-Null
& $gxx -std=c++20 -O2 -municode -I (Join-Path $proj "src") -I (Join-Path $proj "openvino\include") `
  (Join-Path $proj "src\ifnet_npu.cpp") (Join-Path $proj "tools\npu_selftest.cpp") `
  -o (Join-Path $build "npu_selftest.exe")
if ($LASTEXITCODE -ne 0) { throw "npu_selftest 编译失败" }
Write-Host ("构建成功: {0}" -f (Join-Path $build "npu_selftest.exe")) -ForegroundColor Green
