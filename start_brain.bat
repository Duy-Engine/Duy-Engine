@echo off
REM start_brain: single entry to launch the engine.
REM  - duplicate proxy env names (HTTP_PROXY vs http_proxy) crash .NET env dict -> cleared in-process first
REM  - refuses to double-start when 39901 is already listening
REM  - waits for port readiness and reports, logs go to logs\brain_srv_{out,err}.log
setlocal
cd /d "%~dp0"

netstat -ano | findstr ":39901" | findstr "LISTENING" >nul 2>&1
if not errorlevel 1 (
    echo [start] 39901 already listening - engine is running, nothing to do.
    timeout /t 3 >nul
    exit /b 0
)

if not exist "logs" mkdir "logs"
powershell -NoProfile -ExecutionPolicy Bypass -Command "foreach($n in 'http_proxy','https_proxy','all_proxy'){while([Environment]::GetEnvironmentVariable($n)){[Environment]::SetEnvironmentVariable($n,$null)}}; Start-Process -FilePath '.\brain_server_cpp.exe' -WindowStyle Hidden -RedirectStandardOutput 'logs\brain_srv_out.log' -RedirectStandardError 'logs\brain_srv_err.log'"

set /a tries=0
:wait
timeout /t 1 /nobreak >nul
netstat -ano | findstr ":39901" | findstr "LISTENING" >nul 2>&1 && goto up
set /a tries+=1
if %tries% lss 15 goto wait
echo [start] FAILED: 39901 not ready in 15s - check logs\brain_srv_err.log
timeout /t 5 >nul
exit /b 1

:up
echo [start] engine ready (39901 listening) - log: logs\brain_srv_err.log
timeout /t 3 >nul
exit /b 0
