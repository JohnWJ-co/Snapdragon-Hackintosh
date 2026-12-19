// SPDX-License-Identifier: MIT
// Generate a local fixture once, then use the identical PNG for both builds.
import AppKit
import Foundation
import VisionKit

let args = CommandLine.arguments
func fail(_ message: String) -> Never {
    FileHandle.standardError.write(Data((message + "\n").utf8))
    exit(1)
}
if args.count == 3 && args[1] == "--sample" {
    let image = NSImage(size: NSSize(width: 1400, height: 760))
    image.lockFocus()
    NSColor.white.setFill()
    NSRect(origin: .zero, size: image.size).fill()
    let lines = ["Snapdragon X Elite   2026", "Live Text    中英文识别测试", "Yoga Slim 7x   Hexagon v73",
                 "会议时间   12 月 18 日  10:30", "Meeting room   A 103", "请携带电脑和充电器"]
    for (i, line) in lines.enumerated() {
        (line as NSString).draw(at: NSPoint(x: 72, y: CGFloat(630 - i * 108)), withAttributes: [
            .font: NSFont.systemFont(ofSize: 52), .foregroundColor: NSColor.black])
    }
    image.unlockFocus()
    guard let data = image.tiffRepresentation, let bitmap = NSBitmapImageRep(data: data),
          let png = bitmap.representation(using: .png, properties: [:]) else { fail("PNG failed") }
    try png.write(to: URL(fileURLWithPath: args[2]), options: .withoutOverwriting)
    exit(0)
}
guard args.count == 4, let image = NSImage(contentsOfFile: args[1]),
      let count = Int(args[2]), count > 0 else { fail("live-text image.png iterations reference.txt") }
let reference = URL(fileURLWithPath: args[3])
let expected = FileManager.default.fileExists(atPath: reference.path) ? try Data(contentsOf: reference) : nil
if expected == nil && count != 1 { fail("Record a one-run reference first") }
Task { @MainActor in
    let analyzer = ImageAnalyzer()
    let config = ImageAnalyzer.Configuration([.text])
    for _ in 0..<count {
        let start = DispatchTime.now().uptimeNanoseconds
        do {
            let result = try await analyzer.analyze(image, orientation: .up, configuration: config)
            let ms = Double(DispatchTime.now().uptimeNanoseconds - start) / 1e6
            guard result.hasResults(for: .text), !result.transcript.isEmpty else { fail("No text") }
            let bytes = Data(result.transcript.utf8)
            if let expected {
                guard bytes == expected else { fail("Transcript mismatch") }
            } else {
                try bytes.write(to: reference, options: .withoutOverwriting)
            }
            print(ms)
        } catch { fail(String(describing: error)) }
    }
    exit(0)
}
RunLoop.main.run()
