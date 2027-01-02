# ESP32-P4 XPK Player

在已经点亮的 `esp32p4-lvgl-hello` 基础上合并的 **P4 阅读器原型**：从 TF 卡读取 `XPK1` 单文件包，在 452×1280 的 AXS15260 屏上以 1280×452 横屏显示背景图和中文台词，支持触摸翻句、backlog 和两套存档槽。

> 状态（2027-01-02）：菜单、整部作品按 `LINE` 顺序翻页、换背景图、触摸、中文字库、历史记录、常规 Save/Load、QSave/QLoad 已在实物上跑通。  
> **尚未做**：音频（语音/BGM）、淡入淡出/擦除动画、章节/场景选择、触摸滑动、返回菜单按钮、多存档位。当前是阅读器原型，不是完整游戏引擎。

## 已实现的功能

- **游戏菜单**：读取 TF 根目录下四个 `*_p4_rgb888_1280x452.xpk` 的标题和句数，2×2 卡片点选进入（Kinsenka / GINKA / Valkyrie Tune / ATRI）。
- **全书翻句**：点屏幕下一句，从 `LINE[0]` 一直走到该游戏最后一句再回到开头；背景图变化时从 `ASET/DATA` 载入对应 RGB888 图。背景 `image_id=0` 时保持上一张图。
- **字体**：移植 `lyrics` 工程的 `lyrics_font_24`（标题、说话人、长句）和 `lyrics_font_40`（普通台词）。句子超过 58 个 Unicode 字符时自动用 24px，避免溢出版面。
- **触摸**：AXS15260 I2C0（SDA28/SCL29/INT27，地址 0x3B），物理 452×1280 坐标映射到逻辑 1280×452：`x_l = y_p, y_l = 451 - x_p`。
- **Backlog**：64 条 PSRAM 环形历史记录；阅读页点“历史”打开全屏历史页，每页 3 条，可上一页/下一页/关闭。
- **常规存档**：点“存档”把当前全局行号写入 NVS 的独立 key；点“读档”跳回；只有再次点“存档”才覆盖。
- **快速存档**：点“快存/快读”操作另一套 NVS key；此外每翻 8 句或回到开头时自动更新快速存档，不碰常规存档。
- 菜单卡片同时显示常规存档和快速存档的行号（有则显示）。
- 阅读页五个按钮：**历史 / 快存 / 快读 / 存档 / 读档**；点击按钮不会误触发翻页。

## 显示链路（踩坑记录）

- 屏是 **RAMless** 的 AXS15260，DSI 必须持续输出；沿用已验证的 2-lane @1000Mbps、48MHz 像素时钟、RGB888、PSRAM 帧缓存配置。
- 不要把 LVGL 的 display rotation/matrix 直接用于这块屏：以前 `lyrics` 和我都遇到过**横屏花屏**，原因是旋转后的 flush 区域/行宽与物理帧不一致。
- 当前做法：LVGL 直接渲染逻辑 **1280×452 RGB888 全屏缓冲**（`LV_DISPLAY_RENDER_MODE_DIRECT`），`lv_flush_cb` 用 CPU 逐像素转置到物理 **452×1280 RGB888** 缓冲：
  - `physical_row = logical_x`
  - `physical_col = 451 - logical_y`
- **颜色顺序**：XPK 图片是 R,G,B；LVGL 9 的 RGB888 内部缓冲是 B,G,R，因此只在**图片载入时**交换 R/B。flush 转置保持字节不变，不再交换（DPI 面板这条路径接受的就是 LVGL 的 B,G,R 顺序）。之前把转置也交换会导致整个 UI 和图片红蓝互换。
- `dpi_cfg.flags.use_dma2d` 保持默认（1）；转置后的物理缓冲和 LVGL 缓冲都在 PSRAM，DMA2D 可读。`lyrics` 后期改用 PPA+RGB565 的方案没有采用，本项目坚持全链路 RGB888。

## 字库

`main/fonts/lyrics_font_24.c`（21MB）和 `lyrics_font_40.c`（52MB）沿用公开仓库
[ATRI-lyrics_screen](https://github.com/COCORO-CCR-01/ATRI-lyrics_screen) 的 `firmware/main/fonts/`，是从 Windows 字体生成的字模（字符集见该工程的字体说明）。为保持与原字体一致，本仓库也包含这两份 `.c` 文件；它们合计约 73MB，会让 clone 和编译变大。

如果只想让这个阅读器正常工作而不带字库，可以从上方 lyrics 仓库或自己的生成结果中补齐对应文件。

## 构建 / 烧录

显示栈用 **ESP-IDF v5.5.6**（`D:\ProgramFiles\Espressif\esp-idf`，已验证显示），SDK 配置与触摸/菜单/存档代码也在该版本下编译通过。

```powershell
. 'D:\ProgramFiles\Espressif\idf.ps1'
cd esp32p4-xpk-player

idf.py set-target esp32p4    # 只有首次/无 sdkconfig 时需要；会从 sdkconfig.defaults 生成
idf.py build
idf.py -p COM6 flash
idf.py -p COM6 monitor
```

- 需要 IDF 5.5.6 的 LVGL 9.6 组件和 `esp_lcd_axs15260` 本地组件（含显示与触摸两个源文件）。
- `partitions.csv` 把 factory 分区扩到 **14MB**（`0x10000 + 0xE00000`），因为两个大字模让 app 约 **12.1MB**；必须用这份分区表重新烧录。旧 Hello 工程的 1.5MB 分区放不下。
- `sdkconfig.defaults` 已包含：16MB BOYA flash、PSRAM 200MHz、`IDF_EXPERIMENTAL_FEATURES`、`FATFS_LFN_HEAP`、LVGL 大字体 `LV_FONT_FMT_TXT_LARGE`、CJK 字库等；`sdkconfig` 本身是生成文件，不入库。
- TF 挂载：SDMMC slot1 4-bit、20MHz、`format_if_mount_failed=false`，只读打开 XPK，不格式化。
- 串口 COM6 是 USB-Serial/JTAG 日志；屏幕和触摸都不需要它。

## XPK 格式

沿用 `host_tool/xpk_format.h`（复制在 `main/xpk_format.h`）。播放器目前只解析：

- `XpkHeader` + 7 个 `XpkSection`
- `META`（语言索引默认语言、标题、`cover_asset_id`）
- `SCEN[0]`（仅用于初始扫描背景的 fallback；翻页使用全局展平的 LINE 下标）
- `LINE[global_line]`（5 语言 text/speaker 偏移、image_id）
- `TEXT`（UTF-8 NUL 字符串，偏移相对 TEXT 起点）
- `ASET` + `DATA`（只取 `kind=1, codec=1` 的 RGB888 图片）

音频、章节标题、逐场景选择、动画字段尚未使用。XPK 为未加密包，不要公开分发游戏资源。

## 文件

- `main/main.c` — 显示/转置、字体、游戏菜单、触摸、backlog、存档、阅读 UI
- `main/xpk_player.c/.h` — 只读 XPK1 行和 RGB888 图片解析（支持任意全局行、同图复用）
- `main/xpk_format.h` — XPK1 C 结构体
- `main/fonts/xpk_fonts.h` — `lyrics_font_24/40` 声明
- `main/fonts/lyrics_font_24.c` / `lyrics_font_40.c` — 来自公开 `ATRI-lyrics_screen` 工程的 LVGL 字模（合计约 73MB 源文件）
- `components/esp_lcd_axs15260/` — 显示驱动 + `esp_lcd_touch_axs15260.c` 触摸驱动
- `partitions.csv` — 14MB factory app 分区
- `sdkconfig.defaults` — P4 显示、PSRAM、FATFS LFN、LVGL 配置

## 已知限制

- 未接音频；点击只翻页。
- 未做原版 KAG 的分层动画、过渡、进度条、自动播放、设置等。
- 菜单选中游戏后没有屏幕内返回菜单（需重启/重新上电切换游戏）。
- 常规/快速存档每款游戏各 1 个槽位；NVS 每款占少量 key。
- 文本目前按 Unicode 字符数阈值（58）选择 24/40 字库；极端超长句仍可能被裁剪。
- 只支持 XPK 的 RGB888 P4 profile；RGB565 或音频尚未解析。
