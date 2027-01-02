# ESP32-P4 XPK Lyrics（App Launcher + 歌词屏 + XPK 阅读器）

在 `ATRI-lyrics_screen` 的歌词屏基础上，合并进 `esp32p4-xpk-player` 的 XPK1 阅读器，并改成 **APP LAUNCHER**。一套 16MB flash 固件包含两套应用，共用同一份大字库；两边的显示都统一为 **RGB888 + P4 PPA 硬件旋转 + DMA 发送**。

> 状态（2027-01-02）：合并工程已编译、烧录并启动。
> - App Launcher（XP3 阅读器 / 歌词屏）已经显示并可用
> - XP3 阅读器改为 PPA 硬件 SRM 旋转（不再 CPU 逐像素转置）
> - 歌词屏的 LVGL 缓冲也从 RGB565 改成 RGB888，PPA 输入/输出均为 RGB888
> - 歌词屏原有的 WiFi/ESP-Hosted 已恢复（C5），TF 卡改到 SDMMC slot 0 以避免与 C5 SDIO slot 1 冲突
> - 原歌词屏的**水平仪页面已砍掉**，设置页的对应入口改为“返回启动器”
> - 固件约 **13.33MiB**，factory 分区 15.62MiB，余约 2.4MiB

## 两个应用

### App Launcher（默认）

由 `main/xpk_app.c` 提供，显示 1280×452 的 Launcher，两张应用卡片：

- **XP3 阅读器**：留在当前进程，进入四游戏菜单
- **歌词屏**：写入 NVS `xp3boot/mode = 1`，然后 `esp_restart()`；重启后 `app_entry.c` 进入 `lyrics_app_main()`

Launcher 的 `XP3` 侧继续使用原阅读器功能：TF 根目录四个 `*.xpk`、游戏菜单、整部作品按 `LINE` 逐句、背景图切换、24/40px 字库、AXS15260 触摸、64 条 backlog、常规 Save/Load 和独立 QSave/QLoad。

### 歌词屏

原 `ATRI-lyrics_screen` 的歌词终端功能保留，包括音乐歌词（USB-Serial-JTAG 串口/DJ 台输入）、第二屏、时钟/天气、设置、电池、封面等；**不包含水平仪**。设置页右上角的“水平仪”按钮换成了“返回启动器”。

返回 Launcher：写入 NVS `xp3boot/mode = 0` 后重启，默认进入 Launcher。

C5 WiFi 经过 ESP-Hosted 正常工作：日志可见 `wifi_mgr: STA started`、`auto connect to ...`。`hosted` 的 SDIO 使用 slot 1（GPIO14..19/54）；因此**阅读器 TF 卡必须使用 SDMMC slot 0（GPIO39..44）**，不能再用旧阅读器的 slot 1。

## 显示栈：统一 RGB888 + PPA + DMA

### 歌词屏

沿用其原 PPA 双 framebuffer 方案，但把 LVGL 层改成 RGB888：

- `LV_COLOR_FORMAT_RGB888`，LVGL 全屏直接渲染缓冲 = `1280×452×3 ≈ 1.74MB`
- PPA SRM：`in.srm_cm = PPA_SRM_COLOR_MODE_RGB888`，`out = RGB888`，旋转 270°，输出到 DPI 驱动自己的 452×1280 framebuffer
- `esp_lcd_panel_draw_bitmap(..., driver_fb)` 做 DMA 翻转；`on_frame_buf_complete` 更新 active framebuffer
- 原 RGB565 的软件 fallback 也改成 RGB888 字节拷贝

### XPK 阅读器

- LVGL 全屏 1280×452 RGB888 缓冲
- 每次 flush：**PPA `ppa_do_scale_rotate_mirror`**（RGB888→RGB888，270°）写入物理 452×1280 `s_rot_buf`（PSRAM/DMA 可读）
- 再用 `esp_lcd_panel_draw_bitmap` 的 DMA2D/DPI 路径发送整帧
- PPA 失败时才回退 CPU 转置（带警告）；正常不会走
- 不再使用 LVGL matrix rotation（会花屏）

**颜色顺序**（重要，之前踩过）：

- XPK 资产是 R,G,B；LVGL 9 的 RGB888 内部/PPA RGB888/DPI 该路径实际字节顺序是 B,G,R
- 只在图片载入时做一次 RGB→BGR（`xpk_player.c`）
- PPA/转置**不再交换**通道，否则标题金色会变青色、天空变橙色

## 为什么用重启切换而不是同一时刻并存两套 UI

歌词屏是原工程：LVGL RGB888 + PPA 双 framebuffer + DMA 翻转；阅读器是另一套 LVGL + PPA 输出到 s_rot_buf + DMA2D。两者都拥有独立的 `lv_display`、DSI 面板与帧缓存，不能在同一个时刻同时初始化。
因此合并采用最稳的方式：**同一固件里编入两套 app，共用一个 app_main 调度和字库；Launcher 选择后通过 3 秒左右的软重启切换**。等未来把两边 UI 移植到同一个 LVGL display 上，就可以去掉 NVS/重启，做成真正常驻的 Launcher。

## 体积 / 分区

`partitions.csv` 已使用歌词屏工程的布局：

```
nvs      0x9000   0x6000
phy_init 0xf000   0x1000
factory  0x10000  0xFA0000   (15.62MiB)
wall     0xFB0000 0x50000
```

实测 `p4_xpk_lyrics.bin` = `0x00d54170`（13.33MiB），factory 余 `0x24BE90`（2.4MiB）。体积主要来自共用的 `lyrics_font_24/40` 两套字模（约 11.4MiB）；时钟/天气字体等额外占用较小。

## 构建

需要 **ESP-IDF v5.5.6**（与原歌词屏/显示工程一致）和原歌词屏的 `managed_components`（LVGL 9.6、esp_hosted 等）。

```powershell
. 'D:\ProgramFiles\Espressif\idf.ps1'
cd esp32p4-xpk-lyrics
idf.py build
idf.py -p COM19 flash     # 端口按实际枚举；本机曾为 COM6/COM19
idf.py -p COM19 monitor
```

- 首次构建约需数分钟；字体源文件共 73MB，编译慢属正常。
- 不要再烧成旧 `esp32p4-xpk-player` 的 14MB 分区布局：合并工程使用 `partitions.csv` 的 15.62MB factory + `wall` 分区，必须整包烧录。
- 旧歌词屏 README 中“WiFi 未实现”“水平仪可用”都不适用于本合并工程；WiFi 已实现并保留，水平仪已移除。

## 文件结构

- `main/app_entry.c/.h` — 总 `app_main`、NVS 启动模式、应用调度
- `main/main.c` — 原歌词屏 app（`lyrics_app_main`），已改 RGB888/PPA，移除水平仪，加返回启动器
- `main/xpk_app.c` — Launcher 与 XPK 阅读器（`xpk_app_main`），PPA 旋转 + DMA；TF slot 0
- `main/xpk_player.c/.h` — XPK1 读取（任意全局行、同图复用、RGB→LVGL BGR）
- `main/xpk_format.h` — XPK1 结构体
- `main/battery.c/.h`, `imu.c/.h`, `net_lyrics.c/.h`, `wifi_manager.c/.h` — 原歌词屏外设/网络模块（IMU 水平仪页面已不使用）
- `main/fonts/` — 原歌词屏的 24/40px 字库、时钟/天气字体；`xpk_fonts.h` 给阅读器声明同一份 `lyrics_font_24/40`
- `components/esp_lcd_axs15260/` — 显示 + 触摸驱动
- `partitions.csv` — 15.62MB factory + wall 分区
- `sdkconfig.defaults` — P4、PSRAM、FATFS LFN、FATFS heap、LVGL 配置；`sdkconfig` 不入库

## 授权 / 上游

- 歌词屏及字体/界面来自公开仓库 [ATRI-lyrics_screen](https://github.com/COCORO-CCR-01/ATRI-lyrics_screen)（`firmware/main/fonts/`）。
- 阅读器和 XPK1/Windows 工具来自 [AT32-XP3_Player](https://github.com/COCORO-CCR-01/AT32-XP3_Player)（仓库名历史遗留，当前主目标是 ESP32-P4）。
- XPK 资产属于游戏内容，不随仓库提交；界面代码请遵循上游仓库的许可。

## 尚未完成

- 音频解码/播放（语音、BGM）
- KAG 式动画/转场；当前只是逐句文本 + 背景图
- 同一个常驻 LVGL display 的无缝应用切换（现在是 NVS + 重启）
- 阅读器结束后返回菜单、进度自动保存槽位命名等细节
- 原歌词屏设置里的 WiFi 设置页/联网能力依赖 C5 固件，需保持 C5 已烧相关固件
