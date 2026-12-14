# BEST1700 独立 AP 固件原型

这个工程从自己的启动代码和 C 源码生成 AP 镜像。它在 Renode 的雷鸟 iO 板级模型上输出 UART 日志、驱动 540×220 双眼显示，并用表冠旋转切换选项、用短按确认。编译不读取原厂固件或 CROWN2 文件。`src/best1700_io.c` 只供裸机版使用；真机用的 NuttX 版走 `bsp/` 里的驱动。

**下面是 R7 交付时的说明。现在的 NuttX 版（R8，真机）怎么编译、检查、打包，见 [`docs/hw/boot.md`](../docs/hw/boot.md) 第 1 节。**

## 在这台 Windows 电脑上复现

从 `D:\Turbo-IO-strix-10715-crown2` 运行。编译使用 WSL Ubuntu 中的 Clang/LLD/LLVM 18 和 Python 3；验证使用已放在 D 盘的 Windows Renode 1.17.1。为每次重建选择一个新输出目录：

```powershell
wsl -d Ubuntu --exec python3 -B /mnt/d/Turbo-IO-strix-10715-crown2/firmware-rewrite/build.py `
    --out /mnt/d/Turbo-IO-strix-10715-crown2/firmware-rewrite/build/ap-lab-next
$local = (Resolve-Path 'RayNeo-emulator/.local').Path
$env:RENODE = Join-Path $local 'tools/renode-1.17.1-windows/renode_1.17.1-portable/renode.exe'
$env:TEMP = $env:TMP = Join-Path $local 'tmp'
python -B firmware-rewrite/smoke.py firmware-rewrite/build/ap-lab-next/sim-image `
    --out firmware-rewrite/build/ap-lab-next/proof
```

`build.py` 生成 `ap-lab.elf`、链接映射和 `sim-image/`。`smoke.py` 逐步核对双眼像素和 UART 日志，并保存启动、旋转、按压三帧。`sim-image/nuttx_ap.bin` 和 `OtaFileInfo.json` 的名称是为了兼容现有模拟器加载入口；这不是可用于真机的 OTA。

## NuttX 版

`build_nuttx.py` 使用 Apache NuttX **12.10.0** 的 MPS3 Cortex‑M55 架构支持，给它换上模拟器中的 BEST1700 内存地址、启动入口和 SysTick 频率，串口则使用 NuttX 自带的 PL011 驱动。板级改动只写入解压的工作副本。`nuttx/rayneo_main.c` 是系统的入口，表冠线程定时采样，经 POSIX 消息队列交给显示任务处理。

NuttX 版启动后显示 **STATUS / INPUT / ABOUT** 三个系统菜单项。旋转表冠选项，短按打开；详情页短按或长按返回。NuttShell（NSH）作为独立任务运行在 UART0。

本机的 [NuttX](https://github.com/apache/nuttx/tree/nuttx-12.10.0) 和 [NuttX apps](https://github.com/apache/nuttx-apps/tree/nuttx-12.10.0) 源码已解压在 `build/nuttx-sources/`。GNU Make、Arm GNU 工具链和 Kconfig 便携依赖已解压到 `build/nuttx-tools/portable/sysroot/`。从工作区根目录运行，沿用上面的 Renode 和临时目录环境变量：

```powershell
wsl -d Ubuntu --exec python3 -B /mnt/d/Turbo-IO-strix-10715-crown2/firmware-rewrite/build_nuttx.py `
    --out /mnt/d/Turbo-IO-strix-10715-crown2/firmware-rewrite/build/ap-nuttx-next
python -B firmware-rewrite/smoke.py firmware-rewrite/build/ap-nuttx-next/sim-image `
    --menu --out firmware-rewrite/build/ap-nuttx-next/proof
```

如果 WSL 在 `/mnt/d` 上生成 Kconfig 较慢，可以把两个源码归档解压到 WSL 的 `/dev/shm`，再给构建脚本传 `--workdir /dev/shm/解压目录`。这样编译中间文件留在内存，`--out` 仍写到 D 盘；WSL 重启后需要重新解压。

要在 Windows 监视窗口操作独立固件，可运行以下命令。此模式使用原生 Windows Renode，空格短按、↑/↓ 旋转、`L` 长按：

```powershell
python RayNeo-emulator/scripts/windows-monitor.py --ap-image firmware-rewrite/build/ap-nuttx-next/sim-image
```

`build_nuttx.py --dsp --dsp-trial --lens-revision 107` builds the on-request HiFi4 diagnostic image with
`DSP_TRIAL=1` in its profile. The phone can request the ladder, stop, or an optional mono capture over the
microphone report. Phone voice uses Alone. This switch requires `--dsp` and is incompatible with `--bth` or `--confirm`.
[Commands and log interpretation](../docs/hw/audio-dsp.md#d1-t-the-ladder-on-request)

## Kris / 8807 镜片（独立 AP，模拟器）

当前实现见 [Kris 原生固件与复现说明](Kris-8807.md)。`--kris --ble-revision 7` 在 AP 内绘制中文主页、三页应用菜单和服务状态；本机配套端通过 `0xF1` 交换数据和用户意图。`0xF2` 传送模拟音频 DSP 采集的 Opus；`0x09` 保留原有 OTA 链路。普通 `--ble` 构建仍是独立诊断菜单。

`--lab-native` 连接原生语义服务；不接手机时 AP 也能独立显示和处理表冠。`--lab-lens-frame` 只检查单独的 `0xF0` 光栅诊断通道。两种模式不能混用。

## 验证范围

Renode 直接进入 AP 启动代码，并提供已映射的内存和外设。尚未验证真机的启动链、时钟/PSRAM 初始化或面板上电时序。BLE 版在模拟器中支持蓝牙及 Mode 2 OTA；桌面工具负责重启交接和调用独立恢复程序。真机音频和电源管理尚未验证。
