# Kris Native R8 · V217 试验分支

雷鸟 RayNeo iO 的**独立 NuttX 固件**。应用处理器（AP）从源码构建，眼镜可以自行绘制首页和应用菜单，也能在 iPhone 接管页面时显示手机传来的画面。配套 App 和基于原厂系统的 R111 改版位于 [Lens Native](https://github.com/w65467991/lens-native-public)。

[固件源码](firmware-rewrite/nuttx/) · [技术架构](docs/ARCHITECTURE.md) · [实机报告](docs/TRIAL-217-2-RESULT.md) · [构建与启动](docs/hw/boot.md) · [使用许可](docs/LICENSING.md)

![Kris Native R8 的镜片首页、应用菜单、步行导航和天气页面](docs/preview/kris-hud.png)

*预览使用 main 分支的 [C 界面代码](firmware-rewrite/nuttx/kris_ui.c)和[项目字模](firmware-rewrite/nuttx/kris_assets/README.md)在电脑上绘制，填入示例数据并用绿色呈现灰阶。每幅画面为 540 × 220 像素。*

## 公开版说明

本仓库提供脱敏源码快照。实机记录和测试样例中的设备标识已替换。报告中的旧提交号与校验值用于说明试验来源，公开版使用独立的 Git 历史。原厂固件、私有配置和真实设备备份需自行准备。使用可选的 OpenCode 任务功能时，请通过 `KRIS_OPENCODE_PROVIDER`、`KRIS_OPENCODE_MODEL` 配置自己的服务商与模型。

## 开发状态

**R8 处于实机试验阶段。** 要复现某次试验，请按报告定位镜像提交和配套脚本。主分支收录的报告有些来自独立试验分支。

| 版本或分支 | 用途 |
| --- | --- |
| [main](https://github.com/w65467991/Kris-Native-R8-public/tree/main) | 日常开发、板级支持、应用逻辑、测试与实机报告 |
| [r217-run](https://github.com/w65467991/Kris-Native-R8-public/tree/r217-run) | V217 试验源码快照，对应内部镜像版本 `c58c509` 和[试验脚本](https://github.com/w65467991/Kris-Native-R8-public/blob/r217-run/firmware-rewrite/tests/glasses/trial.py)版本 `5a7390f` |
| [R7 基线](docs/R7-BASELINE.md) | 早期模拟器验证记录。[SHA256SUMS](SHA256SUMS) 只对应历史 R7 交付物 |

### V217 实机记录

2026 年 12 月 14 日的[第二次 V217 试验](docs/TRIAL-217-2-RESULT.md)使用 iOS Build 19 和脚本包 `2026.12.13-1`。双声道以每帧 60 毫秒连续运行约 118 秒，手机按序收到全部 **1,969 个音频包**。试验结束后眼镜自动回到 R111。

这次记录验证了该时间段内的音频传输。由于没有留存录音，音质和佩戴者声道归属仍待验证。另见[第一次 V217 试验](docs/TRIAL-217-RESULT.md)。

## 技术架构

```mermaid
flowchart TD
    Phone["iPhone · Lens Native"] <-->|BLE / RNLink| Link["消息分发"]
    Link <-->|0xF0 / 0xF1| Page["手机页面与原生页面仲裁"]
    Link <-->|0x0D| Audio["麦克风与音频流"]
    Link <-->|0x09| Update["OTA 服务"]
    Page <--> BSP["NuttX 板级支持与驱动"]
    Audio <--> BSP
    Update <--> BSP
    BSP <--> HW["显示屏 · 旋钮 · 音频 DSP · 存储"]
```

[技术架构详解](docs/ARCHITECTURE.md)说明页面如何切换、不同线程如何协作，以及哪些程序仍由厂商提供。

| 要查看的部分 | 入口 |
| --- | --- |
| 系统启动、线程和驱动 | [rayneo_main.c](firmware-rewrite/nuttx/rayneo_main.c) · [NuttX 板级配置](firmware-rewrite/board/) · [硬件驱动](firmware-rewrite/bsp/) |
| 镜片界面与交互 | [页面仲裁](firmware-rewrite/nuttx/kris_lens.c) · [菜单与应用](firmware-rewrite/nuttx/kris_ui.c) · [灰阶绘制](firmware-rewrite/nuttx/kris_graphics.c) |
| 蓝牙协议与手机兼容 | [RNLink 接口](firmware-rewrite/nuttx/rayneo_link.h) · [配套应用协议](docs/hw/app-compat.md) |
| 麦克风与 DSP | [音频服务](firmware-rewrite/nuttx/rayneo_audio.c) · [DSP 研究记录](docs/hw/audio-dsp.md) |
| 验证与恢复 | [自动化测试](firmware-rewrite/tests/) · [Renode 模型](RayNeo-emulator/) · [启动与回退](docs/BOOT-AND-ROLLBACK.md) · [备份与恢复](docs/READ-BACKUP-AND-RECOVERY.md) |

## 本地验证

在仓库根目录用 Python 3 运行以下三组测试。它们用模拟消息验证试验脚本的响应、超时和异常处理，无需眼镜、手机或固件镜像。

```sh
python3 -B firmware-rewrite/tests/glasses/test_trial.py --d3-only
python3 -B firmware-rewrite/tests/glasses/test_trial.py --bth-only
python3 -B firmware-rewrite/tests/glasses/test_trial.py --kws-only
```

完整构建使用 [build_nuttx.py](firmware-rewrite/build_nuttx.py)、NuttX 12.10.0、Arm GNU 工具链、GNU Make 4 和 Clang。需要自行提供匹配的 Strix OS 1.0.4.12 原厂包以提取无线电程序。默认产物是限时试验镜像。构建与部署前请阅读[设计约定](docs/R8-CONTRACT.md)、[构建说明](docs/hw/boot.md)和[恢复条件](docs/BOOT-AND-ROLLBACK.md)。

## 使用许可

**作者保留原创部分的商用权。** 本版中 w65467991 有权许可的原创内容采用 [PolyForm Noncommercial 1.0.0](LICENSE)，其他人商用须另获授权。请保留[版权声明](NOTICE)。Turbo IO、Glassly、字体和厂商组件分别受其原有条款约束，完整固件商用须另行核对[许可范围](docs/LICENSING.md)和[第三方声明](THIRD_PARTY_NOTICES.md)。
