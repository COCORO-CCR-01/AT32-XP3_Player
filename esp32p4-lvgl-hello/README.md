# ESP32-P4 + LVGL 9.6 驱动 HL062CTIPS-M（452×1280）显示 Hello World

**状态：已烧录、实物确认显示正常**（2026-12-11，COM19）。
屏幕中央显示 `Hello World`，下方 `ESP32-P4 + LVGL v9.6.0`，底部 `HL062CTIPS-M | 452x1280 | MIPI-DSI`。

| 项 | 值 |
| --- | --- |
| 主板 | Esp32p4-Aibox（ESP32-P4NRW32 **rev3.2**，实测 **16MB** Flash / 32MB PSRAM） |
| 屏幕 | HL062CTIPS-M，6.2" IPS，452×1280，AXS15260，RAMless，2-lane MIPI-DSI |
| ESP-IDF | v5.5.6（`D:\ProgramFiles\Espressif\esp-idf`） |
| LVGL | **9.6.0**（v9 系列最后一版，2026-09-16） |
| 面板驱动 | 本地 `components/esp_lcd_axs15260`，取自工作区已点亮的参考工程 `esp32-p4-c5-aibox-mipi_lcd` |
| 串口 | USB-Serial-JTAG（本机 COM19），日志走 USB，不经过 UART 桥 |

---

## 1. 硬件连接（从原理图 + 参考工程核对）

| 信号 | ESP32-P4 | 网络名 | 说明 |
| --- | --- | --- | --- |
| LCD 复位 | **GPIO26** | `LCD_RST` | 低有效；与 `TP_RST` 在 FPC 上短接 |
| 背光 | **GPIO30** | `LCD_BL` → `BL_CTR` | 接 SY7200 `EN/PWM`，LEDC 5 kHz 调光 |
| 触摸 SDA | **GPIO28** | `TP_SDA` | 本示例未启用触摸 |
| 触摸 SCL | **GPIO29** | `TP_SCL` | 本示例未启用触摸 |
| 触摸 INT | **GPIO27** | `TP_INT` | 本示例未启用触摸 |
| DSI | 专用引脚 | `D0/D1/CLK` | 板子只走 **2 条数据 lane** |

电源：面板 `VDD`/`IOVCC` = 3.3 V；背光由 SY7200 升到约 9 V（12 颗 LED）。
DSI PHY 由 P4 内部 LDO 通道 3 供 2.5 V。

---

## 2. 显示参数（这块屏的关键，和常规 RGB565 屏不同）

| 参数 | 值 | 原因 |
| --- | --- | --- |
| 颜色格式 | **RGB888**（LVGL 缓冲、DPI 输入/输出、3Ah=0x77 全链路） | 参考工程实测该屏用 RGB565 会颜色异常；面板规格为 16.7M 色 |
| DSI | 2 lane @ **1000 Mbps** | 参考工程已验证值 |
| 像素时钟 | **48 MHz**（约 47 Hz 刷新） | 参考工程已验证值 |
| 时序 | HBP/HFP/HSW = 90/90/10，VBP/VFP/VSW = 10/250/50 | AXS15260 厂家初始化文件 |
| 帧缓存 | 1 块 PSRAM（452×1280×3B ≈ 1.74 MB），DMA2D 拷贝 | 面板 **RAMless**，DSI 必须持续视频输出 |
| LVGL | 2 块 PSRAM 局部缓冲（452×40 px RGB888），PARTIAL 模式 | CPU/内存占用小，首帧约 32 次 flush |

> AXS15260 没有 GRAM，不能用「画完就停」的 SPI/8080 思路；必须让 DSI 一直扫描，
> 所以这里是 `esp_lcd` DPI 面板 + 持续视频流，LVGL 只往帧缓存里补局部区域。

---

## 3. 目录结构

```
esp32p4-lvgl-hello/
├── CMakeLists.txt
├── sdkconfig.defaults          # P4/16MB Flash/PSRAM/LVGL/实验特性
├── components/
│   └── esp_lcd_axs15260/       # AXS15260 面板驱动（含厂家初始化序列）
│       ├── CMakeLists.txt
│       ├── include/esp_lcd_axs15260.h
│       └── src/esp_lcd_axs15260.c
├── main/
│   ├── CMakeLists.txt
│   ├── idf_component.yml       # 仅依赖 lvgl/lvgl 9.6
│   └── main.c                  # DSI + 面板 + LVGL 端口 + Hello World
└── docs/boot_hello_p4.log      # 实机启动日志
```

---

## 4. 构建、烧录、看日志

```powershell
. D:\ProgramFiles\Espressif\idf.ps1
cd C:\Users\Atri\Desktop\lyrics\esp32p4-lvgl-hello
idf.py build
idf.py -p COM19 flash
idf.py -p COM19 monitor
```

> 本机串口是 **COM19**（USB-Serial-JTAG）。换机器时用设备管理器确认端口。
> 日志是 UTF-8；若终端是 GBK 出现乱码，先执行：
> `[Console]::OutputEncoding = [System.Text.Encoding]::UTF8`（驱动日志已改为 ASCII，固件本身无中文输出）。

首次 build 会从组件仓库拉取 LVGL 9.6（约 110 MB），之后走缓存。

### 正常日志（节选）

```
I (737) p4_hello: ESP32-P4 LVGL Hello World bring-up
I (921) axs15260: sending AXS15260 init sequence...
I (1178) axs15260: init sequence sent
I (1188) axs15260: AXS15260 panel created (452x1280)
I (1188) axs15260: display ON
I (1188) p4_hello: AXS15260 panel ready: 452x1280, 2-lane DSI @1000Mbps, dpi 48MHz, RGB888
I (1191) p4_hello: UI created, LVGL version 9.6.0
I (1196) p4_hello: first frame flushed to panel (0,0)-(451,39)
I (1224) p4_hello: backlight on (70%), LVGL task running
I (6206) p4_hello: heartbeat: lvgl ok, internal free=191783, psram free=31707012
```

完整日志见 `docs/boot_hello_p4.log`。

---

## 5. 这次踩到的坑（都是实测结论）

| # | 现象 | 根因 | 解决 |
| --- | --- | --- | --- |
| 1 | 烧录后启动即 `assert failed: init_flash ... Detected size(16384k) smaller than ... (32768k)` | 原理图写 W25Q256 32MB，实物是 **16MB BOYA** | `CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y`、`CONFIG_SPI_FLASH_SUPPORT_BOYA_CHIP=y` |
| 2 | `abort()` 在 `esp_lcd_new_dsi_bus → _mipi_dsi_ll_set_phy_pllref_clock_source` | 驱动宏 `MIPI_DSI_PHY_CLK_SRC_DEFAULT` 在 IDF 5.5 里是 **legacy PLL_F20M**，只支持 P4 rev<3；本板是 **rev3.2** | `bus_cfg.phy_clk_src = 0`，让 IDF 按芯片版本自动选 XTAL |
| 3 | 串口没有任何日志 | 默认 primary console 是 UART0，板子没有 UART 桥 | `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y` + 关掉 UART 默认控制台 |
| 4 | 参考工程能亮、自己按同样代码却花屏 | 缺 `CONFIG_IDF_EXPERIMENTAL_FEATURES=y`（影响 200 MHz PSRAM/MSPI 时序） | 已在 `sdkconfig.defaults` 打开，并配 256KB L2 / 128B line / `-O2` |
| 5 | 自己按 RGB565 驱动颜色不对 | 这块 AXS15260 屏参考工程全链路用 **RGB888** | LVGL/DPI/3Ah 全部 RGB888 |
| 6 | `idf.py monitor` 被驱动里的 emoji 日志搞崩（GBK 编码） | 参考驱动日志带 📋✅ 等字符 | 已把驱动日志改成 ASCII，中文注释保留 |

---

## 6. 实现要点

- **面板初始化在 DPI 视频流启动之前**：驱动在 `esp_lcd_new_panel_axs15260()` 里先发 DBI 初始化命令，
  再创建 DPI 面板；`esp_lcd_panel_init()` 才真正开视频流。顺序反了命令发不进去。
- **复位由应用手动做**：GPIO26 低 10 ms → 高 170 ms，之后不再翻转（与触摸共用，触摸初始化若再复位会把 LCD 一起复位黑屏）。
- **flush 完成回调**：DMA2D 是异步的，`on_color_trans_done` 里调用 `lv_display_flush_ready()`；
  LVGL 单/双缓冲都会等上一笔 flush 完成再发下一笔，不会踩 DMA。
- **背光**：LEDC 5 kHz、70% 占空比，`LCD_BL_DUTY_PERCENT` 可改；上电时先 0%，面板初始化完再开。

---

## 7. 还没做 / 下一步

- **触摸**：参考工程 `components/esp_lcd_axs15260` 里带 `esp_lcd_touch_axs15260.c`
  （I2C0，地址 **0x3B**，INT 事件模式，GPIO27/28/29），本工程只拷了显示部分。
  需要触摸时把 touch 源文件一起编进来，按参考工程 `axs15260_touch_attach()` 挂 `lv_indev` 即可。
- **横竖屏**：当前按面板原生 452×1280 竖屏显示。参考工程旋转 90° 成 1280×452，
  用 LVGL `sw_rotate` + P4 PPA 硬件旋转。
- **刷新率**：48 MHz 像素时钟对应约 47 Hz；要 60 Hz 可试 62 MHz（需同步调 lane rate 与时序）。
