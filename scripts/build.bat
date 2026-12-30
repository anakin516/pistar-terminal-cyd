@echo off
cd /d "%~dp0.."

echo ============================================================
echo  Pi-Star Terminal - 编译
echo  目标: esp32-wroom (ESP32-WROOM-32 / 4MB Flash / 无 PSRAM)
echo  屏幕: 2.8寸 ILI9341 320x240 + XPT2046 电阻触摸
echo ============================================================
echo.

set "PIO=%USERPROFILE%\.platformio\penv\Scripts\pio.exe"
if not exist "%PIO%" set "PIO=pio"
"%PIO%" run -e esp32-wroom
if errorlevel 1 (
  echo.
  echo [失败] 编译失败, 请查看上方错误信息。
  pause
  exit /b 1
)

echo.
echo [成功] 编译完成
echo        固件: .pio\build\esp32-wroom\firmware.bin
echo        分区表: .pio\build\esp32-wroom\partitions.bin
echo        引导程序: .pio\build\esp32-wroom\bootloader.bin
pause
