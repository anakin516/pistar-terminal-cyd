# Pi-Star 终端监控 — ESP32-WROOM-32 2.8 寸移植说明（V0.7.14）

> **V0.7.11**：①开机画面首行显示项目名「Pi-Star OS 仪表盘监控」；②新增摩斯提示音（板载 8002E 功放：GPIO26 音频、GPIO4 低有效使能）：开机播放 `59`，设置页确认「关闭」Pi-Star 时播放 `73`。

> **V0.7.8 通联弹卡**：Pi-Star OS 的 `in_progress` 窗口很短（实测 0.4~1s），已增加“新条目立即弹卡”：`/api/activity` 出现开始于最近 12s 内的新条目（即使已是 `complete`）也会弹通联卡 4 秒；活动轮询周期 1000→500ms。

本版本在原有 **LCDWIKI ES3C28P / ESP32-S3** 工程基础上，新增 **ESP32-WROOM-32 + 2.8 寸 ILI9341（ESP32-2432S028 / CYD 黄板）** 板型。
网络协议、Pi-Star 接口、后台数据任务、NVS、网页门户、界面布局（320×240 横屏三标签页）全部沿用原项目，只做硬件与资源适配。

---

## 1. 为什么不是直接照搬

| 项目 | 原板 ESP32-S3 (ES3C28P) | 目标板 ESP32-WROOM-32 (2432S028) | 移植处理 |
|------|------------------------|----------------------------------|----------|
| CPU / 内存 | 双核 + 8MB OPI PSRAM | 双核 + **无 PSRAM**，320KB SRAM | 关闭 320×240×2=150KB 离屏帧缓冲，改为直绘模式 |
| Flash | 16MB | 常见 4MB | 使用 `huge_app.csv` 分区（3MB 应用区） |
| 屏幕 | ILI9341V 240×320 SPI | ILI9341V 240×320 SPI（部分为 ST7789） | 复用 320×240 横屏布局；新增面板宏 |
| 触摸 | FT6336G 电容触摸（I2C） | **XPT2046 电阻触摸（软件 SPI）** | 新增 `Touch_XPT2046` 配置 |
| 电池 | GPIO9 ADC + TP4054 | **GPIO34 ADC（电池版 CYD，2:1 分压），无硬件充电检测** | `PIN_BAT_ADC = 34` / `BAT_ADC_DIVIDER = 2.0`；未检测到电池时电量仍显示 `—` |
| 串口 | USB CDC + UART0 双路 | UART0（CH340/CP2102）单路 | 去掉 `Serial0` 与 USB 补发逻辑 |
| 音频 | 已移除 | 无 | 不受影响 |
| 背光 | GPIO45 | **GPIO21**（PWM） | 引脚表按板型切换 |

### 无 PSRAM 的显示适配
- **V0.7.4 频闪修复**：不再每秒整屏重绘。整屏 `render()` 只在页面/数据真正变化时执行；空闲页大时钟与通联页"持续时间"由 `refresh_second()` 只重绘各自的小矩形区域。后台数据仅在内容真变化时 `mark_dirty()`（`duration` 每秒增长不再算变化）。
- 不再创建整屏 `LGFX_Sprite`；`src/ui_render.cpp` 在未定义 `BOARD_HAS_PSRAM` 时走 `lcd` 直绘。
- 直绘模式只在 **页面切换 / 键盘开关 / 通联状态切换** 时清屏，常规每秒刷新由各面板覆盖自身区域，降低闪烁。
- 文字抗锯齿合成在无 PSRAM 时直接使用调用方底色 `bg`，不再对每个字形做 LCD `readRect` 回读，显著减少 SPI 往返、避免拖慢触摸响应。
- 原 ESP32-S3 构建仍保留离屏帧缓冲与回读逻辑（由 `BOARD_HAS_PSRAM` 条件编译），不受影响。

---

## 2. 引脚定义（ESP32-2432S028 / CYD）

引脚集中在 `include/board_pins.h` 的 `BOARD_SUNTON_2432S028` profile：

| 功能 | GPIO |
|------|------|
| TFT SCLK | 14 |
| TFT MOSI | 13 |
| TFT MISO | 12 |
| TFT CS | 15 |
| TFT DC | 2 |
| TFT RST | -1（与 EN 共用） |
| 背光 BL | 21（高电平点亮，PWM） |
| 触摸 XPT2046 SCLK | 25 |
| 触摸 XPT2046 MOSI | 32 |
| 触摸 XPT2046 MISO | 39 |
| 触摸 XPT2046 CS | 33 |
| 电池 ADC（电池版） | 34（实测 2.10V ≈ 4.20V/2，2:1 分压；GPIO35 实测无电压） |

> 显示 SPI 使用 `SPI2_HOST`（经典 ESP32 的 HSPI）；XPT2046 使用独立软件 SPI，与显示总线零冲突。

### 显示方向（V0.7.3，CYD 2USB 变体）
- 当前板子的玻璃按 **320×240 原生横屏排列且镜像安装**，故面板声明为 `LCD_PANEL_W/H = 320/240`、`LCD_OFFSET_Y = 80`、`LCD_OFFSET_ROTATION = 0`、`LCD_PANEL_RGB_ORDER = 1`，旋转使用 LovyanGFX 的镜像旋转 `LCD_ROTATION_BASE = 4`（翻转 180° 为 6）。
- 触摸 `TP_OFFSET_ROTATION = 7`，与显示内部旋转 4 合成后 r=3，与经典 CYD 同一坐标帧；若触摸方向不对，可尝试 0/1/2/3 等其它值。
- 如果刷到经典 CYD（240×320 竖屏原生、非镜像玻璃）板子上画面方向/镜像不对，把 `LCD_PANEL_W/H` 改回 `PANEL_NATIVE_W/H`、`LCD_OFFSET_Y` 改 0、`LCD_ROTATION_BASE/FLIP` 改 `1/3`、`TP_OFFSET_ROTATION` 改 0 即可。

### 变体说明
- **ST7789 面板版本**：在 `platformio.ini` 的 `[env:esp32-wroom]` `build_flags` 中追加 `-DBOARD_SUNTON_2432S028_7789`。
- **颜色红蓝颠倒**：把 `LCD_PANEL_RGB_ORDER` 改为 `1`。
- **画面反色**：把 `LCD_PANEL_INVERT` 改为 `1`。
- **触摸方向异常**：调整 `TP_OFFSET_ROTATION`（0/1/2/3）或触摸原始范围 `TP_X_MIN/MAX`、`TP_Y_MIN/MAX`。
- **花屏/撕裂**：把 `LCD_SPI_FREQ` 从 `40000000` 降到 `20000000`。
- **电池电压偏差**：用万用表实测电池电压后校准 `BAT_ADC_DIVIDER`（= 实测电压 / 串口 `[BAT]` 日志里的引脚 mV）。
- 屏幕默认方向为正常横屏（`DEFAULT_DISPLAY_FLIP = 0`），仍可在 设置 → 屏幕 180° 翻转 中切换。

---

## 3. 编译与烧录

### PlatformIO 命令行（推荐）
```bat
pio run -e esp32-wroom
pio run -e esp32-wroom -t upload --upload-port COM5
pio device monitor --port COM5 --baud 115200
```
`platformio.ini` 已把 `default_envs` 设为 `esp32-wroom`，直接 `pio run` 就是 WROOM 目标；
原 ESP32-S3 环境仍保留为 `[env:esp32-s3]`（`pio run -e esp32-s3`）。

### Windows 脚本
- `scripts\build.bat`：编译 WROOM 固件（`.pio\build\esp32-wroom\firmware.bin`）
- `scripts\build_flash.bat` / `scripts\upload.bat`：自动识别 CH340/CH9102/CP2102 串口并编译烧录
- `scripts\monitor.bat`：打开 115200 串口监视

> ESP32-WROOM-32 常见 4MB Flash，分区表为 `huge_app.csv`（应用区 3MB）；当前固件约 2.3MB。
> 若模块是 8MB/16MB Flash，可把 `board_build.flash_size` / `board_upload.flash_size` 改为对应容量，分区表仍可沿用。

---

## 4. 使用注意事项

0. **电池电量（V0.7.7）**：未做过压降校准前，按实测端电压显示电量（纯电池冷启动不再虚构 200mV 补偿，不会长期停在 100%）；插一次 USB 充电再拔掉后，自动测出负载压降并保存 NVS，之后插拔瞬间电量保持稳定、随放电缓慢下降。满电锂电池 4.2V→4.06V 才降到约 90%，刚拔线后 100% 维持一段时间属正常。

1. **首次使用 / 配网**：固件不再内置 Wi-Fi 凭据（`include/wifi_presets.h` 预置表已清空）；开机无已保存凭据时自动开配网热点 `Pi-star Terminal`（密码 `12345678`），手机连热点访问 `http://192.168.4.1/` 或在屏上「设置 → Wi-Fi 配网」完成配网，之后自动连接 `pi-star.local`。
2. **电池**：本 CYD 2USB 变体的电池分压实测接 **GPIO34**（2:1 分压，V0.7.6 实机引脚 2.10V ≈ 4.20V/2；GPIO35 实测无电压）。开机后串口会打印 `[BAT] 电池电压采样 GPIO34` 与 `[BAT] 检测到电池: x.xxV`；未装电池或读数无效时电量显示 `—`。串口命令 `p` 可打印各空闲 ADC 引脚读数，便于排查；该板无 CHRG 硬件检测脚，充电状态由 `battery.cpp` 按端电压跃升软件估算。
3. **电阻触摸**：XPT2046 为按压式触摸，点击时需轻压；界面按钮热区已比视觉边界外扩 1px。
4. **网页门户与管理功能**：与原版完全一致（`http://<终端IP>/`，含 `/battery-trace` 等），电池采样轨迹可直接在网页或串口命令 `t`/`b` 查看。
5. **刷机后旧凭据**：NVS 中此前保存的 Wi-Fi 凭据不会随普通烧录清除；若要彻底从零配网，可先 `pio run -t erase`（或 `esptool erase_flash`）再烧录，或在配网界面覆盖保存新 Wi-Fi。

---

## 5. 已做验证
- PlatformIO `esp32-wroom`（board `esp32dev`，ESP32-WROOM-32，4MB Flash）编译成功：
  - RAM: 32.1%（105,084 / 327,680 B）
  - Flash: 73.6%（2,314,863 / 3,145,728 B，`huge_app.csv`）
- 未连接实机烧录/抓日志；上板后请按串口日志核对 `[LCD]`、`[TOUCH]`、Wi-Fi 与 Pi-Star 连接状态。
