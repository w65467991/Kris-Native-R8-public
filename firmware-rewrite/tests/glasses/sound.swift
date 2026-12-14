import Foundation

// For sound.py. Each argument is a NAME.messages of trial.py: type 59 messages as they came from the glasses, each after its size (u16). The app's own files read
// and decode them, and NAME.wav gets what the app would hear: 16 kHz, left = bone microphone, right = array. A missing message is silence, as in the app.

for path in CommandLine.arguments.dropFirst() {
    let bytes = [UInt8](try Data(contentsOf: URL(fileURLWithPath: path)))
    let decoders = OpusDecoders()
    var sound: [[Int16]] = [[], []], at = 0, count = 0, unreadable = 0, missing = 0, next: Int?
    while at + 2 <= bytes.count {
        let size = Int(bytes[at]) | Int(bytes[at + 1]) << 8
        let message = Data(bytes[at + 2 ..< min(at + 2 + size, bytes.count)])
        at += 2 + size
        count += 1
        guard let frame = MicWire.frame(fromPayload: message), frame.isStereo, let pcm = try? decoders.decodeChannels(frame.packet, channels: 2), pcm.count == 2 else {
            unreadable += 1
            continue
        }
        let number = Int(frame.sequence ?? 0)
        if let next, number > next {
            missing += number - next
            for c in 0...1 { sound[c] += [Int16](repeating: 0, count: (number - next) * pcm[c].count) }
        }
        next = number + 1
        for c in 0...1 { sound[c] += pcm[c] }
    }
    var wav = Data()
    func put(_ text: String) { wav.append(contentsOf: text.utf8) }
    func put<T: FixedWidthInteger>(_ value: T) { withUnsafeBytes(of: value.littleEndian) { wav.append(contentsOf: $0) } }
    let length = min(sound[0].count, sound[1].count)
    put("RIFF"); put(UInt32(36 + 4 * length)); put("WAVEfmt "); put(UInt32(16)); put(UInt16(1)); put(UInt16(2))
    put(UInt32(16000)); put(UInt32(64000)); put(UInt16(4)); put(UInt16(16)); put("data"); put(UInt32(4 * length))
    for i in 0..<length { put(sound[0][i]); put(sound[1][i]) }
    let target = URL(fileURLWithPath: path).deletingPathExtension().appendingPathExtension("wav")
    try wav.write(to: target)
    let level = sound.map { s in 10 * log10(s.reduce(1e-9) { $0 + Double($1) * Double($1) } / Double(max(s.count, 1)) / 32768 / 32768) }
    print(String(format: "%@: %d messages, %d unreadable, %d missing, %.1f s, bone %.1f dBFS, array %.1f dBFS", target.lastPathComponent, count, unreadable, missing,
                 Double(length) / 16000, level[0], level[1]))
}
