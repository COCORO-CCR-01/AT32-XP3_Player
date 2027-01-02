# XP3 → XPK 上位机（Windows）

把已经导入的四款游戏转换成 **一个未加密、带固定索引、MCU 可直接按偏移读取的 `.xpk` 单文件**。
目标屏按 **P4 横屏 1280×452、RGB888、画面保持纵横比** 设计；AT32F435 / 320×240 暂缓。

> **当前状态（2027-01-02）**：XPK 生成/校验已完成并验证。P4 的 XTF 私有通道现在**握手、列举、读取、写入均已通过**：升级 IDF v6.1.1 + 软件 CMD12/驱动强度修复 + 512B 单块写，4KB、8MiB 上传及回读 SHA-256 已验证。  
> 已知限制：上传约 **0.16 MiB/s**（完整 1.1GB `.xpk` 未实传）；烧录后软复位仍需断电上电。细节见 [esp32p4-tfhost/README.md](../esp32p4-tfhost/README.md)。

![上位机界面](gui_preview.png)

## 使用

双击 `start_xpk_tool.cmd` 打开上位机：

1. **导入游戏**：从已识别的游戏库下拉框选择（Kinsenka / GINKA / Valkyrie Tune / ATRI）。
2. **画面与输出设置**：默认 P4 横屏 1280×452、RGB888、保留纵横比；16:9 画面会等比缩成约 **804×452**，右侧余下的 **476×452** 长条区域留给固件显示文本/UI。
3. 选择输出 `.xpk` 路径，点击 **开始转换**。
4. 生成后点 **上传到 P4**：经 P4 的私有 CDC 通道把 `.xpk` 写入 TF 卡根目录（当前固件约 0.16MiB/s，请耐心等待）。

转换在后台线程运行，界面不会卡住；进度条和状态栏会显示当前阶段。完成后的日志会列出文件大小、图片数、音频数、章/幕/句数量和语言数。

### 命令行

```powershell
# 使用带 Pillow 的 Python；本机可直接用下面这个捆绑 Python
$py = 'C:\Users\Atri\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe'

# 查看导入的游戏库
& $py host_tool\xpk_builder.py --list

# P4 横屏：最大框 1280×452，RGB888
& $py host_tool\xpk_builder.py --game kinsenka `
  --out dist\kinsenka_p4_rgb888_1280x452.xpk

# 只做结构校验 / 查看摘要
& $py host_tool\xpk_reader.py dist\kinsenka_p4_rgb888_1280x452.xpk --verify

# 把某个图片资源从 XPK 抽回 PNG 查看
& $py host_tool\xpk_reader.py dist\kinsenka_p4_rgb888_1280x452.xpk --extract-image 1 work\preview.png
```

可选参数：`--pixel-format rgb565`（更小，仅用于非 P4 面板或对比测试）、`--no-audio`（调试）、`--width/--height`（其他框大小）。**P4 目标默认且推荐 RGB888。**

## 上传到 P4（XTF 私有链路）

上位机点 **上传到 P4** 后，会用 `host_tool/p4link.py` 里的 `XTF` 帧协议把 `.xpk` 写入 `/sdcard/<同名文件>`。它不是 U 盘：ESP32-P4 只暴露一个 TinyUSB CDC-ACM 串口，不挂载 FAT 到 Windows，资源管理器不会出现盘符；普通串口终端打开端口也拿不到文件，必须使用本上位机的协议层。

> **已验证**：XTF 握手、HELLO、LIST、读取和写入；P4 端写入目前使用 512B 单块 CMD24，规避了多块写仍会卡住的问题。8MiB 上传后回读的 SHA-256 与本地一致。

严格说，这是**用户态私有驱动**（`p4link.py`），不是 Windows 内核驱动。要阻止其他程序任意访问，可把它当作“只对自己的协议客户端开放”；它不是加密认证。TF 卡本身仍是普通 FAT 卡（可从 P4 格式化/读写）。

P4 上两个 USB 串口的区分：

| 端口 | 用途 |
|---|---|
| 原来的 USB-Serial/JTAG（本机 COM6） | 启动/诊断日志；打开它可能触发 `CHIP_USB_UART_RESET` |
| 原生 USB-OTG（本机上电后为 COM7，VID `303A`，PID `4001`） | XTF 私有传输通道，只用于本上位机协议 |

命令行：

```powershell
# 查看串口（pyserial 已放在 host_tool/vendor，可用带 Pillow 的捆绑 Python）
python host_tool\p4link.py ports

# 不需要 --port 时会自动找 VID 303A / PID 4001 并做 XTF 握手
python host_tool\p4link.py --port COM7 hello
python host_tool\p4link.py list
python host_tool\p4link.py upload dist\kinsenka_p4_rgb888_1280x452.xpk
python host_tool\p4link.py download kinsenka_p4_rgb888_1280x452.xpk work\check.xpk
```

固件源码和协议细节见 [esp32p4-tfhost/README.md](../esp32p4-tfhost/README.md)。

### 当前硬件实测注意

- 现在运行的是 **ESP-IDF v6.1.1 + SDMMC slot1 4-bit 20MHz**；卡名 `SN64G`。
- 已验证：100B、4KB、**8MiB** 上传；8MiB 下载回读 SHA-256 一致。64GB 卡显式格式化成功（约 92s）。
- 上传速度 **约 0.16 MiB/s**；这是 512B 单块写的代价，完整 `.xpk` 还没实传。40MHz 运行时提频会失败，已保持 20MHz。
- 这块 P4 开发板在**刚烧录后的 MCU 软复位**下仍可能需要断电上电，SDMMC 才能重新初始化。PMIC 软重启未验证。
- 调试时不要同时用串口终端打开 COM6：打开后可能触发 `CHIP_USB_UART_RESET`。只开 COM7（XTF 端口）。

## 已导入的数据来源

上位机不重新破解游戏，它读取前面步骤已经解密的：

- 游戏库：`windows_player/games.json`
- 阅读/剧本 JSON：`windows_player/games/<game>/`
- 原资源：`work/extracted*`

因此“导入游戏”目前等于选择这四款已导入游戏库中的一项。要新增游戏，先用现有工具解包并让 `windows_player/build_library.py` 收录。

## `.xpk` 格式（XPK1）

扩展名 `.xpk`，全小端。固定头部 + 7 个分区目录 + 固定记录表 + 数据段；所有分区起点和每个资源负载都 **16 字节对齐**。

| 分区 | 内容 |
|---|---|
| `META` | 标题、品牌、显示标题、语言表、目标最大框、计数、flags |
| `CHAP` | `{u32 id, u32 label_off} ×n`，8 字节 |
| `SCEN` | `{u32 id_off, u32 title_off[5], first_line, line_count, chapter, flags, reserved}`，40 字节 |
| `LINE` | 每句 64 字节：5 个语言文本偏移、5 个说话人偏移、图片/BGM/语音资源 id、动画 kind/ms/方向 |
| `TEXT` | UTF-8、NUL 结尾字符串池；偏移 0 固定为空串 |
| `ASET` | 资源表，每条 40 字节；**资源 id 从 1 开始，0 表示无** |
| `DATA` | 图片和音频的原始负载；偏移是相对文件开头的绝对偏移 |

头部 64 字节定义在 `xpk_format.py` 的 `HEADER`，C 固件可直接用 `xpk_format.h`；结构体大小有 `_Static_assert`。

### 图片

- P4 默认：**raw RGB888**，按 R、G、B 字节顺序连续存储，无行填充；尺寸为 `width × height`，负载大小必须等于 `width*height*3`。
- 保留源图纵横比，等比缩到 `max_image_width × max_image_height` 框内；不拉伸。
- 1280×452 下，16:9 图片通常为 **804×452**；具体尺寸记录在每条 `ASSET` 中。
- 带透明通道的源图先叠到黑色背景上；使用 LANCZOS 缩放。
- 可选 `RGB565LE`（codec=0，`width*height*2` 字节）只用于后续小屏目标或测试。

### 音频

- 原始 **Ogg Vorbis / Ogg Opus** 字节直接复制，不重编码；`ASSET.codec` 标明编码，`sample_rate/channels/duration_ms` 为解析到的元数据。
- P4 固件需要带相应的 Ogg/Opus 解码库。AT32 不在这版范围。

### 动画字段

- `anim_kind`: `0=none`、`1=fade`、`2=wipe`。
- `anim_ms`: 原始转场时长（毫秒；未带转场数据时由上位机补 320ms 淡入）。
- `anim_dir`: wipe 的四个方向之一（0..3），由原始 `rule` 字符串哈希取模，和阅读器保持一致。
- 逐条详细的源转场来自 `windows_player/games/*/scenes/*.json` 的 `anim` 字段。

## 设计取舍

- **单文件**：一个 `.xpk` 内含文本、图片、语音、BGM，不用再带外部资源或解压目录。
- **未加密**：这是给本机 MCU 读的中间包，不做再加密；需要时可对 TF/SD 做物理保护。
- **RGB888 不省**：P4 这块屏的参考工程已验证 RGB565 会颜色异常，所以默认直接存 RGB888，省掉运行时转色/色偏风险。
- **包体大**：RGB888 + 原始音频会比压缩资源包大。AT32F435 方案暂缓，所以目前以 P4 的 32MB PSRAM + TF 卡为前提取舍。
- 未做文件级校验和/签名；`xpk_reader --verify` 校验索引、偏移、尺寸、文本偏移、节区/资源边界与行引用一致性。

## 已生成并校验的 P4 包

四个游戏已经全部从现有已解密游戏库转换到 `dist/`，目标都是 **1280×452 / RGB888 / 保留纵横比 / 含语音+BGM**。每个包是单文件，最大约 1.13GB，FAT32 的 4GB 单文件限制也放得下：

| 游戏 | 文件大小 | 图片 | 音频 | 幕 / 句 | 语言 |
|---|---:|---:|---:|---|---:|
| Kinsenka | 1,082.4 MiB | 488 | 8,087 | 52 / 27,658 | 3 |
| GINKA | 669.7 MiB | 409 | 5,640 | 77 / 15,441 | 4 |
| Valkyrie Tune | 595.2 MiB | 330 | 3,373 | 34 / 9,132 | 5 |
| ATRI | 629.8 MiB | 330 | 4,787 | 44 / 12,167 | 4 |

四个包均已通过 `xpk_reader.py --verify`（分区边界、16 字节对齐、固定表尺寸、逐句文本偏移、图片尺寸/字节数、资源引用、动画枚举）；各游戏的 16:9 图片均缩放到 804×452 左右。ATRI 音频为 Vorbis BGM + Opus 语音，其余三款为 Vorbis。校验日志在 `work/verify_<game>_xpk.log`。

> 这些本地生成包约 3GB，且含游戏素材；**没有提交到 GitHub 仓库**。仓库只包含源码、文档和工具截图。

## 文件

- `xpk_format.py` — XPK1 常量、结构体定义（写入端真源）
- `xpk_format.h` — 给 P4 固件的 C 结构体
- `xpk_builder.py` — 转换核心 + CLI
- `xpk_reader.py` — 独立读取/校验/图片抽检
- `xpk_gui.py` — Windows Tkinter 上位机
- `p4link.py` — XTF 私有链路的上位机驱动 + CLI（上传/下载/列出/卡信息）
- `vendor/serial/` — 随上位机附带的 pyserial 3.5，方便捆绑 Python 直接使用
- `start_xpk_tool.cmd` — 启动器（缺 Pillow 时自动用本机捆绑 Python）
