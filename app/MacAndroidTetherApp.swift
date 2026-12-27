import SwiftUI
import AppKit

// MARK: - Android Logo Vector Icon

func makeMenuBarAndroidImage() -> NSImage {
    let size = NSSize(width: 18, height: 18)
    let image = NSImage(size: size, flipped: false) { rect in
        guard let cg = NSGraphicsContext.current?.cgContext else { return false }
        let s = rect.width
        cg.setFillColor(NSColor.black.cgColor)
        cg.setStrokeColor(NSColor.black.cgColor)

        // Antennae
        cg.setLineCap(.round)
        cg.setLineWidth(1.5)
        cg.move(to: CGPoint(x: s * 0.34, y: s * 0.56))
        cg.addLine(to: CGPoint(x: s * 0.23, y: s * 0.80))
        cg.strokePath()
        cg.move(to: CGPoint(x: s * 0.66, y: s * 0.56))
        cg.addLine(to: CGPoint(x: s * 0.77, y: s * 0.80))
        cg.strokePath()

        // Android dome head
        let cx = s * 0.50
        let baseY = s * 0.26
        let r = s * 0.36
        cg.beginPath()
        cg.addArc(center: CGPoint(x: cx, y: baseY), radius: r, startAngle: 0, endAngle: .pi, clockwise: false)
        cg.closePath()
        cg.fillPath()

        // Clear eyes
        cg.setBlendMode(.clear)
        let eyeR: CGFloat = 1.25
        let eyeY = baseY + r * 0.44
        cg.fillEllipse(in: CGRect(x: cx - r * 0.42 - eyeR, y: eyeY - eyeR, width: eyeR * 2, height: eyeR * 2))
        cg.fillEllipse(in: CGRect(x: cx + r * 0.42 - eyeR, y: eyeY - eyeR, width: eyeR * 2, height: eyeR * 2))
        cg.setBlendMode(.normal)

        return true
    }
    image.isTemplate = true
    return image
}

struct AndroidLogoBadge: View {
    var color: Color = Color(red: 0.239, green: 0.863, blue: 0.518) // #3DDC84
    var size: CGFloat = 24

    var body: some View {
        Canvas { context, canvasSize in
            let s = min(canvasSize.width, canvasSize.height)
            let cx = s * 0.50
            let baseY = s * 0.74
            let r = s * 0.36

            // Antennae
            var leftAnt = Path()
            leftAnt.move(to: CGPoint(x: s * 0.34, y: s * 0.44))
            leftAnt.addLine(to: CGPoint(x: s * 0.22, y: s * 0.20))
            context.stroke(leftAnt, with: .color(color), style: StrokeStyle(lineWidth: max(1.6, s * 0.085), lineCap: .round))

            var rightAnt = Path()
            rightAnt.move(to: CGPoint(x: s * 0.66, y: s * 0.44))
            rightAnt.addLine(to: CGPoint(x: s * 0.78, y: s * 0.20))
            context.stroke(rightAnt, with: .color(color), style: StrokeStyle(lineWidth: max(1.6, s * 0.085), lineCap: .round))

            // Dome head
            var dome = Path()
            dome.addArc(center: CGPoint(x: cx, y: baseY), radius: r, startAngle: .degrees(180), endAngle: .degrees(0), clockwise: false)
            dome.closeSubpath()
            context.fill(dome, with: .color(color))

            // Eyes
            let eyeR = max(1.2, s * 0.065)
            let eyeY = baseY - r * 0.45
            let leftEye = Path(ellipseIn: CGRect(x: cx - r * 0.42 - eyeR, y: eyeY - eyeR, width: eyeR * 2, height: eyeR * 2))
            let rightEye = Path(ellipseIn: CGRect(x: cx + r * 0.42 - eyeR, y: eyeY - eyeR, width: eyeR * 2, height: eyeR * 2))
            context.blendMode = .destinationOut
            context.fill(leftEye, with: .color(.black))
            context.fill(rightEye, with: .color(.black))
        }
        .compositingGroup()
        .frame(width: size, height: size)
    }
}

// MARK: - Data Models

struct EngineStatus: Codable {
    var state: String
    var device: String
    var iface: String
    var ip: String
    var gateway: String
    var dns: String
    var mtu: UInt32
    var uptime_sec: UInt64
    var rx_bytes: UInt64
    var tx_bytes: UInt64
    var rx_packets: UInt64
    var tx_packets: UInt64
    var rx_bps: UInt64
    var tx_bps: UInt64
    var message: String

    static let idle = EngineStatus(
        state: "stopped",
        device: "",
        iface: "",
        ip: "",
        gateway: "",
        dns: "",
        mtu: 0,
        uptime_sec: 0,
        rx_bytes: 0,
        tx_bytes: 0,
        rx_packets: 0,
        tx_packets: 0,
        rx_bps: 0,
        tx_bps: 0,
        message: "Plug in your Android phone and enable USB Tethering."
    )
}

struct UsbDeviceInfo: Codable, Identifiable {
    var id: String { "\(vid):\(pid):\(name)" }
    var vid: String
    var pid: String
    var name: String
    var rndis: Bool
    var ncm: Bool
}

// MARK: - Controller

@MainActor
final class TetherController: ObservableObject {
    @Published var status: EngineStatus = .idle
    @Published var devices: [UsbDeviceInfo] = []
    @Published var isRunning: Bool = false
    @Published var manageDNS: Bool = true
    @Published var lastError: String? = nil

    private let statusFilePath = "/tmp/mac_android_tether_status.jsonl"
    private let pidFilePath = "/tmp/mac_android_tether.pid"
    private var tailTimer: Timer?
    private var lastFileOffset: UInt64 = 0
    private var launchStartTime: Date?
    private var receivedAnyStatus = false

    private var engineURL: URL {
        let bundled = Bundle.main.bundleURL
            .appendingPathComponent("Contents/Resources/rndis_tether")
        if FileManager.default.isExecutableFile(atPath: bundled.path) {
            return bundled
        }
        return URL(fileURLWithPath: "/usr/local/bin/rndis_tether")
    }

    init() {
        scanUSBDevices()
    }

    func scanUSBDevices() {
        let url = engineURL
        guard FileManager.default.isExecutableFile(atPath: url.path) else {
            lastError = "Engine binary not found at \(url.path)"
            return
        }

        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let proc = Process()
            proc.executableURL = url
            proc.arguments = ["--list", "--json-status"]
            let pipe = Pipe()
            proc.standardOutput = pipe
            proc.standardError = Pipe()

            var parsed: [UsbDeviceInfo] = []
            do {
                try proc.run()
                proc.waitUntilExit()
                let data = pipe.fileHandleForReading.readDataToEndOfFile()
                if let text = String(data: data, encoding: .utf8) {
                    let decoder = JSONDecoder()
                    for line in text.split(separator: "\n") {
                        if let d = line.data(using: .utf8),
                           let info = try? decoder.decode(UsbDeviceInfo.self, from: d) {
                            parsed.append(info)
                        }
                    }
                }
            } catch {
                // Keep empty list on error
            }

            DispatchQueue.main.async {
                self?.devices = parsed
            }
        }
    }

    func refreshConnection() {
        lastError = nil
        scanUSBDevices()
        guard isRunning,
              let pidText = try? String(contentsOfFile: pidFilePath, encoding: .utf8)
                  .trimmingCharacters(in: .whitespacesAndNewlines),
              let pid = Int(pidText), pid > 0 else {
            return
        }

        status = EngineStatus(
            state: "reconnecting",
            device: status.device,
            iface: "",
            ip: "",
            gateway: "",
            dns: "",
            mtu: 0,
            uptime_sec: 0,
            rx_bytes: 0,
            tx_bytes: 0,
            rx_packets: 0,
            tx_packets: 0,
            rx_bps: 0,
            tx_bps: 0,
            message: "Refreshing USB RNDIS link..."
        )

        let scriptSource = "do shell script \"kill -USR1 \(pid) 2>/dev/null || true\" with administrator privileges"
        DispatchQueue.global(qos: .userInitiated).async {
            let proc = Process()
            proc.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
            proc.arguments = ["-e", scriptSource]
            proc.standardOutput = Pipe()
            proc.standardError = Pipe()
            try? proc.run()
            proc.waitUntilExit()
        }
    }

    func startTethering() {
        guard !isRunning else { return }
        let url = engineURL
        guard FileManager.default.isExecutableFile(atPath: url.path) else {
            lastError = "Engine binary not found at \(url.path)"
            return
        }

        lastError = nil
        receivedAnyStatus = false
        launchStartTime = Date()
        status = EngineStatus(
            state: "connecting",
            device: "",
            iface: "",
            ip: "",
            gateway: "",
            dns: "",
            mtu: 0,
            uptime_sec: 0,
            rx_bytes: 0,
            tx_bytes: 0,
            rx_packets: 0,
            tx_packets: 0,
            rx_bps: 0,
            tx_bps: 0,
            message: "Requesting administrator permission to start USB bridge..."
        )

        // Prepare fresh status file
        try? FileManager.default.removeItem(atPath: statusFilePath)
        FileManager.default.createFile(atPath: statusFilePath, contents: Data(), attributes: nil)
        lastFileOffset = 0

        let dnsFlag = manageDNS ? "" : " --no-dns"
        let escapedBin = url.path.replacingOccurrences(of: "'", with: "'\\''")
        // Do NOT use nohup here — inside macOS osascript `do shell script`, nohup fails with
        // "can't detach from console: No such process". Redirecting stdin/stdout/stderr with `&`
        // detaches cleanly and returns immediately.
        let cmd = "pkill -TERM -x rndis_tether 2>/dev/null || true; sleep 1; pkill -KILL -x rndis_tether 2>/dev/null || true; sleep 0.2; '\(escapedBin)' --json-status\(dnsFlag) </dev/null >'\(statusFilePath)' 2>&1 & echo $! >'\(pidFilePath)'"
        let appleScript = "do shell script \"\(cmd.replacingOccurrences(of: "\\", with: "\\\\").replacingOccurrences(of: "\"", with: "\\\""))\" with administrator privileges"

        isRunning = true
        startTailingStatus()

        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let proc = Process()
            proc.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
            proc.arguments = ["-e", appleScript]
            let errPipe = Pipe()
            proc.standardOutput = Pipe()
            proc.standardError = errPipe

            do {
                try proc.run()
                proc.waitUntilExit()
                if proc.terminationStatus != 0 {
                    let errData = errPipe.fileHandleForReading.readDataToEndOfFile()
                    let msg = String(data: errData, encoding: .utf8)?
                        .trimmingCharacters(in: .whitespacesAndNewlines) ?? "Administrator prompt cancelled or failed."
                    DispatchQueue.main.async {
                        self?.stopTailingStatus()
                        self?.isRunning = false
                        self?.status = .idle
                        self?.lastError = msg
                    }
                } else {
                    DispatchQueue.main.async {
                        self?.launchStartTime = Date()
                    }
                }
            } catch {
                DispatchQueue.main.async {
                    self?.stopTailingStatus()
                    self?.isRunning = false
                    self?.status = .idle
                    self?.lastError = error.localizedDescription
                }
            }
        }
    }

    func stopTethering() {
        stopTailingStatus()
        let scriptSource = "do shell script \"pkill -TERM -x rndis_tether 2>/dev/null || true; sleep 1; pkill -KILL -x rndis_tether 2>/dev/null || true\" with administrator privileges"
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let proc = Process()
            proc.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
            proc.arguments = ["-e", scriptSource]
            proc.standardOutput = Pipe()
            proc.standardError = Pipe()
            try? proc.run()
            proc.waitUntilExit()
            DispatchQueue.main.async {
                self?.isRunning = false
                self?.status = .idle
            }
        }
    }

    private func startTailingStatus() {
        tailTimer?.invalidate()
        tailTimer = Timer.scheduledTimer(withTimeInterval: 0.4, repeats: true) { [weak self] _ in
            Task { @MainActor in
                self?.readNewStatusLines()
            }
        }
    }

    private func stopTailingStatus() {
        tailTimer?.invalidate()
        tailTimer = nil
    }

    private func readNewStatusLines() {
        if let handle = FileHandle(forReadingAtPath: statusFilePath) {
            defer { try? handle.close() }
            let endOffset = (try? handle.seekToEnd()) ?? 0
            if endOffset > lastFileOffset {
                try? handle.seek(toOffset: lastFileOffset)
                let data = handle.readDataToEndOfFile()
                lastFileOffset = endOffset

                if let text = String(data: data, encoding: .utf8) {
                    let decoder = JSONDecoder()
                    for rawLine in text.split(separator: "\n") {
                        let line = String(rawLine).trimmingCharacters(in: .whitespacesAndNewlines)
                        guard !line.isEmpty else { continue }
                        if let lineData = line.data(using: .utf8),
                           let parsed = try? decoder.decode(EngineStatus.self, from: lineData) {
                            receivedAnyStatus = true
                            status = parsed
                            if parsed.state == "stopped" || parsed.state == "error" {
                                isRunning = false
                                if parsed.state == "error" {
                                    lastError = parsed.message
                                }
                                stopTailingStatus()
                            }
                        } else if !receivedAnyStatus {
                            // Surface any unexpected stderr line immediately instead of hanging
                            lastError = line
                            isRunning = false
                            status = .idle
                            stopTailingStatus()
                        }
                    }
                }
            }
        }

        // Watchdog: if engine produced nothing 10s after start, report clearly
        if isRunning && !receivedAnyStatus,
           let started = launchStartTime,
           Date().timeIntervalSince(started) > 10.0 {
            lastError = "Engine did not respond after 10s. Check USB cable and try again."
            isRunning = false
            status = .idle
            stopTailingStatus()
        }
    }

    // MARK: - Formatters

    static func formatMbps(_ bytesPerSec: UInt64) -> String {
        let mbps = Double(bytesPerSec) * 8.0 / 1_000_000.0
        return String(format: "%.2f Mbps", mbps)
    }

    static func formatBytes(_ bytes: UInt64) -> String {
        if bytes < 1024 * 1024 {
            let kb = Double(bytes) / 1024.0
            return String(format: "%.0f KB", kb)
        }
        let mb = Double(bytes) / (1024.0 * 1024.0)
        if mb >= 1024.0 {
            return String(format: "%.2f GB", mb / 1024.0)
        }
        return String(format: "%.2f MB", mb)
    }

    static func formatUptime(_ sec: UInt64) -> String {
        let h = sec / 3600
        let m = (sec % 3600) / 60
        let s = sec % 60
        if h > 0 { return String(format: "%dh %02dm %02ds", h, m, s) }
        return String(format: "%02dm %02ds", m, s)
    }
}

// MARK: - SwiftUI Menu Bar View

struct TetherPopoverView: View {
    @ObservedObject var controller: TetherController

    private var statusColor: Color {
        switch controller.status.state {
        case "connected": return Color(red: 0.239, green: 0.863, blue: 0.518)
        case "scanning", "connecting", "dhcp", "reconnecting": return .orange
        case "error": return .red
        default: return .secondary
        }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            // Header with Android logo
            HStack(spacing: 10) {
                AndroidLogoBadge(color: statusColor, size: 28)
                VStack(alignment: .leading, spacing: 1) {
                    Text("MacAndroidTether")
                        .font(.headline)
                    HStack(spacing: 5) {
                        Circle()
                            .fill(statusColor)
                            .frame(width: 7, height: 7)
                        Text(controller.status.state.capitalized)
                            .font(.caption)
                            .foregroundColor(.secondary)
                    }
                }
                Spacer()
                Button(action: { controller.refreshConnection() }) {
                    Image(systemName: "arrow.clockwise")
                }
                .buttonStyle(.borderless)
                .help(controller.isRunning ? "Reconnect USB RNDIS link" : "Rescan USB devices")
            }

            Divider()

            // Live stats when connected
            if controller.status.state == "connected" {
                VStack(alignment: .leading, spacing: 6) {
                    HStack {
                        StatBadge(label: "Download", value: TetherController.formatMbps(controller.status.rx_bps), icon: "arrow.down.circle.fill", color: .blue)
                        Spacer()
                        StatBadge(label: "Upload", value: TetherController.formatMbps(controller.status.tx_bps), icon: "arrow.up.circle.fill", color: .purple)
                    }
                    // Session Data Used card
                    let totalBytes = controller.status.rx_bytes + controller.status.tx_bytes
                    HStack {
                        VStack(alignment: .leading, spacing: 2) {
                            Text("Session Data Used")
                                .font(.caption2)
                                .foregroundColor(.secondary)
                            Text(TetherController.formatBytes(totalBytes))
                                .font(.system(.subheadline, design: .monospaced).weight(.bold))
                                .foregroundColor(Color(red: 0.239, green: 0.863, blue: 0.518))
                        }
                        Spacer()
                        VStack(alignment: .trailing, spacing: 2) {
                            Text("↓ \(TetherController.formatBytes(controller.status.rx_bytes))")
                                .font(.system(.caption2, design: .monospaced))
                                .foregroundColor(.blue)
                            Text("↑ \(TetherController.formatBytes(controller.status.tx_bytes))")
                                .font(.system(.caption2, design: .monospaced))
                                .foregroundColor(.purple)
                        }
                    }
                    .padding(.horizontal, 10)
                    .padding(.vertical, 8)
                    .background(Color.primary.opacity(0.06))
                    .cornerRadius(8)

                    Divider()
                    DetailRow(label: "Device", value: controller.status.device)
                    DetailRow(label: "Interface", value: controller.status.iface)
                    DetailRow(label: "IP Address", value: controller.status.ip)
                    DetailRow(label: "Gateway", value: controller.status.gateway)
                    DetailRow(label: "Uptime", value: TetherController.formatUptime(controller.status.uptime_sec))
                }
            } else {
                Text(controller.status.message)
                    .font(.caption)
                    .foregroundColor(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }

            if let err = controller.lastError {
                Text(err)
                    .font(.caption2)
                    .foregroundColor(.red)
                    .fixedSize(horizontal: false, vertical: true)
            }

            // Detected compatible phones
            let phones = controller.devices.filter { $0.rndis || $0.ncm }
            if !phones.isEmpty {
                VStack(alignment: .leading, spacing: 4) {
                    Text("Detected Tether Devices")
                        .font(.caption.weight(.semibold))
                        .foregroundColor(.secondary)
                    ForEach(phones) { dev in
                        HStack(spacing: 6) {
                            AndroidLogoBadge(color: Color(red: 0.239, green: 0.863, blue: 0.518), size: 16)
                            Text(dev.name)
                                .font(.caption)
                                .lineLimit(1)
                            Spacer()
                            Text(dev.ncm ? "NCM (Native)" : "RNDIS")
                                .font(.caption2.weight(.semibold))
                                .padding(.horizontal, 5)
                                .padding(.vertical, 2)
                                .background(dev.ncm ? Color.green.opacity(0.2) : Color.blue.opacity(0.2))
                                .cornerRadius(4)
                        }
                    }
                }
            }

            Divider()

            Toggle("Set DNS automatically (works with Wi-Fi off)", isOn: $controller.manageDNS)
                .font(.caption)
                .disabled(controller.isRunning)

            // Primary action
            HStack {
                if controller.isRunning {
                    Button(action: { controller.stopTethering() }) {
                        Label("Disconnect", systemImage: "stop.circle.fill")
                            .frame(maxWidth: .infinity)
                    }
                    .buttonStyle(.borderedProminent)
                    .tint(.red)
                } else {
                    Button(action: { controller.startTethering() }) {
                        Label("Start USB Tethering", systemImage: "play.circle.fill")
                            .frame(maxWidth: .infinity)
                    }
                    .buttonStyle(.borderedProminent)
                }

                Button("Quit") {
                    if controller.isRunning {
                        controller.stopTethering()
                    }
                    NSApp.terminate(nil)
                }
                .buttonStyle(.bordered)
            }
        }
        .padding(14)
        .frame(width: 320)
    }
}

struct StatBadge: View {
    let label: String
    let value: String
    let icon: String
    let color: Color

    var body: some View {
        HStack(spacing: 6) {
            Image(systemName: icon)
                .foregroundColor(color)
                .font(.title3)
            VStack(alignment: .leading, spacing: 1) {
                Text(label)
                    .font(.caption2)
                    .foregroundColor(.secondary)
                Text(value)
                    .font(.system(.caption, design: .monospaced).weight(.semibold))
            }
        }
    }
}

struct DetailRow: View {
    let label: String
    let value: String

    var body: some View {
        HStack {
            Text(label)
                .font(.caption)
                .foregroundColor(.secondary)
            Spacer()
            Text(value)
                .font(.system(.caption, design: .monospaced))
                .lineLimit(1)
        }
    }
}

// MARK: - App Entry Point

@main
struct MacAndroidTetherApp: App {
    @StateObject private var controller = TetherController()
    private let menuIcon = makeMenuBarAndroidImage()

    var body: some Scene {
        MenuBarExtra {
            TetherPopoverView(controller: controller)
        } label: {
            Image(nsImage: menuIcon)
        }
        .menuBarExtraStyle(.window)
    }
}
