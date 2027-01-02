# ESP32-P4 TF 私有通道（v6.1.1，写入已打通）

独立 P4 固件工程：把 AIBox 板载 microSD 挂到 `/sdcard`，通过**原生 USB-OTG CDC** 提供 XTF 私有协议。上位机 `host_tool/p4link.py` 可以把 `.xpk` 等文件经私有通道写入 TF 卡，不把它挂载成 U 盘。

> **2027-01-02 状态：P4 写入已恢复可用（但慢）。**
> - 运行在 **ESP-IDF v6.1.1**（`D:\esp\v6.1.1\esp-idf`）上，旧的 `D:\ProgramFiles\Espressif\esp-idf` 5.5.6 未改。
> - SDMMC slot 1 / 4-bit / **20MHz**，`GPIO_DRIVE_CAP_1` on D0–D3 + CMD，软件 CMD12 补丁，上传按 512B 单块 CMD24 写入。
> - 已实测：100B、4KB、**8MiB** 上传成功；8MiB 下载回读 **SHA-256 与本地完全一致**；64GB 卡显式格式化成功（约 92s）。
> - 速度 **约 0.16 MiB/s**（单块写慢；1GB xpk 约需 1.5–2 小时）。完整游戏 xpk 尚未在 P4 上实测。
> - 40MHz 运行时提频会失败（已切回 20MHz）。烧录后的 MCU 软复位仍可能让卡初始化超时，需要**彻底断电上电**；PMIC 软重启未验证。

## 找到并验证的修复

关键是 ESP-IDF issue **#19361**（P4 v3.2 SDMMC 写失败）：

1. **控制器自动 CMD12 与 CMD18/CMD25 数据尾部重叠**会导致卡停在 `rcv`，之后所有读写超时（即之前看到的 `0x107` / EIO）。上游 master 截至 2027-01 仍未把软件 CMD12 修复合入；本工程把社区验证过的 workaround 合到 v6.1.1：
   - `cmd_needs_auto_stop()` 不再对 CMD18/CMD25 使用控制器 auto-stop；
   - `sdmmc_read_sectors_dma()` / `sdmmc_write_sectors_dma()` 在数据结束后由软件发送 CMD12；
   - 补丁文件：`patches/idf_v611_sdmmc_workaround.patch`（可 `git apply` 到同版本 IDF）。
2. 在 SDMMC 初始化后把 D0–D3、CMD 的驱动强度设为 `GPIO_DRIVE_CAP_1`（板子走线振铃也是 #19361 的成因之一）。
3. 即便合了上述补丁，**多块连续写 8MiB 仍失败**；因此 `tf_bridge.c` 的 `WRITE_DATA` 把每个 32KB 上传块拆成 **512 字节单块 CMD24**，这是最终让写入稳定通过的方式（代价是 0.16MiB/s）。

## 硬件

ESP32-P4NRW32 rev3.2 / 16MB Flash / 32MB PSRAM；AIBox microSD 走 **SDMMC slot 1 / 4-bit**：

| 信号 | GPIO |
|---|---:|
| CLK | 43 |
| CMD | 44 |
| D0 | 39 |
| D1 | 40 |
| D2 | 41 |
| D3 | 42 |

来源：`ESP32P4-DevBoard_Schematic_2026-07-14.pdf` 第 1 页；无卡检测/写保护，VDD 直连 3.3V，无软件卡电源开关。

## 构建

```powershell
$env:IDF_TOOLS_PATH='D:\Espressif'
. 'D:\esp\v6.1.1\esp-idf\export.ps1'
cd esp32p4-tfhost
# 先在 IDF 上合补丁（已合则跳过）：
git -C D:\esp\v6.1.1\esp-idf apply ..\esp32p4-tfhost\patches\idf_v611_sdmmc_workaround.patch
idf.py set-target esp32p4
idf.py build
idf.py -p COM6 flash
```

- v6.1.1 自带 `CONFIG_FATFS_ALLOC_PREFER_ALIGNED_WORK_BUFFERS`/对齐缓冲区；项目 `sdkconfig.defaults` 另开 `CONFIG_FATFS_USE_DYN_BUFFERS=y`。
- 依赖 `espressif/esp_tinyusb`（TinyUSB 2.x）；首次配置会拉取。
- 补丁前原始 v6.1.1 文件在 `patches/idf_v611_*.orig`，可回退。
- **烧录后给板子彻底断电几秒再上电**：MCU 软复位后 SD 初始化仍可能超时，此问题本次未解决。上电后原生 CDC 为 COM7（VID `303A`，PID `4001`）；COM6 是诊断串口，不要用串口终端打开（会触发 `CHIP_USB_UART_RESET`）。

## 实测

- SDMMC slot1 / 4-bit / 20MHz，卡 `SN64G`。`xpk` 相关的上传/下载全走 XTF。
- 100B 上传 + 下载回读 SHA-256 一致（首次修复验证）。
- 4KB 上传成功。
- 8MiB 上传成功（约 0.16MiB/s），下载回读 SHA-256 一致。
- 64GB 卡格式化为 FAT（`FORMAT_CARD`，allocation_unit_size=4096）成功，约 92s，之后根目录为空。
- 设置 `SET_CLK=40000` 后立即 OPEN_WRITE EIO；回切 20MHz 后既有文件仍可 stat/list，未继续尝试 40MHz init。

## XTF 协议（v1）

TinyUSB CDC-ACM，小端。Header 8B：`'X' 'T'`, version=1, type, seq u16, payload_len u16（≤32768）。成功响应 `type=cmd|0x80`；失败 `0x7F` + int32 status。单连接同步请求/响应。

| 命令 | type | 请求 payload | 成功响应 |
|---|---:|---|---|
| PING | `0x01` | 空 | u32 version |
| HELLO | `0x02` | 空 | 64B：magic `P4TF0001`、挂载、总/空字节、卡名、频率、总线宽度 |
| STAT | `0x03` | 相对路径 UTF-8 | `<QII>` size, is_dir, reserved |
| LIST | `0x04` | 可选相对目录路径（空=根目录） | `<I count>` + 每项 `B type + 3B pad + I size + H name_len + H pad + name`；`stat` 失败的条目仍返回，type=0/size=0 |
| OPEN_READ | `0x10` | 相对路径 | u64 size |
| READ | `0x11` | `<QI>` offset, wanted | 原始字节（≤32768） |
| CLOSE_READ | `0x12` | 空 | 空 |
| OPEN_WRITE | `0x20` | `<QI>` total_size, name_len + name | 空；创建/截断文件 |
| WRITE_DATA | `0x21` | `<Q>` offset + data（≤32760） | u64 max written |
| CLOSE_WRITE | `0x22` | 空 | 空；要求写入字节数 == total_size |
| SELFTEST | `0x30` | 空 | ASCII 诊断文本 |
| FORMAT_CARD | `0x31` | 空 | 空；`esp_vfs_fat_sdcard_format_cfg(..., 4096)`（破坏性） |
| SET_CLK | `0x32` | u32 kHz | 设置后的真实频率 |

路径只接受 `/sdcard` 下相对文件名，禁止 `/`、`\`、`:`、`..`。协议不加密/认证；它是用户态私有驱动（`host_tool/p4link.py`），不提供 Windows 内核级隔离。

## 文件

- `main/main.c` — SDMMC slot1 引脚/挂载/目录/读基准、`GPIO_DRIVE_CAP_1`、调用桥
- `main/tf_bridge.c/.h` — TinyUSB CDC、XTF 解析、读/写（512B slices）、诊断命令
- `main/idf_component.yml` — esp_tinyusb 依赖
- `sdkconfig.defaults` — P4/Flash/PSRAM、USB console、CDC、FatFs dyn buffers
- `patches/idf_v611_sdmmc_workaround.patch` — CMD18/CMD25 软件 CMD12 补丁
- `patches/idf_v611_sdmmc_cmd.c.orig`, `patches/idf_v611_sd_trans_sdmmc.c.orig` — 原始备份

## 仍未做 / 限制

- 速度只有 0.16MiB/s，完整 1.1GB 的 `.xpk` 要很久，尚未实传。若要提速，需要继续修多块写（目前单块绕过）或做并行/协议优化。
- 烧录后软复位需手动断电。
- 未接入显示/音频/xpk 解析播放；当前只验证私有 TF 存储通道。
- 40MHz/更高速度未验证。
