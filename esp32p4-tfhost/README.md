# ESP32-P4 TF 私有通道（实验，已暂停）

独立 P4 固件工程：尝试把 microSD 卡挂载到 `/sdcard`，通过**原生 USB-OTG CDC** 提供 XTF 私有协议，让 Windows 上位机经一个非 U 盘的串口通道上传/读取 `.xpk`。

> **最终状态（2026-12-28）**：P4 路线暂停，当前主攻 AT32F435。  
> 已实现并验证：挂载、读目录、TinyUSB CDC 枚举、XTF 握手、HELLO、LIST、读取。  
> **未实现成功**：TF 卡写入。换了两张卡，SDMMC / SDSPI、不同频率和驱动/缓冲参数都没有让上传稳定通过；这不是可用的上传功能。本工程代码仅作为失败排查记录保留。
>
> 这是独立工程，原来的 `esp32p4-lvgl-hello` 显示工程未改动。烧录本固件后屏幕不跑 Hello World，日志仍在 COM6；原生 CDC 上电后为 COM7（VID `303A`，PID `4001`）。

## 硬件

ESP32-P4NRW32 rev3.2 / 16MB Flash / 32MB PSRAM；AIBox 板载 microSD 走 SDMMC slot 1 / 4-bit（也可用同一组线走 SDSPI）：

| 信号 | GPIO | SDSPI 角色 |
|---|---:|---|
| CLK | 43 | SCLK |
| CMD | 44 | MOSI |
| D0 | 39 | MISO |
| D1 | 40 | 未用（板载上拉） |
| D2 | 41 | 未用（板载上拉） |
| D3 | 42 | CS |

源：`ESP32P4-DevBoard_Schematic_2026-07-14.pdf` 第 1 页；没有接卡检测 / 写保护。VDD 直连 +3.3V，没有软件可控的卡电源开关。

## 构建 / 烧录

```powershell
. D:\ProgramFiles\Espressif\idf.ps1
cd esp32p4-tfhost
idf.py set-target esp32p4
idf.py build
idf.py -p COM6 flash
```

首次配置会拉取 `espressif/esp_tinyusb`。**烧录后给板子彻底断电几秒再上电**；MCU 软复位后 SDMMC 曾出现重新初始化 `0x107` 超时，需要冷上电。上电后 Windows 会多出一个“USB 串行设备”COM 口（本机 COM7）；原来的 COM6 是诊断日志，**不要用串口终端打开 COM6**，会触发 `CHIP_USB_UART_RESET`。

## 最终固件状态

- 传输：TinyUSB 2.x CDC-ACM（HS）。
- TF：当前源码走 **SDSPI 20MHz**；曾试 SDMMC slot1 40/20MHz 和 SDSPI 20/10/5/2/1MHz。
- 驱动/缓冲尝试：`CONFIG_FATFS_USE_DYN_BUFFERS=y`、`ff_memalloc()` 对齐内部 DMA RAM、`GPIO_DRIVE_CAP_1`、把上传数据搬到 64B 对齐缓冲、512B 整数倍写入。
- 读路径：卡挂载、FAT 目录列举、`HELLO` 卡信息（`SD64G` / `SN64G`，1-bit 20MHz 等）正常。
- **写路径未通过**：多数情况下 `OPEN_WRITE` 或 `write()` 返回 EIO（errno 5）；1MHz 的一次测试里 `WRITE_DATA`、`CLOSE_WRITE` 返回成功，但随后 `STAT` 报文件不存在、`LIST` 内容异常，说明写入/元数据并不可靠。
- 尚未最终确定根因是板子的 SD 写信号/供电，还是驱动/文件系统状态；不能把已验证的 P4 上传链路当作完成。

## XTF 协议（版本 1）

传输层：TinyUSB CDC-ACM，小端帧。与 Windows 端 `host_tool/p4link.py` 对应。

```
Header 8 bytes:
  0..1  'X' 'T'
  2     version = 1
  3     command / response type
  4..5  sequence (u16 LE)
  6..7  payload length (u16 LE, max 32768)
  8..   payload
```

响应 `type = command | 0x80`；失败是 `0x7F`，payload 是 `int32 status`。单连接同步请求/响应，`seq` 校验。

| 命令 | type | 请求 payload | 成功响应 |
|---|---:|---|---|
| PING | `0x01` | 空 | u32 协议版本 |
| HELLO | `0x02` | 空 | 64B：magic `P4TF0001`、挂载、总/空字节、卡名、频率、总线宽度 |
| STAT | `0x03` | 相对路径 UTF-8 | `<QII>`：size、is_dir、reserved |
| LIST | `0x04` | 空（列 `/sdcard` 根目录） | `<I count>` + 每项 `B type + 3B pad + I size + H name_len + H pad + name` |
| OPEN_READ | `0x10` | 相对路径 | u64 文件大小 |
| READ | `0x11` | `<QI>` offset, wanted | 原始文件字节（≤32768） |
| CLOSE_READ | `0x12` | 空 | 空 |
| OPEN_WRITE | `0x20` | `<QI>` total_size, name_len + 文件名 | 空；创建/截断 `/sdcard/<name>` |
| WRITE_DATA | `0x21` | `<Q>` offset + 数据（≤32760） | u64 目前已写入最大值 |
| CLOSE_WRITE | `0x22` | 空 | 空；只检查写入字节数 == total_size |
| SELFTEST | `0x30` | 空 | ASCII 文本：raw SDMMC 读写和 VFS 写诊断 |
| FORMAT_CARD | `0x31` | 空 | 空；调用 `esp_vfs_fat_sdcard_format_cfg(... 4096)`（破坏性，用户授权过） |
| SET_CLK | `0x32` | u32 kHz | 实际设置后的频率（用于运行时扫速） |

路径只接受 `/sdcard` 下的相对文件名，不允许 `/`、`\`、`:`、`..`。私有协议不做加密/认证；它只是不暴露标准磁盘接口，必须由本上位机协议客户端访问。

## 排障记录（未解决）

- 第一次 mount 错误 13 曾以为是“未格式化”；但成功那轮完整日志**没有 `Formatting card`**，说明 `format_if_mount_failed=true` 实际没触发过格式化，卡本来就有 FAT 卷。之后显式格式命令也曾短暂返回失败/超时，不能把“格式化成功”当作已验证结论。
- 曾尝试把 EIO 归因于 FatFs 缓冲对齐（IDF 5.5.6 缺少上游 `CONFIG_FATFS_ALLOC_PREFER_ALIGNED_WORK_BUFFERS`），加了本机 `ffsystem.c` 补丁并开动态缓冲；问题仍在，所以这个假设**没有被证明是根因**。当前补丁把 FatFs 工作窗口优先放到内部 DMA RAM；同样未验证能修上传。
- 2 张卡（`SD64G`、`SN64G`）都出现写失败，基本排除单张卡的问题。
- 1MHz 初始上传曾通过 WRITE_DATA/CLOSE_WRITE，但文件不存在/目录乱码；不能算成功。
- 软复位后卡重新初始化可能超时，必须断电；这与上传失败是两个现象。
- P4 路线在此停止，后续转向 AT32F435 硬件与方案。

原始 FatFs 分配器在 `patches/ffsystem.c.orig`；本机应用过的改动见 `patches/fatfs_aligned_alloc.patch`。

## 文件

- `main/main.c` — SD 引脚/挂载/目录列举/读基准；当前使用 SDSPI 20MHz + `GPIO_DRIVE_CAP_1`
- `main/tf_bridge.c/.h` — TinyUSB CDC、XTF 帧解析、读/写诊断命令
- `main/idf_component.yml` — esp_tinyusb 依赖
- `sdkconfig.defaults` — 16MB Flash、PSRAM、USB-Serial/JTAG 控制台、CDC、FatFs 动态缓冲
- `patches/` — IDF FatFs 分配器补丁与原始备份（供排查/回退）
