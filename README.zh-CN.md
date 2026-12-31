# ZZZ HDR Overlay v3.0.0 (Win10 / Win11 Zero-Injection Real-Time scRGB HDR)

[English](README.md) | **简体中文**

一个专为 **Windows 10 / Windows 11** 设计的轻量级、**零进程注入**实时 SDR → HDR10 / scRGB 转换覆盖层，默认针对《绝区零》（国服 / 国际服 / 日服）全屏无边框窗口自动激活。

在 **Windows 10** 环境下，NVIDIA 官方 RTX HDR 与 Windows Auto HDR 均因 WDDM 3.1 系统限制无法启用；而传统注入式方案（如 Special K / ReShade / RenoDX）需要向游戏进程注入 DLL，存在反作弊风险。本项目仅使用微软官方的 **Windows Graphics Capture (WGC) + Direct3D 11 + DirectComposition**，全程不触碰游戏进程，输出真 16-bit FP16 scRGB 线性 HDR 信号。

---

## 核心特性

- **零进程注入，反作弊安全**：不注入任何 DLL、不修改游戏文件、不调用 `OpenProcess`，仅读取前台窗口标题与窗口区域，并将单窗口捕获句柄交给系统 DWM。
- **全链路 16-bit FP16 scRGB 无损管线**：WGC 4 缓冲单窗口 FP16 捕获 → 实时 HLSL 感知反向色调映射 → DirectComposition 3 缓冲 FP16 scRGB 穿透覆盖层。
- **鼠标与光标 100% 原生穿透**：通过 `WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP` 与 `IsCursorCaptureEnabled(false)` 实现系统级穿透，游戏内 3D 视角隐藏鼠标、菜单光标与输入响应完全正常。
- **低抢占独立渲染线程**：渲染线程与 Win32 消息/热键/文件 I/O 线程解耦，开启 `ID3D10Multithread` 保护、Hold-Prev 防纹理读写竞争、温和 `SetGPUThreadPriority(1)`（在 WDDM 2.7 下绝不暴力抢占游戏 D3D12 渲染队列）、Alt-Tab 闲置自动休眠 WGC 与无阻塞 `Present(0, 0)`。
- **低开销 60 Hz 自适应多 Pass GPU 字幕分析架构**：内置独立的分辨率无关 `320×180` 4-Pass GPU 分析管线（跨界重叠分块特征 → 水平单侧取优文本行支持 → 精准分区纵向暗留白与宽幅 ~250px 纯黑过场验真 → 置信度加权包络扩张），按自适应 60 Hz 节拍更新空间包络（高刷屏降低约 80% 渲染目标切换开销），同时全分辨率着色器每帧全速做像素级笔画抠字。整句正文、说话人名与粗体多行黑屏过场均达 **100% 均匀无渐变**，同时严格隔离对话框边框、纯黑底框（`0.000 nits`）与 3D 人物（`0%` 误触）；支持 MiniLED 纯黑框控光补偿与 `Ctrl + Alt + M` 实时掩码预览。
- **实时分屏对比与热键微调**：所有参数支持游戏内实时调节并自动保存到同目录 `config.ini`。

---

## 使用前提

1. **操作系统**：Windows 10 2004（Build 19041）及以上，或 Windows 11（64 位）。
2. **显示设置**：已连接支持 HDR 的显示器，并在 Windows 显示设置中开启 **使用 HDR**（快捷键 `Win + Alt + B`）。
3. **游戏显示模式**：游戏内画面设置必须为 **无边框窗口（全屏无边框）**，分辨率与主显示器一致（独占全屏下覆盖层无法置顶）。

---

## 快速开始

### 方式一：直接运行预编译程序（Releases）
1. 下载 `ZZZ_HDR_Overlay.exe` 与 `run.bat`（可选复制 `config.example.ini` 并重命名为 `config.ini`）。
2. 双击 `run.bat` 启动，将控制台窗口放在副屏或最小化。
3. 切回《绝区零》全屏无边框窗口，覆盖层自动激活；切回桌面自动隐藏。

### 方式二：从源码编译
需要安装 **Visual Studio 2022（或 Build Tools）** 并勾选 **使用 C++ 的桌面开发** + **Windows 10/11 SDK**。

直接运行：
```bat
build.bat
```
即可在当前目录生成零外部依赖的 `ZZZ_HDR_Overlay.exe`。

---

## 游戏内快捷键（实时生效并自动保存）

| 快捷键 | 功能说明 |
| :--- | :--- |
| `Ctrl + Alt + S` | **分屏对比模式**（左半边原画 / 右半边真 HDR） |
| `Ctrl + Alt + H` | 一键开关 HDR 覆盖层 |
| `Ctrl + Alt + P` | 循环切换 4 套内置预设 |
| `Ctrl + Alt + ↑ / ↓` | 峰值亮度 `±100 nits`（范围 `300 ~ 1400`） |
| `Ctrl + Alt + ← / →` | 纸白亮度 `±20 nits`（范围 `100 ~ 380`） |
| `Ctrl + Alt + [ / ]` | 色彩饱和度 `±5%`（范围 `70% ~ 145%`） |
| `Ctrl + Alt + 1 / 2` | Gamma 对比度 `±0.02`（范围 `1.90 ~ 2.50`） |
| `Ctrl + Alt + 3 / 4` | 高光滚降 `rolloff_p` `±0.10`（范围 `1.20 ~ 3.80`） |
| `Ctrl + Alt + 5 / 6` | 边缘保护去色带 `deband` `±0.10`（范围 `0.00 ~ 1.00`） |
| `Ctrl + Alt + 7 / 8` | 彩光特效权重 `color_boost` `±0.05`（范围 `0.00 ~ 0.80`） |
| `Ctrl + Alt + 9 / 0` | 字幕/对话框文字精准提亮 `subtitle_boost` `±0.05`（范围 `0.00 ~ 1.00`，含纯黑框 MiniLED 控光补偿） |
| `Ctrl + Alt + M` | 开关实时字幕识别掩码预览（青色高亮当前识别到的文字笔画） |
| `Ctrl + Alt + V` | 切换呈现同步模式（`0`: 无阻塞直推 [默认] / `1`: 刷新率同步） |
| `Ctrl + Alt + F` | 开关帧率与四段延迟拆分统计（`wait / draw / pres / close`） |
| `Ctrl + Alt + R` | 恢复当前预设默认值 |
| `Ctrl + Alt + Q` | 安全退出并清理覆盖层 |

---

## 参数说明与默认预设

内置预设 1（`均衡二次元默认`）默认配置如下（对应 [config.example.ini](config.example.ini)）：

```ini
preset=0
peak_nits=500.0
paper_white=300.0
rolloff_p=3.800
gamma=2.200
saturation=1.200
deband=0.500
color_boost=0.000
subtitle_boost=0.500
sync=0
```

- **`peak_nits`**：HDR 输出软滚降峰值上限，请根据显示器实际峰值亮度与个人观感设置。
- **`paper_white`**：画面主体漫反射与 UI 基准亮度。
- **`rolloff_p`**：高光扩展指数。调高可压住大面积白墙/UI 不过曝，将峰值集中在极亮高光点；调低则亮部过渡更平缓透亮。
- **`gamma`**：纯幂律暗部解码曲线（修正 Windows HDR 下 SDR 暗部发灰）。
- **`subtitle_boost`**：精准识别暗色对话框、黑屏过场字幕与底栏描边字幕中的文字笔画（纯黑底保持 `0.000 nits`，不提灰暗场景），既提亮低亮过场字幕，又在纯黑对话框中自动调用显示器 EDID 硬件峰值余量以抵消 MiniLED 局部控光对稀疏白字的压暗。可随时按 `Ctrl + Alt + M` 预览识别掩码。
- **`deband`**：四邻域边缘保护微去色带，`0.00` 时着色器直接跳过采样以保留最锐利细节并降低显存带宽占用。
- **`color_boost`**：混合最大单通道驱动高光扩展，调高可增强高饱和纯色特效（冰/雷/火/以太）的 HDR 亮度爆发。

---

## 更新日志

### v3.0.0
- **底层重构字幕与过场文字识别（`SubtitleAnalyzer`）**：废弃旧版全局暗部拉升（`shadow_lift`），重构为独立分辨率无关的 `320×180` 四阶段 GPU 区域分析管线 + 全分辨率单次查表字体笔画提亮（`subtitle_boost`，自动兼容旧版 `config.ini` 中的 `shadow_lift`）。
- **100% 均匀不缺字、人物与边框零误触**：跨界重叠分块采样消除单横笔画漏检；水平/纵向单侧取优消除句首与人名标签渐变；宽幅 ~250 px 纯黑留白行校验解决粗体多行过场文字不均匀问题；精准作用域与本地暗底验真确保 3D 人物、对话框边框与纯黑底框严格 `0%` 误触。
- **MiniLED 纯黑框控光补偿与实时掩码预览**：仅对纯黑对话框/过场中识别到的字体笔画调用显示器 EDID 硬件峰值余量，新增 `Ctrl + Alt + M` 青色实时掩码预览。
- **60 Hz 自适应分析与防抢占零卡顿调度**：高刷屏下按自适应 60 Hz 刷新区域包络（降低约 80% 渲染目标切换）并加入 3D 场景提前短路；GPU 线程优先级由 `7` 降至温和的 `1` 避免在 Win10 WDDM 2.7 下抢占游戏 D3D12 队列；切回桌面超过 3 秒自动休眠 WGC；`Ctrl + Alt + F` 升级为非阻塞 2 秒汇总并新增内核级 `sysDt` 归因。
- **默认英文双语文档**：`README.md` 改为默认英文主页并提供顶部一键切换至 `README.zh-CN.md`；默认预设 1 更新为 `deband=0.500`、`subtitle_boost=0.500`。

---

## 免责声明

本项目仅作为外部桌面窗口视觉后处理工具，完全基于 Windows 公开图形与捕获 API 实现，不修改任何游戏程序或内存。请遵守对应游戏的服务条款，按个人需求自行评估使用。

## License

MIT License — 详见 [LICENSE](LICENSE)。
