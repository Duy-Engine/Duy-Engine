# Sandbox.ps1 - 沙箱裁剪版编译（纯求值器）
# 用法: .\Sandbox.ps1
# 与 rebuild.ps1 的区别：只编 sandbox_srv.cpp + sandbox_eval.cpp；不停生产引擎、不写 .stop_reason。
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
Set-Location $root

# 1. 工具链 PATH（与 rebuild.ps1 同：默认依赖 PATH；设置 W64DEVKIT_HOME 时前置其 bin 目录）
if ($env:W64DEVKIT_HOME) {
    $w64bin = Join-Path $env:W64DEVKIT_HOME "bin"
    if (Test-Path $w64bin) { $env:PATH = "$w64bin;$env:PATH" }
}

# 2. 停旧沙箱进程（exe 被占用无法编译）——只动 brain_sandbox
Stop-Process -Name brain_sandbox -Force -ErrorAction SilentlyContinue
Start-Sleep -Seconds 1

# 3. 编译（与 rebuild.ps1 同选项 + 告警门禁）
Write-Host "== 编译（沙箱裁剪版）=="
$srcs = @((Join-Path $PSScriptRoot "sandbox_srv.cpp"), (Join-Path $PSScriptRoot "sandbox_eval.cpp")) | Where-Object { Test-Path $_ }
Write-Host "  sources: $($srcs -join ' ')"
$eap0 = $ErrorActionPreference; $ErrorActionPreference = "Continue"
$errs = & g++.exe -O3 -march=native -std=c++17 -Wall -Wextra -Wshadow -I "$root" $srcs -o brain_sandbox.exe -lws2_32 -lwinhttp -lwinmm -lpsapi 2>&1
$ErrorActionPreference = $eap0
$ec = $LASTEXITCODE
if ($ec -ne 0) {
    Write-Host "编译失败 (exit=$ec):" -ForegroundColor Red
    ($errs | Select-String -Pattern "error|undefined" | Select-Object -First 12).Line
    exit 1
}
$warns = @($errs | Select-String -Pattern ": warning: ")
if ($warns.Count -gt 0) {
    Write-Host "编译告警 $($warns.Count) 条——按门禁失败：" -ForegroundColor Red
    $warns | Select-Object -First 12 | ForEach-Object { $_.Line }
    exit 1
}
Write-Host "编译成功 -> brain_sandbox.exe" -ForegroundColor Green
