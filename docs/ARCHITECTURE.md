# Kris Native R8 技术架构

[项目首页](../README.md) · [R8 设计约定](R8-CONTRACT.md) · [硬件记录](hw/) · [V217 实机报告](TRIAL-217-2-RESULT.md)

R8 用 NuttX 12.10.0、板级支持包（BSP）和镜片应用构建新的应用处理器（AP）镜像。这里按 `main` 的目录介绍模块。复现实机结果时，还要查看对应报告中记录的镜像提交与构建选项。

## 处理器与源码边界

| 部分 | R8 的工作 | 需要的外部组件 |
| --- | --- | --- |
| AP | [板级移植](../firmware-rewrite/board/)、[驱动](../firmware-rewrite/bsp/)、[系统服务和 UI](../firmware-rewrite/nuttx/) 与 NuttX 一起编译 | 构建脚本获取并校验 NuttX 等上游源码 |
| 蓝牙 | AP 侧实现[蓝牙主机](../firmware-rewrite/nuttx/rayneo_ble.c)和[硬件通信](../firmware-rewrite/bsp/bt.c) | BTH 保留厂商镜像。无线电程序由[提取工具](../firmware-rewrite/bsp/bt_radio.py)从配套 1.0.4.12 原厂包校验提取，作为数据随 AP 镜像携带 |
| 音频 | AP 启动 HiFi4 DSP、建立通信并管理音频流 | DSP 镜像和算法库由厂商提供，实际使用的路径取决于构建选项 |
| 安装与恢复 | AP 管理试验状态、更新接收和暂存 | 保留设备上的引导程序与恢复镜像，恢复依赖可用的设备备份 |

对应的版权与分发条件见[许可说明](LICENSING.md)。主机可以编译部分模块和运行脚本测试，完整固件还需要上述外部输入。

## 启动与并发

[boot.c](../firmware-rewrite/bsp/boot.c) 负责早期启动、内存、看门狗与复位策略。NuttX 启动后，[rayneo_main.c](../firmware-rewrite/nuttx/rayneo_main.c) 把输入、屏幕、通信和后台服务连接起来。

- **主线程**处理旋钮、按键、镜腿开合等输入，并结合亮屏策略决定如何传给当前页面。
- **页面线程**（`pages`）执行绘制和定时任务。时间、电量、当前页面变化都能触发刷新。
- **蓝牙主机与链路线程**分开处理接收和业务逻辑。主机将字节写入环形缓冲，链路线程解析 RNLink 帧并分派消息。
- **后台服务**由 `services` 线程启动，耗时的音频处理和 OTA 接收各自有工作线程。驱动状态和错误可从日志与模块报告中检查。

## 镜片由谁绘制

手机保持蓝牙连接时，眼镜仍可以显示原生首页。决定画面和旋钮输入去向的是手机镜片页面的打开状态。[kris_lens.c](../firmware-rewrite/nuttx/kris_lens.c) 管理这一状态。

```mermaid
stateDiagram-v2
    state "眼镜绘制原生界面" as Native
    state "手机控制镜片页面" as Phone
    [*] --> Native
    Native --> Native: 旋钮操作菜单
    Native --> Phone: 接受 PAGE_OPEN
    Phone --> Phone: 更新画面或续租
    Phone --> Native: 关闭页面、租期届满或会话重置
```

| 状态 | 画面来源 | 输入流向 |
| --- | --- | --- |
| 原生页面 | [kris_ui.c](../firmware-rewrite/nuttx/kris_ui.c) 绘制时钟、菜单和应用，`0xF1` 可传入应用数据 | 亮屏时由眼镜本地处理旋钮操作 |
| 手机页面 | [app_lens.c](../firmware-rewrite/nuttx/app_lens.c) 接收 `0xF0` 消息，[app_picture.c](../firmware-rewrite/nuttx/app_picture.c) 处理画面，另有动画和动态字段 | 手势通过手机页面协议回传，由配套 App 处理 |

两条路径共用一把锁，确保同一时刻只有一方操作页面。发送手机页面的回复前会释放锁，避免等待无线传输时阻塞页面线程。

原生绘制使用 [kris_graphics.c](../firmware-rewrite/nuttx/kris_graphics.c) 和[字模、图标资源](../firmware-rewrite/nuttx/kris_assets/)。[显示缓冲区](../firmware-rewrite/src/best1700_io.h)为 540 × 220、每像素 4 位灰阶，每行有效像素占 270 字节，下一行从 272 字节的偏移开始。读取画面时要跳过每行末尾的两个填充字节。面板和输入设备分别由 [display.c](../firmware-rewrite/bsp/display.c) 和 [input.c](../firmware-rewrite/bsp/input.c) 管理。

## 通信、音频和固件更新

手机通过 BLE 服务 `B81D` 接入。[rayneo_link.h](../firmware-rewrite/nuttx/rayneo_link.h) 定义业务号和消息结构，[rayneo_link.c](../firmware-rewrite/nuttx/rayneo_link.c) 负责会话注册、消息分发与断开重置。

| 业务号 | 关键路径 |
| --- | --- |
| `0xF0` / `0xF1` | 手机投屏与原生应用消息。协议差异和验证范围见[手机兼容性记录](hw/app-compat.md) |
| `0x0D` | [rayneo_audio.c](../firmware-rewrite/nuttx/rayneo_audio.c) 接收类型 58 的采集请求，类型 59 携带音频。[音频流模块](../firmware-rewrite/bsp/audio_stream.c) 管理采集与封包。[dsp.c](../firmware-rewrite/bsp/dsp.c) 和 [dsp_link.c](../firmware-rewrite/bsp/dsp_link.c) 分别负责 DSP 启停与跨处理器通信 |
| `0x09` | [rayneo_update.c](../firmware-rewrite/nuttx/rayneo_update.c) 将消息交给[更新接收器](../firmware-rewrite/bsp/ota_receive.c)。[暂存模块](../firmware-rewrite/bsp/ota_stage.c) 负责校验与暂存，[存储驱动](../firmware-rewrite/bsp/storage.c) 按启动策略限制写入 |
| `0xF3` | [状态报告](../firmware-rewrite/nuttx/rayneo_report.c)用于检查链路及设备运行情况 |

评估音频时要分别查看采集帧数、链路丢包、手机收到的序号和实际录音。[V217 第二次试验](TRIAL-217-2-RESULT.md)中的 1,969 包只统计双声道服务窗口。手机日志的 2,019 包还包括窗口结束后约 3.2 秒的音频。两组计数覆盖的时段不同。

## 验证与回退

1. **主机测试**。从[测试目录](../firmware-rewrite/tests/)选择模块。[试验脚本测试](../firmware-rewrite/tests/glasses/test_trial.py)使用模拟响应覆盖超时、拒绝和迟到的消息。首页预览也在主机上生成，验证的是绘制结果。
2. **模拟器**。[Renode 模型](../RayNeo-emulator/)可用于运行镜像、对比寄存器访问和观察页面。模型存在简化，实际功耗、信号质量与听感需要在设备上验证。
3. **构建与实机试验**。[build_nuttx.py](../firmware-rewrite/build_nuttx.py) 负责镜像构建，[pack_ota.py](../firmware-rewrite/pack_ota.py) 检查镜像和打包条件。默认试验镜像不会自行确认，达到时限后复位。能否恢复取决于验证状态、备份和恢复镜像。实机结果应同时记录镜像提交、试验脚本、手机版本和回退结果。

硬件细节见[启动](hw/boot.md)、[显示](hw/display.md)、[输入](hw/input.md)、[音频 DSP](hw/audio-dsp.md)和[存储](hw/storage.md)。恢复流程与实测证据见[启动与回退](BOOT-AND-ROLLBACK.md)和[备份与恢复](READ-BACKUP-AND-RECOVERY.md)。
