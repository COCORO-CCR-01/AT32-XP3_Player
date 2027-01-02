# XP3 Player — Windows XPK tools + ESP32-P4

这是一套把已解密的 KiriKiriZ / XP3 游戏转成 MCU 可读内容的实验工程。
项目面向 **ESP32-P4 + 452×1280 屏**；AT32F435 路线已放弃，不再作为开发目标。

> **当前状态（2027-01-02）**：Windows 浏览器阅读器（静态 + 第一版动画）、XPK1 单文件打包/校验、XTF 私有 USB 协议上位机端已实现。  
> **ESP32-P4 的 TF 写入已打通**：升级到 IDF v6.1.1，合入 issue #19361 的软件 CMD12 / 驱动强度 workaround，并用 512B 单块写入绕过剩余的多块写问题。4KB、**8MiB 上传+回读 SHA-256 已验证**。  
> **目前限制**：上传速度约 **0.16 MiB/s**；完整 xpk 未实传。AT32F435 路线已放弃。
>
> **合并固件已能运行**：`esp32p4-xpk-lyrics` 是新的主线 —— App Launcher + 歌词屏（保留 C5 WiFi，移除水平仪）+ XPK 阅读器（四款游戏、全书逐句、backlog、常规/快速存档）。两边共用一份大字库，统一 **RGB888 + P4 PPA 硬件旋转 + DMA**；16MB flash 中 app 约 13.3MiB。音频与动画尚未接入。

![Windows 上位机](host_tool/gui_preview.png)

## 目录

| 目录 | 内容 |
|---|---|
| `windows_player/` | Windows 浏览器阅读器：四款游戏的文本/背景/语音/BGM，双层交叉淡入淡出、擦除转场、镜头缓动、文字入场与“动画”开关（第一版，非原版 KAG 引擎） |
| `host_tool/` | **XP3 → XPK 上位机**（Tkinter GUI + CLI）：导入游戏库、打包 RGB888 `.xpk`、独立校验；包含 XTF 私有链路上位机驱动（P4 上传 8MiB 已验证，速度约 0.16MiB/s） |
| `esp32p4-lvgl-hello/` | P4 + LVGL 9.6 + AXS15260 452×1280 显示 Hello World 工程（已实物验证显示） |
| `esp32p4-tfhost/` | P4 TF 私有通道：TinyUSB CDC、XTF 协议、SDMMC 写入 workaround（v6.1.1 + 软件 CMD12 + 512B 单块写）；上传/回读已验证 |
| `esp32p4-xpk-player/` | P4 XPK1 阅读器原型：四款游戏菜单、全书逐句触摸翻页、中文大字库、backlog、常规与快速存档（尚无音频/动画） |
| `esp32p4-xpk-lyrics/` | **当前主线**：Launcher + 原歌词屏（C5 WiFi，已砍水平仪）+ XPK 阅读器；RGB888 + PPA 硬件旋转 + DMA；共用字库，16MB flash 放得下 |
| `host_tool/gui_preview.png` | 不包含游戏素材的上位机界面截图 |

## 文档入口

- [Windows 阅读器说明](windows_player/README.md)
- [XPK1 格式与上位机说明](host_tool/README.md)
- [P4 TF 实验与 XTF 协议记录](esp32p4-tfhost/README.md)
- [P4 LVGL 显示工程说明](esp32p4-lvgl-hello/README.md)
- [P4 XPK 阅读器说明](esp32p4-xpk-player/README.md)
- [P4 合并固件：App Launcher + 歌词屏 + XPK 阅读器](esp32p4-xpk-lyrics/README.md)

## 关于游戏数据

仓库**不包含任何游戏资源、提取数据、解密密钥、生成的 `.xpk` 或含游戏画面的截图**。
要重新生成本地数据，需要自己合法获得游戏文件，然后按对应工程的 README 在本机解密、导入并打包。
`.gitignore` 已忽略 work/、dist/、tools/ 和游戏目录，避免误提交。

## 当前关键结论

- Windows 端 XPK 打包/校验经验证：四款游戏的 P4 横屏 1280×452、RGB888、保留纵横比的本地样例包均已通过 `xpk_reader.py --verify`；样例包约 3GB，不随仓库提交。
- `.xpk` 是未加密单文件，固定头部 + 分区目录 + 逐句文本/动画索引 + 资源表 + 原始图片/音频数据；图片按比例缩小不拉伸，16:9 约 804×452，余下长条留给 UI/文本。
- P4 私有通道不是 USB Mass Storage：TinyUSB CDC-ACM + `XT` 帧协议；上位机 `p4link.py` 是用户态“私有驱动”。握手、列举、读取、写入均已验证，**写入当前用 512B 单块 CMD24（0.16MiB/s），速度仍待优化**。
- P4 写入修复依赖 ESP-IDF v6.1.1 + 本地 SDMMC 补丁；旧的 IDF 5.5.6 和环境仍可保留用于回退。AT32F435 方案已放弃。
- P4 阅读器目前使用 IDF 5.5.6 的显示栈（保持已验证的 AXS15260 显示配置），全链路 RGB888；字库 `lyrics_font_24/40` 来自公开仓库 [ATRI-lyrics_screen](https://github.com/COCORO-CCR-01/ATRI-lyrics_screen) 的字体生成工程，已随本项目提交。
- 合并固件中：TF 卡使用 SDMMC **slot 0**，C5 ESP-Hosted WiFi 使用 **slot 1**，两者可以共存；Launcher 和歌词屏两个应用通过 NVS 启动模式 + 软重启切换（两套显示栈的 UI 尚未合并为同一个 LVGL display）。
