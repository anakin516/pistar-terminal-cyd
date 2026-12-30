@echo off
cd /d "%~dp0.."

echo ============================================================
echo  安装 PlatformIO Core (Windows)
echo ============================================================
echo.
echo 步骤 1/3: 检查 Python
python --version
if errorlevel 1 (
  echo [错误] 未找到 Python, 请先安装 Python 3.8 以上版本并勾选 "Add to PATH"
  pause
  exit /b 1
)

echo.
echo 步骤 2/3: 安装 PlatformIO Core
python -m pip install --upgrade platformio
if errorlevel 1 (
  echo [错误] PlatformIO 安装失败, 请检查网络或改用国内镜像:
  echo         python -m pip install --upgrade platformio -i https://pypi.tuna.tsinghua.edu.cn/simple
  pause
  exit /b 1
)

echo.
echo 步骤 3/3: 拉取 ESP32 平台与依赖库 (首次约 500MB, 需要耐心)
python -m platformio pkg install
if errorlevel 1 (
  echo [错误] 依赖下载失败, 请检查网络连接后重试
  pause
  exit /b 1
)

echo.
echo [成功] 环境已就绪, 现在可以运行 scripts\build_flash.bat
pause
