# 停止主引擎三合一：写病因标记 → 杀进程 → 复验（缺一不可）
# ⚠ .stop_reason 不是停止命令——引擎无常驻退出路径（brain_srv.cpp for(;;) accept），
#   它只是「下次启动的病因分类」标记（预期停止 / 丢失窗口），运行中从不被读取。
#   所以本脚本必须三步全做：只写不杀 = 引擎照跑。
# 用法：.\stop_brain.ps1 [-Reason manual|selftest|rebuild|验证结束之类]
param([string]$Reason = "manual")

# 1. 先写标记（给下次启动的病因分类用）
Set-Content -Path "brain_saves\.stop_reason" -Value $Reason -NoNewline -ErrorAction SilentlyContinue

# 2. 杀进程（沙箱是主引擎派生的子进程，一并兜底）
Stop-Process -Name brain_server_cpp -Force -ErrorAction SilentlyContinue
Stop-Process -Name brain_sandbox -Force -ErrorAction SilentlyContinue
Start-Sleep -Seconds 2

# 3. 复验：无 brain 进程 + 39901 连不上（两关都过才算停干净）
$p = Get-Process -Name brain_server_cpp, brain_sandbox -ErrorAction SilentlyContinue
if ($p) { Write-Output "STOP FAILED: 仍有进程 PID $($p.Id -join ',')"; exit 1 }
$tcp = New-Object System.Net.Sockets.TcpClient
$ok = $tcp.ConnectAsync('127.0.0.1', 39901).Wait(1500)
$tcp.Close()
if ($ok) { Write-Output "STOP FAILED: 39901 仍可连"; exit 1 }

Write-Output "引擎已停（无 brain 进程·39901 连不上）· stop_reason=$Reason"
