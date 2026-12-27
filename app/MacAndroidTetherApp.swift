import SwiftUI
import AppKit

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

    func startTethering() {
        guard !isRunning else { return }
        let url = engineURL
        guard FileManager.default.isExecutableFile(atPath: url.path) else {
            lastError = "Engine binary not found at \(url.path)"
            return
        }

        lastError = nil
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
        try? "".write(toFile: statusFilePath, atomically: true, encoding: .utf8)
        lastFileOffset = 0

        let dnsFlag = manageDNS ? "" : " --no-dns"
        let escapedBin = url.path.replacingOccurrences(of: "'", with: "'\\''")
        let cmd = "nohup '\(escapedBin)' --json-status\(dnsFlag) > '\(statusFilePath)' 2>&1 & echo $! > '\(pidFilePath)'"
        let appleScript = "do shell script \"\(cmd.replacingOccurrences(of: "\\", with: "\\\\").replacingOccurrences(of: "\"", with: "\\\""))\" with administrator privileges"

        isRunning = true
        startTailingStatus()

        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            var errorDict: NSDictionary?
            if let script = NSAppleScript(source: appleScript) {
                script.executeAndReturnError(&errorDict)
            }
            if let err = errorDict {
                let msg = (err[NSAppleScript.errorMessage] as? String) ?? "Failed to launch engine."
                DispatchQueue.main.async {
                    self?.stopTailingStatus()
                    self?.isRunning = false
                    self?.status = .idle
                    self?.lastError = msg
                }
            }
        }
    }

    func stopTethering() {
        stopTailingStatus()
        guard let pidText = try? String(contentsOfFile: pidFilePath, encoding: .utf8)
            .trimmingCharacters(in: .whitespacesAndNewlines),
              let pid = Int(pidText), pid > 0 else {
            isRunning = false
            status = .idle
            return
        }

        let scriptSource = "do shell script \"kill -TERM \(pid) 2>/dev/null || true\" with administrator privileges"
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            var errorDict: NSDictionary?
            if let script = NSAppleScript(source: scriptSource) {
                script.executeAndReturnError(&errorDict)
            }
            DispatchQueue.main.async {
                self?.isRunning = false
                self?.status = .idle
            }
        }
    }

    private func startTailingStatus() {
        tailTimer?.invalidate()
        tailTimer = Timer.scheduledTimer(withTimeInterval: 0.5, repeats: true) { [weak self] _ in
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
        guard let handle = FileHandle(forReadingAtPath: statusFilePath) else { return }
        defer { try? handle.close() }

        let endOffset = (try? handle.seekToEnd()) ?? 0
        guard endOffset > lastFileOffset else { return }

        try? handle.seek(toOffset: lastFileOffset)
        let data = handle.readDataToEndOfFile()
        lastFileOffset = endOffset

        guard let text = String(data: data, encoding: .utf8) else { return }
        let decoder = JSONDecoder()
        for line in text.split(separator: "\n") {
            if let lineData = line.data(using: .utf8),
               let parsed = try? decoder.decode(EngineStatus.self, from: lineData) {
                status = parsed
                if parsed.state == "stopped" || parsed.state == "error" {
                    isRunning = false
                    if parsed.state == "error" {
                        lastError = parsed.message
                    }
                    stopTailingStatus()
                }
            }
        }
    }

    // MARK: - Formatters

    static func formatMbps(_ bytesPerSec: UInt64) -> String {
        let mbps = Double(bytesPerSec) * 8.0 / 1_000_000.0
        return String(format: "%.2f Mbps", mbps)
    }

    static func formatBytes(_ bytes: UInt64) -> String {
        let mb = Double(bytes) / (1024.0 * 1024.0)
        if mb >= 1024.0 {
            return String(format: "%.2f GB", mb / 1024.0)
        }
        return String(format: "%.1f MB", mb)
    }

    static func formatUptime(_ sec: UInt64) -> String {
        let h = sec / 3600
        let m = (sec % 3600) / 60
        let s = sec % 60
        if h > 0 { return String(format: "%dh %02dm %02ds", h, m, s) }
        return String(format: "%02dm %02ds", m, s)
    }

    var menuBarSymbol: String {
        switch status.state {
        case "connected":
            return "cable.connector.horizontal"
        case "scanning", "connecting", "dhcp", "reconnecting":
            return "antenna.radiowaves.left.and.right"
        case "error":
            return "exclamationmark.triangle"
        default:
            return "cable.connector"
        }
    }
}

// MARK: - SwiftUI Menu Bar View

struct TetherPopoverView: View {
    @ObservedObject var controller: TetherController

    private var statusColor: Color {
        switch controller.status.state {
        case "connected": return .green
        case "scanning", "connecting", "dhcp", "reconnecting": return .orange
        case "error": return .red
        default: return .secondary
        }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            // Header
            HStack {
                Image(systemName: "cable.connector.horizontal")
                    .font(.title3.weight(.semibold))
                    .foregroundColor(statusColor)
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
                Button(action: { controller.scanUSBDevices() }) {
                    Image(systemName: "arrow.clockwise")
                }
                .buttonStyle(.borderless)
                .help("Rescan USB devices")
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
                    Divider()
                    DetailRow(label: "Device", value: controller.status.device)
                    DetailRow(label: "Interface", value: controller.status.iface)
                    DetailRow(label: "IP Address", value: controller.status.ip)
                    DetailRow(label: "Gateway", value: controller.status.gateway)
                    DetailRow(label: "Transferred", value: "↓ \(TetherController.formatBytes(controller.status.rx_bytes))  ↑ \(TetherController.formatBytes(controller.status.tx_bytes))")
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
                        HStack {
                            Image(systemName: "iphone.gen1")
                                .font(.caption)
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

            Toggle("Set DNS automatically (Wi-Fi service)", isOn: $controller.manageDNS)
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

    var body: some Scene {
        MenuBarExtra("MacAndroidTether", systemImage: controller.menuBarSymbol) {
            TetherPopoverView(controller: controller)
        }
        .menuBarExtraStyle(.window)
    }
}
