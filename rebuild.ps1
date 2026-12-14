# rebuild.ps1 - 大脑引擎编译
# 用法: .\rebuild.ps1
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

# 1. 工具链 PATH（g++ 内部调 as/ld 靠 PATH 找）
#    默认依赖 PATH；若设置了 W64DEVKIT_HOME 则将其 bin 目录前置
if ($env:W64DEVKIT_HOME) {
    $w64bin = Join-Path $env:W64DEVKIT_HOME "bin"
    if (Test-Path $w64bin) { $env:PATH = "$w64bin;$env:PATH" }
}

# 2. 停旧进程（exe 被占用无法编译）——先写停止原因
Set-Content -Path "brain_saves\.stop_reason" -Value "rebuild" -NoNewline -ErrorAction SilentlyContinue
Stop-Process -Name brain_server_cpp -Force -ErrorAction SilentlyContinue
Start-Sleep -Seconds 1

# 3. 编译（-std=c++17；-Wall -Wextra -Wshadow 全开，告警即失败）
#    链接库：-lws2_32 网络 / -lwinhttp 进食 / -lwinmm 计时器 / -lpsapi 内存水位
#    super_bridge.cpp 是独语超级算子装载器（duy/ 框架目录 → 原语表）。

Write-Host "== 编译 =="
$srcs = @("brain_srv.cpp", "brain_core.cpp", "brain_words.cpp", "brain_vm.cpp", "duy_compile.cpp", "duy_vm.cpp", "brain_mech.cpp", "brain_snap.cpp", "brain_mem.cpp", "brain_evolve.cpp", "brain_signals.cpp", "super_bridge.cpp")
Write-Host "  sources: $($srcs -join ' ')"
$eap0 = $ErrorActionPreference; $ErrorActionPreference = "Continue"
$errs = & g++.exe -O3 -march=native -std=c++17 -Wall -Wextra -Wshadow $srcs -o brain_server_cpp.exe -lws2_32 -lwinhttp -lwinmm -lpsapi 2>&1
$ErrorActionPreference = $eap0
$ec = $LASTEXITCODE
if ($ec -ne 0) {
    Write-Host "编译失败 (exit=$ec):" -ForegroundColor Red
    ($errs | Select-String -Pattern "error" | Select-Object -First 8).Line
    exit 1
}
$warns = @($errs | Select-String -Pattern ": warning: ")
if ($warns.Count -gt 0) {
    Write-Host "编译告警 $($warns.Count) 条——按门禁失败：" -ForegroundColor Red
    $warns | Select-Object -First 12 | ForEach-Object { $_.Line }
    exit 1
}
Write-Host "编译成功" -ForegroundColor Green
