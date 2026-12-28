# XP3 Player — Windows XPK tools + AT32F435 target

这是一套把已解密的 KiriKiriZ / XP3 游戏转成 MCU 可读内容的实验工程。
项目最初面向 **ESP32-P4 + 452×1280 屏**；P4 的 TF 写卡问题未解决后，主目标已转向 **AT32F435 + 320×240**。  
P4 代码、踩坑记录与 Windows 上位机都保留在本仓库，便于后续复用或回看。

> **当前状态（2026-12-28）**：Windows 浏览器阅读器（静态 + 第一版动画）、XPK1 单文件打包/校验、XTF 私有 USB 协议上位机端已实现。  
> **ESP32-P4 路线暂停**：TF 卡可挂载/列举，但上传写入在 SDMMC/SDSPI 多次尝试中都失败，未完成。  
> **AT32F435 尚未开工**；等新硬件方案就绪后继续。

![Windows 上位机](host_tool/gui_preview.png)

## 目录

| 目录 | 内容 |
|---|---|
| `windows_player/` | Windows 浏览器阅读器：四款游戏的文本/背景/语音/BGM，双层交叉淡入淡出、擦除转场、镜头缓动、文字入场与“动画”开关（第一版，非原版 KAG 引擎） |
| `host_tool/` | **XP3 → XPK 上位机**（Tkinter GUI + CLI）：导入游戏库、打包 RGB888 `.xpk`、独立校验；包含 XTF 私有链路上位机驱动（P4 上传未完成） |
| `esp32p4-lvgl-hello/` | P4 + LVGL 9.6 + AXS15260 452×1280 显示 Hello World 工程（已实物验证显示） |
| `esp32p4-tfhost/` | P4 TF 私有通道实验：TinyUSB CDC、XTF 协议、SDMMC/SDSPI 尝试；写入未通过，路线暂停 |
| `host_tool/gui_preview.png` | 不包含游戏素材的上位机界面截图 |

## 文档入口

- [Windows 阅读器说明](windows_player/README.md)
- [XPK1 格式与上位机说明](host_tool/README.md)
- [P4 TF 实验与 XTF 协议记录](esp32p4-tfhost/README.md)
- [P4 LVGL 显示工程说明](esp32p4-lvgl-hello/README.md)

## 关于游戏数据

仓库**不包含任何游戏资源、提取数据、解密密钥、生成的 `.xpk` 或含游戏画面的截图**。
要重新生成本地数据，需要自己合法获得游戏文件，然后按对应工程的 README 在本机解密、导入并打包。
`.gitignore` 已忽略 work/、dist/、tools/ 和游戏目录，避免误提交。

## 当前关键结论

- Windows 端 XPK 打包/校验经验证：四款游戏的 P4 横屏 1280×452、RGB888、保留纵横比的本地样例包均已通过 `xpk_reader.py --verify`；样例包约 3GB，不随仓库提交。
- `.xpk` 是未加密单文件，固定头部 + 分区目录 + 逐句文本/动画索引 + 资源表 + 原始图片/音频数据；图片按比例缩小不拉伸，16:9 约 804×452，余下长条留给 UI/文本。
- P4 私有通道不是 USB Mass Storage：TinyUSB CDC-ACM + `XT` 帧协议；上位机 `p4link.py` 是用户态“私有驱动”。握手/列举/读取已验证；**TF 写入失败是未解决问题**。
- 下一步是 AT32F435 + 320×240 的硬件/显示/存储方案；Windows 工具保留。
