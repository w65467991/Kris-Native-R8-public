// swift pages.swift PAGES.json FOLDER: draws the sentences of trial.py for the lens, one file NAME.gray each: 540 x 220 pixels, one
// byte a pixel, 0..15. A page is {"name":..,"lines":[..],"test":bool}. The first line is large, the others are smaller.
// "test" adds what the owner judges by eye: a frame on the outermost pixels, both corners named, 16 steps of grey.
import CoreGraphics
import CoreText
import Foundation

struct Page: Decodable { var name: String, lines: [String], test: Bool? }

let width = 540, height = 220
let pages = try JSONDecoder().decode([Page].self, from: Data(contentsOf: URL(fileURLWithPath: CommandLine.arguments[1])))
let folder = URL(fileURLWithPath: CommandLine.arguments[2])

for page in pages {
    var pixels = [UInt8](repeating: 0, count: width * height)
    let fits = pixels.withUnsafeMutableBytes { memory -> Bool in
        let context = CGContext(data: memory.baseAddress, width: width, height: height, bitsPerComponent: 8, bytesPerRow: width,
                                space: CGColorSpaceCreateDeviceGray(), bitmapInfo: CGImageAlphaInfo.none.rawValue)!
        var fits = true
        func write(_ text: String, _ size: CGFloat, x: CGFloat?, top: CGFloat) {
            let font = CTFontCreateWithName("PingFangSC-Semibold" as CFString, size, nil)
            let attributes = [kCTFontAttributeName: font, kCTForegroundColorAttributeName: CGColor(gray: 1, alpha: 1)] as CFDictionary
            let line = CTLineCreateWithAttributedString(CFAttributedStringCreate(nil, text as CFString, attributes)!)
            let wide = CTLineGetTypographicBounds(line, nil, nil, nil)
            if wide > CGFloat(width) - 20 { fits = false }
            context.textPosition = CGPoint(x: x ?? (CGFloat(width) - wide) / 2, y: CGFloat(height) - top - size)
            CTLineDraw(line, context)
        }
        let test = page.test ?? false
        for (i, text) in page.lines.enumerated() { write(text, i == 0 ? 32 : 24, x: nil, top: (test ? 46 : 52) + CGFloat(i == 0 ? 0 : 14 + 40 * i)) }
        guard test else { return fits }
        write("左", 22, x: 10, top: 8)
        write("右", 22, x: CGFloat(width) - 32, top: 8)
        context.setFillColor(gray: 1, alpha: 1)
        for edge in [CGRect(x: 0, y: 0, width: width, height: 2), CGRect(x: 0, y: height - 2, width: width, height: 2),
                     CGRect(x: 0, y: 0, width: 2, height: height), CGRect(x: width - 2, y: 0, width: 2, height: height)] { context.fill(edge) }
        for step in 0..<16 {
            context.setFillColor(gray: CGFloat(step) / 15, alpha: 1)
            context.fill(CGRect(x: 30 + step * 30, y: 10, width: 30, height: 20))
        }
        return fits
    }
    guard fits else { print("too wide for the lens:", page.lines); exit(1) }
    try Data(pixels.map { UInt8((Int($0) + 8) / 17) }).write(to: folder.appendingPathComponent(page.name + ".gray"))
}
