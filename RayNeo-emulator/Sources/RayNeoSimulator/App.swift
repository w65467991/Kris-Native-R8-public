import SwiftUI

@main
struct RayNeoApp: App {
    @StateObject private var firmware = FirmwareModel()
    var body: some Scene {
        WindowGroup("RayNeo io on Mac") {
            SimulatorView(firmware: firmware)
                .onAppear { firmware.boot() }
                .onReceive(NotificationCenter.default.publisher(for: NSApplication.willTerminateNotification)) { _ in firmware.stop() }
        }
        .windowStyle(.titleBar)
        .defaultSize(width: 1080, height: 270)
        .commands {
            CommandGroup(replacing: .newItem) {}
            CommandMenu("固件") {
                Button("选择固件文件夹…") { firmware.chooseFirmware() }.keyboardShortcut("o")
                Button("从雷鸟 AI App 导入眼镜字体…") { firmware.chooseFonts() }.disabled(!firmware.hasFullCore)
                Button("准备资源工具（一次性下载）") { firmware.installResourceTools() }.disabled(!firmware.hasFullCore)
                Button("重新启动") { firmware.restart() }.keyboardShortcut("r")
                Button("恢复出厂设置") { firmware.factoryReset() }.disabled(!firmware.hasFullCore)
            }
            CommandMenu("输入") {
                Group {
                    Button("表冠单击（空格）") { firmware.send(.click) }
                    Button("表冠双击（D）") { firmware.send(.doubleClick) }
                    Button("表冠长按 1.3 秒（L）") { firmware.send(.longPress) }
                    Button("表冠向前旋转（↑）") { firmware.send(.rotate(1)) }
                    Button("表冠向后旋转（↓）") { firmware.send(.rotate(-1)) }
                }.disabled(!firmware.running)
            }
            CommandMenu("头部动作") {
                Button("模拟戴上眼镜") { firmware.setWorn(true) }.disabled(firmware.hasFullCore || !firmware.running)
                Button("模拟摘下眼镜") { firmware.setWorn(false) }.disabled(firmware.hasFullCore || !firmware.running)
                Group {
                    Button("抬头（息屏时抬头亮屏）") { firmware.send(.head("Pose 25 0")) }
                    Button("低头") { firmware.send(.head("Pose -30 0")) }
                    Button("平视") { firmware.send(.head("Pose 0 0")) }
                    Divider()
                    Button("点头") { firmware.send(.head("Nod")) }
                    Button("摇头") { firmware.send(.head("Shake")) }
                }.disabled(!firmware.hasFullCore)
            }
            CommandMenu("声音") {
                Button("开始眼镜录音") { firmware.phoneCommand("record") }.disabled(firmware.recorderActive || !["spp_connected", "hfp_ready", "hfp_disconnected", "sco_disconnected"].contains(firmware.phoneStatus))
                Button("停止眼镜录音") { firmware.phoneCommand("stop-record") }.disabled(!firmware.recorderActive)
                Button("在 Mac 播放最近的眼镜录音") { firmware.playRecording() }.disabled(firmware.lastRecording == nil)
                Toggle("语音唤醒「小雷小雷」（手机 App 里的同名设置）", isOn: $firmware.voiceWakeup)
                    .disabled(!firmware.hasFullCore)
            }
            CommandMenu("虚拟手机") {
                Button("发送测试通知") { firmware.phoneCommand("notify") }.disabled(!["spp_connected", "hfp_ready", "hfp_disconnected", "sco_disconnected"].contains(firmware.phoneStatus))
                Button("模拟来电") { firmware.phoneCommand("ring") }.disabled(!["hfp_ready", "hfp_disconnected", "sco_disconnected"].contains(firmware.phoneStatus))
                Button("在虚拟手机上接听") { firmware.phoneCommand("answer") }.disabled(firmware.phoneStatus != "ringing")
                Button("挂断") { firmware.phoneCommand("hangup") }.disabled(!["ringing", "call_active", "call_audio_unavailable", "sco_connected"].contains(firmware.phoneStatus))
            }
        }
    }
}

struct SimulatorView: View {
    @ObservedObject var firmware: FirmwareModel
    var body: some View {
        VStack(spacing: 0) {
            ZStack {
                Color.black
                if let frame = firmware.frame {
                    GeometryReader { panel in
                        Image(nsImage: frame)
                            .resizable()
                            .interpolation(.none)
                            .aspectRatio(frame.size.width / frame.size.height, contentMode: .fit)
                            .frame(width: panel.size.width, height: panel.size.height)
                            .accessibilityLabel("原固件显示画面（左右眼）")
                    }
                    .padding(12)
                } else if !firmware.hasFullCore {
                    VStack(spacing: 10) {
                        Text("雷鸟 iO · 正在启动原厂固件").font(.headline)
                        Text(firmware.failure ?? firmware.status)
                        Text("等待眼镜显示控制器输出第一帧…").foregroundStyle(.secondary)
                        if !firmware.serialOutput.isEmpty {
                            ScrollView {
                                Text(firmware.serialOutput).font(.system(.caption, design: .monospaced))
                                    .textSelection(.enabled).frame(maxWidth: .infinity, alignment: .leading)
                            }.frame(maxHeight: 140).padding(.horizontal)
                        }
                        if let folder = firmware.runFolder {
                            Button("打开运行日志") { NSWorkspace.shared.open(folder) }
                        }
                    }
                } else {
                    Text(firmware.failure ?? "系统启动中（原固件约需数分钟进入桌面）")
                        .font(.callout)
                        .foregroundStyle(.secondary)
                        .padding()
                }
            }
            HStack {
                Text(firmware.failure ?? firmware.status).font(.caption).foregroundStyle(.secondary).lineLimit(1)
                Spacer()
                if !firmware.hasFullCore, let folder = firmware.runFolder {
                    if let label = ["scanning": "正在扫描", "classic_authenticated": "经典蓝牙已加密",
                                    "rnlink_authenticated": "应用配对已认证", "spp_connected": "数据通道已连接",
                                    "hfp_ready": "可模拟来电", "hfp_disconnected": "通话待机", "ringing": "来电", "call_active": "已接听，正在建立音频连接",
                                    "call_audio_unavailable": "通话音频未接通", "sco_connected": "通话音频已接通",
                                    "sco_disconnected": "通话已结束", "phone_error": "连接失败，请查看日志",
                                    "disconnected": "已断开"][firmware.phoneStatus] {
                        Text("虚拟手机：\(label)").font(.caption)
                    }
                    Button("运行日志") { NSWorkspace.shared.open(folder) }.controlSize(.small)
                }
                if firmware.running {
                    Text("空格 按表冠（按住即长按）· D 双击 · ↑↓/滚轮 旋转").font(.caption).foregroundStyle(.tertiary)
                }
            }
            .padding(.horizontal, 10).padding(.vertical, 4)
            .fixedSize(horizontal: false, vertical: true)
        }
        .frame(minWidth: 540, minHeight: 170)
        .preferredColorScheme(.dark)
        .background(KeyCatcher(firmware: firmware))
        .onDisappear { firmware.stop() }
    }
}

/// Captures keyboard and scroll-wheel input for the crown.
struct KeyCatcher: NSViewRepresentable {
    let firmware: FirmwareModel
    func makeNSView(context: Context) -> NSView {
        let view = CatcherView()
        view.firmware = firmware
        DispatchQueue.main.async { view.window?.makeFirstResponder(view) }
        return view
    }
    func updateNSView(_ nsView: NSView, context: Context) {}

    final class CatcherView: NSView {
        weak var firmware: FirmwareModel?
        private var scrollAccumulator: CGFloat = 0
        override var acceptsFirstResponder: Bool { true }
        override func viewDidMoveToWindow() { window?.makeFirstResponder(self) }
        // Space follows the real key: held as long as it is held (click, double click, long press).
        override func keyUp(with event: NSEvent) {
            if event.keyCode == 49, let firmware { MainActor.assumeIsolated { firmware.send(.release) } }
            else { super.keyUp(with: event) }
        }
        override func keyDown(with event: NSEvent) {
            guard !event.isARepeat, let firmware else { return }
            switch event.keyCode {
            case 49: MainActor.assumeIsolated { firmware.send(.press) }            // space
            case 2: MainActor.assumeIsolated { firmware.send(.doubleClick) }       // D
            case 37: MainActor.assumeIsolated { firmware.send(.longPress) }        // L
            case 126: MainActor.assumeIsolated { firmware.send(.rotate(1)) }       // up
            case 125: MainActor.assumeIsolated { firmware.send(.rotate(-1)) }      // down
            default: super.keyDown(with: event)
            }
        }
        override func scrollWheel(with event: NSEvent) {
            scrollAccumulator += event.scrollingDeltaY
            let threshold: CGFloat = event.hasPreciseScrollingDeltas ? 30 : 1
            let steps = Int(scrollAccumulator / threshold)
            guard steps != 0 else { return }
            scrollAccumulator -= CGFloat(steps) * threshold
            if let firmware { MainActor.assumeIsolated { firmware.send(.rotate(steps)) } }
        }
    }
}
