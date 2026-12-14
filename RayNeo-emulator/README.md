<p align="center">
  <img src="docs/media/banner.svg" alt="rayneo-io-on-mac: a macOS viewer for a RayNeo iO full-system emulator" width="100%">
</p>

## 本地开放内核：运行雷鸟 iO 的原厂 AP 固件

这个版本新增了独立的 [BES1700 板级模型](platform/best1700-ap.repl)。在 StrixOS 1.0.4.12 上，Mac 查看器显示原厂桌面的双眼画面，包括时间、电量和待办卡片；虚拟手机能发现眼镜、完成经典蓝牙配对和加密，通过眼镜 B81D 服务完成 RNLink 注册，再建立 SPP 数据连接。文末是上游私有完整版的说明。

![StrixOS 1.0.4.12 原厂桌面，两眼并排；图像来自模拟 LCDC 的扫描输出，字体由 open-fonts.py 生成](docs/media/stock-dashboard.png)

需要 macOS 14+、Swift、Python 3、[Renode](https://github.com/renode/renode/releases)（实测 1.17.1）和解压后的 StrixOS OTA。Renode.app 可放在 `/Applications` 或 `.local/renode/`；也可用环境变量 `RENODE` 指定可执行文件。

```sh
swift run RayNeoSimulator                     # 选择含 OtaFileInfo.json 的文件夹
swift run RayNeoSimulator --firmware /path/to/OTA  # 或直接指定目录
python3 scripts/boot-ap.py /path/to/OTA        # 同一内核，无窗口运行
python3 -B Tests/test_boot_ap.py               # 包括一个无需原厂固件的 CPU → UART 测试
```

### Windows：运行 T10715-CROWN2

Windows 可以用 Renode 1.17.1 便携版运行同一内核，输出双眼画面 `frame.pgm` 和 `uart0.log`。下面从 `RayNeo-emulator` 目录运行，使用本机 D 盘上解压的 CROWN2 OTA 和已准备的 Python/LittleFS 环境：

```powershell
$local = (Resolve-Path .local).Path
$env:RENODE = Join-Path $local 'tools/renode-1.17.1-windows/renode_1.17.1-portable/renode.exe'
$env:TEMP = $env:TMP = Join-Path $local 'tmp'
& .\.local\companion-win\Scripts\python.exe -B scripts\boot-ap.py .local\T10715-CROWN2 `
    --resources --fonts .local\fonts --milliseconds 30000
```

`--resources` 把 OTA 的文件安装到模拟 NAND（新版启动会从中读取 `bt_controller.bin`），无需启动虚拟手机。批处理的结果在 `.local/runs/`，原生 Windows 的这条路径会进入固件配对界面。

要用虚拟手机进入主界面，可以在 WSL Ubuntu 中运行 Linux 版 Renode 和 RootCanal。以下也从 D 盘挂载下的 `RayNeo-emulator` 目录运行，固件、工具、日志和截图均在 `.local/`；`/dev/shm` 只用于启动时的内部连接：

```sh
export RENODE="$PWD/.local/tools/renode-1.17.1-linux/renode_1.17.1-portable/renode"
export TMPDIR=/dev/shm
.local/companion-wsl/bin/python -B scripts/boot-ap.py .local/T10715-CROWN2 \
    --resources --fonts .local/fonts --phone-python .local/companion-wsl/bin/python --milliseconds 45000
```

首次运行带手机和字体的完整启动路径（Apple Silicon，本机有 Python 3.12 和 Renode）：

```sh
sh scripts/setup-companion.sh
.local/companion/bin/python scripts/open-fonts.py /path/to/OTA .local/fonts  # 下载开源原版字体（首选）
# 离线时改用：.local/companion/bin/python scripts/mac-fonts.py /path/to/OTA .local/fonts
sh scripts/build-app.sh
open .build/RayNeoSimulator.app --args --firmware /path/to/OTA
# 同样的路径，无窗口，可检查原厂和手机两端的结果：
python3 scripts/boot-ap.py /path/to/OTA --phone-python .local/companion/bin/python --fonts .local/fonts --milliseconds 40000
```

固件按文件名从字体分区打开 18 个 TTF。首选 `open-fonts.py`：它从固定提交的 google/fonts 和 Iosevka 官方发布下载原版开源字体（Noto Sans SC/KR 即 Google 构建的思源黑体，另有 Roboto Condensed、Iosevka Term、Vazirmatn 和各文种 Noto Sans），按脚本内的 SHA-256 校验后缓存在 `.local/font-cache`；可变字体按文件名所指字重实例化为静态字体（`SourceHanSansKRVF.ttf` 保持可变），再按固件用到的字符子集化。`pixel_monospaced_latin_sub.ttf` 没有已知的开源原版，仍用 macOS Arial 替代。`mac-fonts.py` 不联网，只在本机从 macOS 字体生成替代字库，作为离线后备；替代字体的行高与原字体不同，界面位置会差几个像素。两个脚本的目标目录都须不存在；有原厂 TTF 文件时可以直接用其目录。各方式均由眼镜的 LVGL 绘字，字体文件不随本仓库分发。

命令行每次生成独立的 `.local/runs/` 子目录，也可用 `--output` 指定一个新目录。`result.json` 记录批处理运行的 AP 指令数和检查点；`frame.pgm` 是最后一次面板传输后的双眼画面（P5 灰度，每行先左眼 540 像素、后右眼 540 像素）。固件的屏幕是面板上的一个行窗口：屏幕高度设置为默认值时，全屏刷新写到面板第 60–279 行，`frame.pgm` 只含这 220 行（1080×220）；启动画面整块写入 280 行面板时则输出 1080×280。`uart0.log` 来自固件，`renode.log` 记录设备访问和故障。`--milliseconds` 指定批处理的虚拟时长，`--live` 则持续运行。窗口的「运行日志」按钮可打开对应文件夹。

**蓝牙和音频**：在 Apple Silicon 上用 Python 3.12 运行 `sh scripts/setup-companion.sh` 安装 RootCanal、Bumble 和 LittleFS。查看器会自动启动虚拟手机；命令行可加 `--phone-python .local/companion/bin/python`。这也会为已知版本从 OTA 创建资源分区。手机端提供 BLE 扫描/GATT、经典蓝牙配对和 HFP 来电；SCO 接通后才启用 Mac 的通话音频。`Tests/test_virtual_phone.py` 使用独立的耳机协议栈测试双模配对、加密、HFP 接听以及两个方向的音频样本，不依赖真机，也不证明原厂眼镜完成了这些操作。

```sh
.local/companion/bin/python -B Tests/test_virtual_phone.py
python3 -B Tests/verify_stock_recorder.py /path/to/OTA --fonts .local/fonts
```

**如何核对配对**：`phone.jsonl` 分别记录经典链路的 `classic_authenticated`、应用层双向认证 `rnlink_authenticated`、通过 SDP 找到的 `spp_connected` 通道（实测 26）和眼镜回报的 `rnlink_pair_state: 2`。HFP 服务级连接另记为 `hfp_ready`。配对页、`ringing` 或 HFP 就绪本身都不能证明通话音频已到达眼镜。

**桌面操作**：空格或「输入 → 表冠单击」按表冠，上下方向键或滚轮驱动光学编码器。「虚拟手机 → 发送测试通知」可让固件在双眼桌面上弹出通知。`glass_preview` 是眼镜主动报告的界面状态，可与 `frame.pgm` 对照。

**录音与回放**：在「声音」选「开始眼镜录音」，允许麦克风输入，再选「停止眼镜录音」。原厂录音机通过共享音频队列取得 Opus 数据，由眼镜通过 RNLink 将录音传给虚拟手机。收到结束信号后可选「在 Mac 播放最近的眼镜录音」。WAV 在运行目录的 `machine/recording-*.wav`。本地验证用 16 kHz 单声道测试输入，通过这条完整链路收回 1.92 秒、48 kHz 双声道 WAV；440 Hz 的输入在输出测得约 440.1 Hz。上面的 `verify_stock_recorder.py` 会重新执行启动、配对、录音、停止、解码，并核对回传的包和音调，不打开真实麦克风。

**内核边界**：AP、APC1 和 BTH 运行 OTA 中的原厂代码；`0x03003A48` 属于 BTH SRAM 的执行别名，不需要额外 ROM。HiFi4 模拟 RPTUN、媒体服务以及上述录音格式，不执行原厂 Xtensa 指令。Mac 上回放录音和眼镜原厂扬声器回放是不同路径；后者、原厂双向通话和语音唤醒尚未验证。每次启动创建新的虚拟设备状态。

寄存器行为参照 [BEST1700 公开板级资料](https://github.com/AstralSightStudios/qemu-miwear/tree/dee342af7b5cc0a451c4a3d5afcf7ff0a64c29e8/hw/misc)，并通过眼镜固件的实际总线访问验证启动路径。手机注册流程参照 [OpenRayneo 实机协议](https://github.com/Tobi1chi/OpenRayneo/blob/main/docs/protocol.md) 和 [rayneo-io-hud 协议说明](https://github.com/joey12725/rayneo-io-hud/blob/main/docs/rayneo-protocol.md)。观测用的函数地址来自 [1.0.4.12 AP 符号表](https://github.com/tetramo-labs/glassly-rayneo-cfw/blob/main/patches/symbols.json)。仅下方为原项目说明。

## Upstream project (private full-system core)

<p align="center">
  <a href="LICENSE"><img alt="License: MIT (shell)" src="https://img.shields.io/badge/license-MIT%20(shell)-22E05A?style=flat-square"></a>
  <img alt="macOS 14+" src="https://img.shields.io/badge/macOS-14%2B-2E8BFF?style=flat-square">
  <img alt="Core: proprietary" src="https://img.shields.io/badge/emulation%20core-proprietary-555?style=flat-square">
  <img alt="Unofficial" src="https://img.shields.io/badge/unofficial-not%20affiliated%20with%20RayNeo-555?style=flat-square">
</p>

> [!IMPORTANT]
> **Open shell, closed core.** What is published here is the macOS viewer application and the
> high-level architecture. The parts that embody the reverse engineering of the glasses — the Renode
> board description and peripheral device models, the Bluetooth stack and pairing, the companion-phone
> protocol, the flash/boot image construction and the test suite — are a proprietary core that is kept
> private and is not distributed. This repository on its own does not run a full emulation.
>
> **No firmware is distributed here either.** This is an unofficial project, not affiliated with or
> endorsed by RayNeo, Bestechnic or any other vendor. It only emulates on a computer and never flashes hardware.

## What this is

RayNeo iO on Mac boots the **unmodified stock glasses firmware** inside an emulator on a Mac and shows
its real display output in a native window — press the crown, record and play audio, pair a virtual
phone over Bluetooth, and see the stock launcher, dashboard, captions and apps exactly as on the device.

This repo is the **shell**: the SwiftUI window, the input menus (crown, head motion, voice) and the
glue that launches the emulator and streams its framebuffer, audio and input. The **core** that
actually models the BES1700 silicon and the companion phone is maintained separately and is not open.

<p align="center">
  <img src="docs/media/architecture.svg" alt="High-level architecture: the macOS viewer shell drives a proprietary Renode-based emulation core" width="100%">
</p>

## Architecture (high level)

- **Viewer shell (this repo).** A native macOS/SwiftUI app: it renders the two-eye display, forwards
  input (crown press/rotate, head motion, microphone, voice wake), plays firmware audio on the Mac
  speaker, and manages the emulator process. See [`Sources/RayNeoSimulator`](Sources/RayNeoSimulator).
- **Emulation core (proprietary, not included).** A Renode board model of the BES1700 (four Arm cores),
  the peripheral device models that make the stock firmware run, the Bluetooth controller and companion
  phone (BLE + classic), and the flash/boot image builders. Distributed privately.

## What the full system does

Booting to the real home screen; crown input; clock and battery; timers, I²C, GPU and the two-eye
display; audio in/out through the DSP contract with the "小雷小雷" wake word; head-up wake; and a
virtual phone over Bluetooth driving weather, to-do, live captions, notifications, the AI assistant,
the recorder, settings sync, teleprompter and OTA. Classic Bluetooth pairing, SPP (rnlink), HFP incoming-call UI and the call link work, and HFP call audio works: the controller models the baseband SCO hardware so the stock link controller runs the whole call and decoded downlink audio plays on the speaker, 0 firmware asserts. iO has no music app, so A2DP/AVRCP is SDK-only, not a feature. Speed is real-time on a patched Renode build.

## Status

Boots to the stock home screen; the viewer shows the live display and handles input. Running a full
emulation requires the proprietary core and your own firmware, neither of which is included here.

## 中文

**雷鸟 iO Mac 模拟器 —— 原生 macOS 查看器（开源表皮）。**

本仓库是**表皮**:原生 SwiftUI 窗口、输入菜单（表冠、头部动作、语音）以及启动模拟器、串流画面/音频/输入的胶水代码。真正建模 BES1700 芯片和手机端的**内核**（Renode 板级模型、各外设设备模型、蓝牙栈与配对、手机协议、闪存/启动镜像构造、测试套件）是**专有内核,单独私有维护,不随本仓库发布**。仅凭本仓库无法运行完整模拟。

> **本仓库不分发任何固件。** 本项目为非官方项目,与雷鸟创新（RayNeo）、Bestechnic 或任何厂商无关联、未获认可;只在电脑上模拟,从不刷写设备。

**整机能做什么**:进入真实桌面、表冠输入、时钟电量、定时器/I²C/GPU/双眼显示、经 DSP 接口的录放音与「小雷小雷」语音唤醒、抬头亮屏,以及虚拟手机经蓝牙驱动天气、待办、实时字幕、通知、AI 助手、录音、设置同步、提词器和 OTA。经典蓝牙配对、SPP、来电界面与通话链路已通,通话语音已通:控制器按硬件建模 SCO 射频,原厂链路控制器跑完整通、下行语音在扬声器出声,0 固件断言。iO 无音乐 app,A2DP 为 SDK 自带、非功能。在打过补丁的 Renode 上按实时运行。
