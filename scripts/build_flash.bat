@echo off
cd /d "%~dp0.."

echo ============================================================
echo  Pi-Star Terminal - 编译并烧录
echo  目标: ESP32-WROOM-32 + 2.8寸 ILI9341 (ESP32-2432S028)
echo ============================================================
echo.

set "PIO=%USERPROFILE%\.platformio\penv\Scripts\pio.exe"
if not exist "%PIO%" set "PIO=pio"

echo [1/2] 编译 ...
"%PIO%" run -e esp32-wroom
if errorlevel 1 (
  echo.
  echo [失败] 编译失败。
  pause
  exit /b 1
)

REM ---------- 探测串口 (CH340 / CH9102 / CP2102) ----------
set "PORT="
for /f "usebackq delims=" %%p in (`python -c "from serial.tools import list_ports as l;print(next((p.device for p in l.comports() if (p.vid,p.pid) in [(0x1A86,0x7523),(0x1A86,0x55D4),(0x10C4,0xEA60)]),''))"`) do set "PORT=%%p"

echo.
if "%PORT%"=="" (
  echo [失败] 未找到 ESP32 串口 (CH340/CP2102), 请确认 USB 数据线已接好。
  pause
  exit /b 1
)
echo       找到串口: %PORT%

echo.
echo [2/2] 烧录 (约 30 秒) ...
"%PIO%" run -e esp32-wroom -t upload --upload-port %PORT%
if errorlevel 1 (
  echo.
  echo [失败] 烧录失败。可尝试按住 BOOT 键再点一下 RST 进入下载模式后重试。
  pause
  exit /b 1
)

echo.
echo [成功] 编译并烧录完成。串口日志可用 scripts\monitor.bat 查看。
pause
