import Foundation

// What the app in service makes of our messages. MicWire.swift reads the type 59 message, OpusCodec.swift decodes the packet with
// the system's decoder: both are the app's own files. DIRECTORY holds what test_stream wrote: NAME.messages (each: u16 size,
// bytes) and NAME.heard (bone and array as the encoder got them). For every stream: is each message read as meant, and how far
// is the decoded sound from the one that went in.

struct Failed: Error { var what: String }

func read16(_ file: URL) throws -> [Int16] {
    try Data(contentsOf: file).withUnsafeBytes { Array($0.bindMemory(to: Int16.self)) }
}

/// Best delay, gain and distance (dB) between what went in and what came out, over `range` of the output.
func compare(_ input: [Float], _ output: [Float], _ range: Range<Int>, delay known: Int? = nil) -> (delay: Int, gain: Float, distance: Float) {
    var best = (delay: 0, gain: Float(0), distance: Float(-99))
    for delay in known.map({ $0...$0 }) ?? 0...1200 {
        var cross: Float = 0, power: Float = 0, out: Float = 0
        for i in stride(from: range.lowerBound, to: range.upperBound, by: 1) {
            let a = input[i - delay], b = output[i]
            cross += a * b; power += a * a; out += b * b
        }
        let gain = cross / max(power, 1e-9), rest = max(out - gain * cross, 1e-9)
        let distance = 10 * log10(gain * gain * power / rest)
        if distance > best.distance { best = (delay, gain, distance) }
    }
    return best
}

func check(_ directory: URL, channels: Int, ms: Int) throws {
    let name = "\(channels == 2 ? "two" : "one")-\(ms)"
    let bytes = [UInt8](try Data(contentsOf: directory.appendingPathComponent(name + ".messages")))
    let heard = try read16(directory.appendingPathComponent(name + ".heard"))
    let samples = 16 * ms
    let decoders = OpusDecoders(), holes = OpusDecoders()
    var sound = [[Float]](repeating: [], count: channels), torn = sound
    var at = 0, number = 0
    let lost = 30..<33
    while at + 2 <= bytes.count {
        let size = Int(bytes[at]) | Int(bytes[at + 1]) << 8
        let payload = Data(bytes[at + 2 ..< at + 2 + size])
        at += 2 + size
        guard MicWire.isFrame(payload), let frame = MicWire.frame(fromPayload: payload) else { throw Failed(what: "message \(number) is no frame") }
        let tags = channels == 2 ? frame.sequence == number && frame.mode?.pickup == .ahead && frame.mode?.reported == false
            : frame.sequence == nil && frame.mode == nil            // the plain stream of every firmware so far
        guard tags, frame.isStereo == (channels == 2), OpusPacket.isStereo(frame.packet) == (channels == 2),
              OpusPacket.sampleCount(frame.packet) == samples, MicWire.payload(frame) == payload
        else { throw Failed(what: "message \(number) is read as \(frame)") }
        let pcm = try decoders.decodeChannels(frame.packet, channels: channels)
        // The system's decoder keeps the first 6.5 ms after its start to itself (Opus "pre-skip").
        guard pcm.count == channels, pcm[0].count == samples || number == 0 else { throw Failed(what: "packet \(number) gave \(pcm.map(\.count)) samples") }
        for c in 0..<channels { sound[c] += pcm[c].map(Float.init) }
        // The same with three packets lost on the way: the app puts silence there and its decoder never hears of them.
        let pieces = lost.contains(number) ? pcm.map { [Int16](repeating: 0, count: $0.count) } : try holes.decodeChannels(frame.packet, channels: channels)
        for c in 0..<channels { torn[c] += pieces[c].map(Float.init) }
        number += 1
    }
    let input = (channels == 2 ? [0, 1] : [1, 0]).map { c in stride(from: c, to: heard.count, by: 2).map { Float(heard[$0]) } }
    let whole = 1600..<(sound[0].count - 1600)
    var line = "app: \(channels) channel\(channels == 2 ? "s" : ""), \(number) messages of \(ms) ms read as meant"
    for c in 0..<channels {
        let own = compare(input[c], sound[c], whole)
        let other = compare(input[1 - c], zip(sound[c], input[c].indices).map { $0.0 - ($0.1 >= own.delay ? own.gain * input[c][$0.1 - own.delay] : 0) }, whole, delay: own.delay)
        // From 20 ms behind the hole on.
        let start = (lost.upperBound * samples) - (samples - sound[0].count % samples) % samples + 320
        let behind = compare(input[c], torn[c], start..<(start + 8000), delay: own.delay), same = compare(input[c], sound[c], start..<(start + 8000), delay: own.delay)
        line += String(format: "; %@: distance %.1f dB, gain %.2f, %.1f ms late, the other microphone in it %.0f dB, half a second behind a hole %.1f dB (%.1f without)",
                       channels == 2 && c == 0 ? "bone" : "array", own.distance, own.gain, Float(own.delay) / 16, 20 * log10(max(abs(other.gain), 1e-6)), behind.distance, same.distance)
        guard own.distance > 12, (0.9...1.1).contains(own.gain), abs(other.gain) < 0.02, behind.distance > same.distance - 3 else { throw Failed(what: line) }
    }
    print(line)
}

/// emulator.py: what came out of the emulated glasses. The level (dBFS) of each microphone's own tone in each channel.
func tones(_ directory: URL, _ name: String, ms: Int) throws {
    let bytes = [UInt8](try Data(contentsOf: directory.appendingPathComponent(name + ".messages")))
    let decoders = OpusDecoders(), two = !name.hasSuffix("mono")
    var sound = [[Float]](repeating: [], count: two ? 2 : 1), at = 0, number = 0
    while at + 2 <= bytes.count {
        let size = Int(bytes[at]) | Int(bytes[at + 1]) << 8
        guard let frame = MicWire.frame(fromPayload: Data(bytes[at + 2 ..< at + 2 + size])), frame.isStereo == two, OpusPacket.sampleCount(frame.packet) == 16 * ms,
              two ? frame.sequence == number && frame.mode?.pickup == (name.hasPrefix("ahead") ? .ahead : .around) : frame.sequence == nil
        else { throw Failed(what: "\(name): message \(number)") }
        at += 2 + size
        number += 1
        for (c, pcm) in try decoders.decodeChannels(frame.packet, channels: sound.count).enumerated() { sound[c] += pcm.map(Float.init) }
    }
    // The last five seconds: the focus has learned by then.
    let levels = sound.map { channel in [300, 800, 1900, 3000].map { hz -> Double in
        let part = channel.suffix(80_000)
        var a = 0.0, b = 0.0
        for (i, v) in part.enumerated() {
            let angle = 2 * Double.pi * Double(hz) * Double(i) / 16000
            a += Double(v) * cos(angle); b += Double(v) * sin(angle)
        }
        return 10 * log10(max(2 * (a * a + b * b), 1) / pow(Double(part.count) * 32768, 2))
    } }
    print("tones: \(name), \(number) messages; dBFS of the wearer 300 Hz, front 800 Hz, left 1900 Hz, unused 3000 Hz:",
          levels.map { $0.map { String(format: "%.0f", $0) }.joined(separator: " ") }.joined(separator: " | "))
    let array = levels.last!, ahead = name.hasPrefix("ahead")
    guard abs(array[1] + 30) < 2, array[0] < -60, array[3] < -60, ahead ? array[2] < -45 : abs(array[2] + 30) < 2,
          !two || (abs(levels[0][0] + 24) < 2 && levels[0][1...].allSatisfy { $0 < -60 }) else { throw Failed(what: name) }
}

/// Headed DSP stereo goes through the firmware's FIFO and real phone
/// envelope, then the open survives the switch to the Alone encoder.
func checkDSP(_ directory: URL) throws {
    let bytes = [UInt8](try Data(contentsOf: directory.appendingPathComponent("dsp.messages")))
    var packets = [Data]()
    var at = 0, count = 0, ahead = 0, around = 0
    while at + 2 <= bytes.count {
        let size = Int(bytes[at]) | Int(bytes[at + 1]) << 8
        let payload = Data(bytes[at + 2 ..< at + 2 + size])
        guard let frame = MicWire.frame(fromPayload: payload), frame.isStereo, frame.sequence == count,
              frame.packet.count == 240, OpusPacket.isStereo(frame.packet), OpusPacket.sampleCount(frame.packet) == 320,
              frame.mode?.reported == false, MicWire.payload(frame) == payload
        else { throw Failed(what: "D3 stereo message \(count)") }
        if frame.mode?.pickup == .ahead { ahead += 1 }
        if frame.mode?.pickup == .around { around += 1 }
        packets.append(frame.packet)
        at += 2 + size
        count += 1
    }
    guard at == bytes.count, ahead >= 2, around >= 4, count == ahead + around
    else { throw Failed(what: "D3 stereo modes \(ahead)/\(around)") }
    print("app: \(count) D3 stereo messages parsed across live pickup change and Alone fallback")
    let decoder = OpusDecoders()
    do {
        for (i, packet) in packets.enumerated() {
            let pcm = try decoder.decodeChannels(packet, channels: 2)
            guard pcm.count == 2, pcm.allSatisfy({ i == 0 || $0.count == 320 })
            else { throw Failed(what: "D3 stereo decode \(i)") }
        }
        print("app: AudioToolbox decoded all \(count) D3 stereo packets")
    } catch OpusError.converter(let status) where status == 1718449215 {
        print("app: AudioToolbox could not open Opus (fmt?); wire and TOC checks passed")
    }
}

// App build 19: the app's microphone takes the from-source firmware (KRIS-NUTTX/) at the revision it reports, and only from 101 on.
func identRule() throws {
    let cases: [(String, Bool, Int, Int, Bool)] = [("KRIS-NUTTX/216", false, 107, 107, true), ("KRIS-NUTTX/215", false, 105, 105, false),
        ("KRIS-NUTTX/201", false, 100, 0, false), ("GLASSLYCFW-IO/111", true, 107, 107, true), ("RayNeo X3", false, 107, 0, false)]
    for (name, ours, revision, asked, modes) in cases {
        let ident = LensIdent(isLensNative: ours, revision: revision, name: name)
        guard MicWire.revision(ident) == asked, MicWire.supportsModes(ident) == modes else {
            throw Failed(what: "\(name) at \(revision): asked \(MicWire.revision(ident)), modes \(MicWire.supportsModes(ident))")
        }
    }
    print("app: the microphone takes KRIS-NUTTX/ at its revision (107 with modes, 105 plain mono), not below 101")
}

do {
    let directory = URL(fileURLWithPath: CommandLine.arguments[1])
    if CommandLine.arguments.dropFirst(2).first == "dsp" {
        try checkDSP(directory)
        exit(0)
    }
    if CommandLine.arguments.count > 2 {
        for item in CommandLine.arguments[3...] {
            let part = item.split(separator: ":")
            try tones(directory, String(part[0]), ms: Int(part[1])!)
        }
        exit(0)
    }
    try identRule()
    try check(directory, channels: 1, ms: 60)
    for ms in [20, 40, 60] { try check(directory, channels: 2, ms: ms) }
} catch {
    print("FAILED \(error)")
    exit(1)
}
