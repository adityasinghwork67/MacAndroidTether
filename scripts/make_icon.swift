import AppKit
import Foundation

// Renders a crisp vector Android logo macOS AppIcon.iconset
let args = CommandLine.arguments
guard args.count >= 2 else {
    fputs("Usage: make_icon <output.icns>\n", stderr)
    exit(1)
}
let outURL = URL(fileURLWithPath: args[1])
try FileManager.default.createDirectory(at: outURL.deletingLastPathComponent(), withIntermediateDirectories: true)

func drawIcon(size: Int) -> NSBitmapImageRep {
    let rep = NSBitmapImageRep(
        bitmapDataPlanes: nil,
        pixelsWide: size,
        pixelsHigh: size,
        bitsPerSample: 8,
        samplesPerPixel: 4,
        hasAlpha: true,
        isPlanar: false,
        colorSpaceName: .deviceRGB,
        bytesPerRow: 0,
        bitsPerPixel: 0
    )!
    rep.size = NSSize(width: size, height: size)

    NSGraphicsContext.saveGraphicsState()
    let ctx = NSGraphicsContext(bitmapImageRep: rep)!
    NSGraphicsContext.current = ctx
    let cg = ctx.cgContext
    let s = CGFloat(size)

    // macOS rounded squircle background (dark slate gradient)
    let pad = s * 0.08
    let rect = CGRect(x: pad, y: pad, width: s - 2 * pad, height: s - 2 * pad)
    let radius = rect.width * 0.22
    let bgPath = CGPath(roundedRect: rect, cornerWidth: radius, cornerHeight: radius, transform: nil)
    cg.saveGState()
    cg.addPath(bgPath)
    cg.clip()

    let colors = [
        NSColor(calibratedRed: 0.07, green: 0.14, blue: 0.13, alpha: 1.0).cgColor,
        NSColor(calibratedRed: 0.04, green: 0.09, blue: 0.08, alpha: 1.0).cgColor
    ] as CFArray
    let grad = CGGradient(colorsSpace: CGColorSpaceCreateDeviceRGB(), colors: colors, locations: [0.0, 1.0])!
    cg.drawLinearGradient(grad, start: CGPoint(x: s/2, y: s), end: CGPoint(x: s/2, y: 0), options: [])
    cg.restoreGState()

    // Subtle border glow
    cg.saveGState()
    cg.addPath(bgPath)
    cg.setStrokeColor(NSColor(calibratedRed: 0.24, green: 0.86, blue: 0.52, alpha: 0.35).cgColor)
    cg.setLineWidth(max(1.0, s * 0.015))
    cg.strokePath()
    cg.restoreGState()

    // Android green (#3DDC84)
    let androidGreen = NSColor(calibratedRed: 0.239, green: 0.863, blue: 0.518, alpha: 1.0).cgColor
    cg.setFillColor(androidGreen)
    cg.setStrokeColor(androidGreen)

    // Antennae
    cg.setLineCap(.round)
    cg.setLineWidth(s * 0.045)
    cg.move(to: CGPoint(x: s * 0.38, y: s * 0.62))
    cg.addLine(to: CGPoint(x: s * 0.30, y: s * 0.77))
    cg.strokePath()
    cg.move(to: CGPoint(x: s * 0.62, y: s * 0.62))
    cg.addLine(to: CGPoint(x: s * 0.70, y: s * 0.77))
    cg.strokePath()

    // Dome head
    let headCX = s * 0.50
    let headBaseY = s * 0.42
    let headR = s * 0.27
    cg.beginPath()
    cg.addArc(center: CGPoint(x: headCX, y: headBaseY), radius: headR, startAngle: 0, endAngle: .pi, clockwise: false)
    cg.closePath()
    cg.fillPath()

    // Eyes (cut out dark background)
    cg.setFillColor(NSColor(calibratedRed: 0.05, green: 0.11, blue: 0.10, alpha: 1.0).cgColor)
    let eyeR = s * 0.030
    let eyeY = headBaseY + headR * 0.46
    cg.fillEllipse(in: CGRect(x: headCX - headR * 0.44 - eyeR, y: eyeY - eyeR, width: eyeR * 2, height: eyeR * 2))
    cg.fillEllipse(in: CGRect(x: headCX + headR * 0.44 - eyeR, y: eyeY - eyeR, width: eyeR * 2, height: eyeR * 2))

    // Small rounded USB connector pill below the Android head
    let pillW = s * 0.42
    let pillH = s * 0.095
    let pillX = (s - pillW) / 2
    let pillY = s * 0.24
    cg.setFillColor(androidGreen)
    let pillPath = CGPath(roundedRect: CGRect(x: pillX, y: pillY, width: pillW, height: pillH),
                          cornerWidth: pillH / 2, cornerHeight: pillH / 2, transform: nil)
    cg.addPath(pillPath)
    cg.fillPath()

    // Subtle cable tail
    cg.setLineWidth(s * 0.04)
    cg.setLineCap(.round)
    cg.move(to: CGPoint(x: s * 0.50, y: pillY))
    cg.addLine(to: CGPoint(x: s * 0.50, y: s * 0.16))
    cg.strokePath()

    NSGraphicsContext.restoreGraphicsState()
    return rep
}

// Modern macOS ICNS PNG-backed icon chunks (icp4..ic10)
let chunks: [(String, Int)] = [
    ("icp4", 16),
    ("icp5", 32),
    ("ic11", 32),
    ("icp6", 64),
    ("ic12", 64),
    ("ic07", 128),
    ("ic13", 256),
    ("ic08", 256),
    ("ic14", 512),
    ("ic09", 512),
    ("ic10", 1024),
]

func appendBE32(_ data: inout Data, _ value: UInt32) {
    var be = value.bigEndian
    withUnsafeBytes(of: &be) { data.append(contentsOf: $0) }
}

var body = Data()
for (type, px) in chunks {
    let rep = drawIcon(size: px)
    let png = rep.representation(using: .png, properties: [:])!
    body.append(contentsOf: type.utf8)
    appendBE32(&body, UInt32(8 + png.count))
    body.append(png)
}

var icns = Data()
icns.append(contentsOf: "icns".utf8)
appendBE32(&icns, UInt32(8 + body.count))
icns.append(body)
try icns.write(to: outURL)
print("Generated \(outURL.path) (\(icns.count) bytes)")
