# BEST1700 AP 升级与恢复实验

这套实验只读写 Renode 的虚拟闪存。在 Windows 上用 Renode 1.17.1 执行安装和重启，用 WSL 的虚拟手机运行原厂 RNLink。每次测试使用独立运行目录和快照。

## 两条验证路径

- **原厂接收**：原厂 1.0.7.15 实际启动、与虚拟手机配对、响应 Mode 2 预检，自己请求清单和自制 AP 文件。设备发出 `type 9` 后，从捕获的 NAND 状态读回文件并核对清单。这个阶段的 AP NOR 仍是原厂。
- **实验恢复**：`installer.c` 是运行在模拟 CPU 上、驻虚拟 RAM 的独立恢复程序。它验证待写输入，操作模型 NOR 控制器擦写 AP，读回并在最后提交启动字。重启从保存的 NOR 读 AP，`--flash-state` 禁止把本地候选作为 NOR 初始内容覆盖进去。自制 AP 不需要先运行，也不需要蓝牙。

`--recovery` 则尝试启动原厂 `nuttx_ota.bin`。实测进了原厂恢复模式并识别了分区，之后停在初始化，未改变 AP NOR。不要把实验恢复程序的通过结果算作原厂安装器通过。

## 主要证据

运行目录均从 `RayNeo-emulator/.local/runs/` 起算：

| 阶段 | 结果 | 目录 |
| --- | --- | --- |
| 原厂 → 自制 v1：原厂接收和 NAND 读回 | `type 9`；NAND 内容和 38,412 字节的 v1 镜像一致 | `ota-stock-to-lab-receive-2` |
| 原厂 1.0.7.15 → 自制 BLE r4 | 原厂 OTA 接收 110,252 字节；NAND 内容与 r4 一致；独立安装后 NOR 读回一致，重启后 r4 回应 BLE 探测 | `stock-10715-to-ble-r4-receive` / `stock-10715-to-ble-r4-installed` / `stock-10715-to-ble-r4-boot` |
| 原厂安装器对照 | 进入原厂恢复初始化；未写入 AP | `ota-stock-to-lab-recovery-long` |
| 原厂 → 自制 v1：独立安装和启动 | NOR 读回、重启、NuttX 串口/表冠通过 | `ota-stock-to-lab-rom-install` |
| 自制 v1 → 原厂 | 读回原厂 9,193,116 字节 AP，重启进入原厂桌面和串口 | `ota-lab-to-stock-install` |
| 自制 v1 → 菜单迭代版 | 读回 68,848 字节 AP，重启后菜单/NSH 通过 | `ota-lab-to-menu-install` |
| 自制 BLE r4 → 原厂 1.0.7.15 | 按 Mode 2 经 BLE 收齐原厂 9,193,116 字节 AP；校验后独立安装，读回一致，重启进入原厂桌面 | `ble-r4-to-stock-10715-receive` / `ble-r4-to-stock-10715-installed` |
| 损坏暂存数据 | CRC 不符即拒绝，整块既有 NOR 保持一致 | `ota-lab-invalid-stage` |
| AP 启动入口损坏 | AP 卡在入口且无画面；独立恢复后整块 NOR 与已验证可启动的原厂恢复快照一致 | `ota-lab-damaged-ap-boot` / `ota-lab-damaged-ap-restored` |
| 自制 BLE r4 无法启动 | 不启动蓝牙，独立恢复得到与已知原厂快照逐字节一致的 AP NOR、蓝牙 NOR 和 NAND；重启显示原厂界面 | `ble-r4-nonbooting-proof` / `ble-r4-nonbooting-stock-restored` |

退出模拟器后，`flash-state/` 保存 AP NOR、蓝牙 NOR 和 NAND。`scripts/ota-state.py` 支持检查 NAND 阶段文件（`--extract-ap`）、根据捕获的 Mode 2 模板在新的虚拟 NAND 副本暂存一个 AP（`--stage-ap`），以及对比已安装 NOR 和候选（`--expect-ap`）。早期的自制 v1 回原厂和菜单迭代版测试使用本地暂存；后续 BLE r4 回刷使用虚拟手机传输。

三次安装的前后快照中，AP 分区之外的 NOR（含原厂恢复镜像和启动元数据）及整块蓝牙 NOR 逐字节一致。

## 调用顺序

1. 在 WSL 中用 `scripts/boot-ap.py ... --phone-python ... --resources --ota-offer <sim-image> --snapshot --milliseconds 60000` 收包；核对 `phone.jsonl` 的 `ota_install_requested` 和 NAND 里的 AP 哈希。
2. 通过交叉编译 `recovery/installer.c` 和 `recovery/link.ld` 生成独立 ARM Thumb 二进制。使用 `scripts/boot-ap.py <原厂布局> --flash-state <快照> --lab-recovery <恢复程序> --lab-ap <从 NAND 读回的 AP> --snapshot ...` 安装。检查串口 `LAB-RECOVERY: commit complete`，再用 `ota-state.py <新快照> --expect-ap <候选 AP>` 做 NOR 字节核对。
3. 使用 `boot-ap.py` 或 `firmware-rewrite/smoke.py` 带 `--flash-state <新快照>` 启动和验收。下一次升级从该快照出发，再暂存目标 AP 并重复步骤 2、3。

从 WSL 挂载的 `RayNeo-emulator` 目录编译实验恢复程序：

```sh
mkdir -p .local/tools/recovery
clang --target=arm-none-eabi -mcpu=cortex-m55 -mthumb -mfloat-abi=soft -Os \
  -ffreestanding -fno-builtin -fno-unwind-tables -Wall -Wextra -Werror \
  -c recovery/installer.c -o .local/tools/recovery/installer.o
ld.lld --no-undefined -T recovery/link.ld .local/tools/recovery/installer.o \
  -o .local/tools/recovery/installer.elf
llvm-objcopy-18 -O binary .local/tools/recovery/installer.elf .local/tools/recovery/installer.bin
```

原厂包、独立恢复程序及所有快照均不构成真机兼容或救砖证明。

## 自制 AP 的蓝牙升级试验

`firmware-rewrite/build_nuttx.py --ble` 构建独立 NuttX AP 的 BLE 版本。该配置使用 NuttX BLE 主机栈、BEST1700 模拟 HCI 邮箱、虚拟 B81D GATT、RNLink 访客会话和业务 `0x09` Mode 2。普通不带 `--ble` 的构建保持原来的菜单行为。

`boot-ap.py <BLE AP> --phone-python ... --lab-ble --ota-offer <目标 AP 目录> --snapshot ...` 在隔离的 RootCanal 链路上收包。也可以运行 `Tests/capture_ble_ota.py`，等设备发出 `type 9` 再抓取。BLE AP 只接受一个 `nuttx_ap.bin`，在 AP 侧校验 MD5，并由模拟器截取已验证的虚拟 RAM 暂存区。`Tests/verify_ble_ota.py` 将 BLE 采集证据、暂存输入、独立安装、NOR 读回和启动关联起来。本暂存区还不是实机上的持久升级区；独立恢复不依赖 BLE。

原厂回刷测试使用只含原厂 `nuttx_ap.bin` 及其原始清单条目的 OTA 目录。先在保留原厂其他分区及 NAND 资源的模拟快照上安装自制 AP，再将该快照传给 `capture_ble_ota.py --flash-state`。安装和启动验证仍使用完整的 `--stock-layout`，这样可以通过已保留的原厂资源启动桌面。

实测 `BLE r1 → BLE r2`：正常连接、RNLink 访客认证、Mode 2 收齐 **110,232 字节**，AP 校验并发出 `type 9`，随后写入虚拟 NOR，读回与 r2 一致。重启后的 r2 菜单已启动，也能再次通过 B81D GATT 回答探测。测试记录位于 `.local/runs/nuttx-ble-r1-to-r2-mtu23/`、`nuttx-ble-r2-installed-mtu23/` 和 `nuttx-ble-r2-radio-proof-final/`。

实测 `BLE r4 → 原厂 1.0.7.15`：从 `ble-r4-with-stock-resources/flash-state` 启动，经过 8,978 次连续分片请求收齐原厂 AP。AP 在 RAM 中验证 MD5 并发出 `type 9`；捕获的文件与原厂包内的 AP 逐字节一致。模拟器抓取用时约 438 秒，含启动、传输和快照写入。接收过程未改写虚拟闪存；独立安装后 AP NOR、蓝牙 NOR 和 NAND 与已知可启动的原厂快照一致。随后从安装快照启动到原厂桌面，画面在 `ble-r4-to-stock-10715-installed/boot-proof/stock-dashboard.png`。

全量传输使用 ATT MTU 23。修正 NuttX 12.10.0 无响应写入时的句柄剥离，并为 BLE 收发增大缓冲区后，r4 在 `ble-r4-ota-burst64-proof` 中通过短镜像传输。`RAYNEO_LAB_OTA_ACK_INTERVAL=64` 只对 OTA 文件数据分批确认；其他控制消息以及未设置该变量的虚拟手机仍逐片确认。
