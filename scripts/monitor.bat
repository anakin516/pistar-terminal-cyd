@echo off
cd /d "%~dp0.."

echo ============================================================
echo  串口监视器 (115200)
echo  可看到: 启动日志 / Wi-Fi 状态 / 触摸坐标 / 电池状态
echo ============================================================
echo.

set "PIO=%USERPROFILE%\.platformio\penv\Scripts\pio.exe"
if not exist "%PIO%" set "PIO=pio"

REM ---------- 探测串口 (CH340 / CH9102 / CP2102) ----------
set "PORT="
for /f "usebackq delims=" %%p in (`python -c "from serial.tools import list_ports as l;print(next((p.device for p in l.comports() if (p.vid,p.pid) in [(0x1A86,0x7523),(0x1A86,0x55D4),(0x10C4,0xEA60)]),''))"`) do set "PORT=%%p"

if "%PORT%"=="" (
  echo [提示] 未找到 ESP32 串口, 使用 PlatformIO 自动选择 ...
  "%PIO%" device monitor --baud 115200
) else (
  echo [串口] %PORT%
  "%PIO%" device monitor --port %PORT% --baud 115200
)
