# XP3 阅读器（Windows · 基础动画试玩）

给四款 KiriKiriZ 游戏用的本地试玩：在静态阅读的基础上，**已经接入第一版画面转场和入场动效**。
其中三款使用 Hxv4，ATRI 使用旧式 `hnfn`/CxEncryption 保护。

> 要把游戏转成 P4 用的 `.xpk` 单文件：见 [host_tool/README.md](../host_tool/README.md)。

目前接入：

- 将花朵献与你 -Kinsenka-
- GINKA
- Valkyrie Tune
- ATRI -My Dear Moments-

## 运行

```powershell
python windows_player/serve.py
```

或者双击 `start_player.cmd`。它只监听 `127.0.0.1`，并打开默认浏览器。

地址可以带 `?game=` 参数直接打开某个游戏：

- `http://127.0.0.1:8765/?game=kinsenka`
- `http://127.0.0.1:8765/?game=ginka`
- `http://127.0.0.1:8765/?game=valktune`
- `http://127.0.0.1:8765/?game=atri`

不带参数默认是 Kinsenka。也可以直接在右上角的游戏下拉框切换。

## 预览

为避免分发游戏素材，含游戏画面的截图不随仓库提交（仅本地保留）。上位机界面预览见 `../host_tool/gui_preview.png`。

## 操作

- 点击画面、空格、回车、方向键右：下一句
- 方向键左：上一句
- `A` 或右上角“自动”：按语音结束时间自动继续
- 右上角游戏下拉框：切换游戏
- 右上角“幕”下拉框：跳到任意一幕（GINKA / ATRI 的分支会单独列出）
- 语言按钮：简体中文 / 日本語 / English / 繁體中文 / 한국어（按游戏可用的语言显示）
- `M` 或右上角“动画”：开关转场、镜头缓动和文字入场动效

进度（幕、句、语言、自动、动画开关）按游戏记在浏览器 localStorage 里。

## 动画范围（第一版）

- 从 KAG 运行时 `lines` 的文本行里提取原始 `trans`，四款游戏共 **7,694 个画面变化**带有原始转场时长；时序无法可靠对齐的章节使用默认值。
- `crossfade` 用双图层交叉淡入淡出；`universal` 规则目前近似为四方向 `clip-path` 擦除（原始 wipe 形状未逐一复现）。没有有效转场数据的换图用 320ms 淡入。
- 新图片显示时叠加 12 秒的轻微镜头推进（`scale 1.0 → 1.032`，演示效果，不是游戏数据里的动作）。
- 文本和说话人入场有 150–180ms 的淡入上移。
- 目前仍然按文本逐句推进：只在换图/换句时触发动画，不执行原版 KAG 的逐条动作。

可以直接打开一个停在擦除前一句的演示链接：`http://127.0.0.1:8765/?game=kinsenka&scene=scn01_01&line=57&autostart=1`，进入后按一次「继续」/空格即可看到 500ms 擦除转场。

## 已验证数据

| 游戏 | 阅读单元 | 文本句数 | 可播语音行 | 语言 |
|---|---:|---:|---:|---|
| Kinsenka | 52 | 27,658 | 8,047 | 简中 / 日 / 英 |
| GINKA | 77 | 15,441 | 5,689 | 简中 / 日 / 英 / 繁中 |
| Valkyrie Tune | 34 | 9,132 | 3,347 | 简中 / 日 / 英 / 繁中 / 韩 |
| ATRI | 44 | 12,167 | 4,752 | 简中 / 日 / 英 / 繁中 |

已用 headless Edge 对四款游戏逐一实测：开始页、游戏切换参数、选幕、语言切换、语音和 BGM 同时播放、图片加载、关闭动画开关；另外验证了 500ms 擦除转场、双图层状态和文字入场；控制台无异常。

## 覆盖范围与限制

- 静态画面：普通背景（`bg` / `bg2`）和事件 CG（非遮罩 `ev*`），取当前 PSB 环境快照里最高层的可用画面。
- 文本、语音、BGM 从 PSB 的 `texts` 结构里取；BGM 状态也按句快照更新。
- **未实现**：人物立绘合成、TLG 解码（会缺立绘/部分图片）、原版逐层的动作/表情/遮罩动画、完整 KAG 时间线、选项分支、游戏存档、视频、SE。
- GINKA 的选项分支按独立阅读单元平铺在选幕列表里，不会自动执行选项逻辑；`pro_*` 短篇单独归入“短篇 / 体验版”分组。
- GINKA 有 3 个未匹配到文件的画面名（`ci004bl` / `ci030al` / `ci031al`），少量句子可能缺画面；Valkyrie Tune 有 5 个语音名未匹配到文件。
- ATRI 有 1 个语音引用（`ATR_b203_045`）未找到文件，以及少量未解析的画面名；ATRI 的选项分支同样平铺为独立阅读单元。

## 数据流程

1. 用 `tools/xp3hxv4` 从本机 EXE 静态恢复 Hxv4 参数（本机结果在 `work/keyparams_*.json`）。
2. 用 `tools/xp3hxv4/xp3hxv4.py decrypt` 解开 XP3：
   - Kinsenka -> `work/extracted/`
   - GINKA -> `work/extracted_ginka/`
   - Valkyrie Tune -> `work/extracted_valktune/`
3. ATRI 的 `hnfn`/CxEncryption 旧式 XP3 用 GARbro-Mod 的 `GARbro.Console.exe -x <archive>` 解包到 `work/extracted_atri/`。解包前需对 `GARbro.Console.exe.config` 启用 `loadFromRemoteSources`（已在本机设置）。
4. `python windows_player/build_library.py` 解析各游戏所有剧本 PSB（Hxv4 用 Hxv4-format PSB，ATRI 用旧式 6 字段文本布局），并把运行时 `lines` 里的 `trans` 时长映射成每句的 `anim`，生成：
   - `games/<game>/story.json`
   - `games/<game>/scenes/<unit>.json`
   - `games.json`
5. `python windows_player/serve.py` 提供服务；`/assets/<game>/<相对路径>` 映射到各自的 `work/extracted*` 目录。

密钥、Key Params 和解出来的商业素材只在本机个人测试使用，不要随固件或公开仓库分发。

## 说明

这个原型展示了“带基础动效的播放”的可行性：剧本来自 PSB 编译数据。Hxv4 游戏的图片/音频按文件名哈希映射回已解密的文件，ATRI 则直接用 GARbro 解包得到的真实文件名。将来做 P4 版本时，可以把 `games/<game>/story.json + scenes/*.json + 所需背景/音频` 转成 SD 卡上的小包，P4 负责显示文本、背景、基础转场和播放音频。
