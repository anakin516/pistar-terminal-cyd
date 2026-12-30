# Pi-Star OS 仪表盘监控终端（ESP32-WROOM-32 / 2.8 寸 CYD 2USB）

ESP32-WROOM-32 + 2.8 寸 320x240 触摸屏（ESP32-2432S028 / CYD 2USB 变体）的 Pi-Star OS 监控终端。
界面为 320x240 横屏三标签页：**监控 / 记录 / 设置**，支持实时通联弹卡、通联记录（32 条）、电池电压采样、
板载扬声器摩斯提示音（开机 59 / 关机 73）、屏幕 Wi-Fi 配网与网页门户。

## 硬件

- 主控：ESP32-WROOM-32（4MB Flash，无 PSRAM），Arduino framework
- 显示：ILI9341 / ST7789 240x320 SPI（横屏 320x240），LovyanGFX
  - SCK 14 / MOSI 13 / MISO 12 / CS 15 / DC 2 / 背光 21
  - 2USB 变体玻璃按 320x240 原生横排 + 镜像安装：使用 LovyanGFX 镜像旋转 4/6
- 触摸：XPT2046 电阻触摸（软件 SPI：SCK 25 / MOSI 32 / MISO 39 / CS 33）
- 电池：GPIO34 ADC（2:1 分压，实测 2.10V ≈ 4.20V/2），无硬件充电检测脚
- 扬声器：8002E 功放，音频 GPIO26（LEDC 700Hz 方波），功放使能 GPIO4（低有效）

## 固件下载与烧录

`firmware/` 目录提供 V0.7.14 编译产物（ESP32-WROOM-32，4MB Flash，`huge_app.csv` 分区）：

| 文件 | 烧录地址 |
|------|----------|
| `firmware_factory_0x0.bin` | 0x0（整片合并镜像，可直接烧录） |
| `bootloader.bin` | 0x1000 |
| `partitions.bin` | 0x8000 |
| `firmware.bin` | 0x10000 |

```bat
esptool --chip esp32 --port COMx --baud 460800 write_flash 0x0 firmware\firmware_factory_0x0.bin
```

或使用 PlatformIO：

```bat
pio run -e esp32-wroom
pio run -e esp32-wroom -t upload --upload-port COMx
pio device monitor --port COMx --baud 115200
```

## 首次使用 / 配网

- 固件**不内置任何 Wi-Fi 凭据**（`include/wifi_presets.h` 为空表）。
- 开机无凭据时自动开启配网热点 `Pi-star Terminal`（密码 `12345678`），
  手机连接后访问 `http://192.168.4.1/`，或在屏上「设置 → Wi-Fi 配网」完成配网。
- 终端通过 mDNS 名 `pi-star.local` 访问 Pi-Star OS（默认登录 `pi-star / raspberry`，可在设置页修改）。
- 网页门户：`http://pistar-terminal.local/`

## 目录

- `src/` `include/`：固件源码（`board_pins.h` 为板级引脚/显示参数，`project_config.h` 为全局配置）
- `firmware/`：编译产物（V0.7.14）
- `scripts/`：Windows 下编译/烧录/监视脚本（GBK 编码 .bat）
- `tools/`：字体生成脚本与 Pi-Star 接口探测脚本
- `README_ESP32_WROOM.md`：WROOM-32 2.8 寸移植说明（引脚、显示参数、变体调整等）
- `README_中文.md`、`VERSION.txt`：完整功能说明与版本记录

## 键盘 / 串口命令

- 串口 115200：`b` 打印电池状态，`t` 打印电池采样轨迹，`p` 打印空闲 ADC 引脚读数
- 心跳日志每 10s 一行（`[HB] up=... heap=...`），用于确认固件存活
