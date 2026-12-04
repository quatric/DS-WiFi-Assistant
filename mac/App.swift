// DS-WiFi-Assistant window: runs the bundled ds-wifi-assistant tool with admin rights and shows its output.
import SwiftUI

@main
struct DSWiFiAssistantApp: App {
    @StateObject private var hotspot = Hotspot()

    var body: some Scene {
        WindowGroup("DS-WiFi-Assistant") {
            ContentView().environmentObject(hotspot)
                .onReceive(NotificationCenter.default.publisher(for: NSApplication.willTerminateNotification)) { _ in
                    hotspot.stop()
                }
        }
        .windowResizability(.contentSize)
    }
}

final class Hotspot: ObservableObject {
    @Published var running = false
    @Published var output = ""
    private var process: Process?
    private var timer: Timer?
    private let dir = FileManager.default.temporaryDirectory.appendingPathComponent("ds-wifi-assistant-\(getpid())")
    private var heartbeat: URL { dir.appendingPathComponent("heartbeat") }
    private var logFile: URL { dir.appendingPathComponent("log.txt") }

    // Each argument goes through AppleScript's `quoted form of`, so names with spaces or quotes are safe.
    private let script = """
        on run argv
            set cmd to ""
            repeat with i from 2 to count of argv
                set cmd to cmd & quoted form of (item i of argv) & " "
            end repeat
            do shell script cmd & "> " & quoted form of (item 1 of argv) & " 2>&1" with administrator privileges
        end run
        """

    func start(ssid: String, channel: Int, dns: String) {
        let fm = FileManager.default
        try? fm.createDirectory(at: dir, withIntermediateDirectories: true)
        fm.createFile(atPath: heartbeat.path, contents: nil)
        fm.createFile(atPath: logFile.path, contents: nil)
        guard let tool = Bundle.main.path(forResource: "ds-wifi-assistant", ofType: nil) else {
            output = "The ds-wifi-assistant tool is missing from the app."
            return
        }
        var args = [tool, "--ssid", ssid, "--channel", String(channel), "--heartbeat", heartbeat.path]
        if !dns.isEmpty { args += ["--dns", dns] }

        let p = Process()
        p.executableURL = URL(fileURLWithPath: "/usr/bin/osascript")
        p.arguments = ["-e", script, logFile.path] + args
        let errors = Pipe()
        p.standardError = errors
        p.terminationHandler = { _ in
            let err = String(data: errors.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
            DispatchQueue.main.async { self.finished(cancelled: err.contains("-128")) }
        }
        do { try p.run() } catch { output = "Couldn't start: \(error.localizedDescription)"; return }
        process = p
        running = true
        output = "Waiting for your password..."
        timer = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [weak self] _ in self?.tick() }
    }

    func stop() {
        try? FileManager.default.removeItem(at: heartbeat)  // the tool notices within 2 seconds and cleans up
    }

    private func tick() {
        try? FileManager.default.setAttributes([.modificationDate: Date()], ofItemAtPath: heartbeat.path)
        if let text = try? String(contentsOf: logFile, encoding: .utf8), !text.isEmpty { output = text }
    }

    private func finished(cancelled: Bool) {
        timer?.invalidate()
        tick()
        if cancelled { output = "Cancelled." }
        running = false
        process = nil
        try? FileManager.default.removeItem(at: dir)
    }
}

struct ContentView: View {
    @EnvironmentObject private var hotspot: Hotspot
    @AppStorage("ssid") private var ssid = "DS-Online"
    @AppStorage("channel") private var channel = 6
    @AppStorage("dns") private var dns = "95.217.72.119"  // YAWFC

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Form {
                TextField("Network name", text: $ssid)
                Picker("Channel", selection: $channel) {
                    ForEach(1...11, id: \.self) { Text("\($0)").tag($0) }
                }
                TextField("DNS server", text: $dns, prompt: Text("95.217.72.119"))
            }
            .disabled(hotspot.running)

            Text("Your Mac's internet must come from Ethernet or an iPhone over USB. The network is open: anyone nearby can join while it's on.")
                .font(.callout).foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)

            Button(hotspot.running ? "Stop Hotspot" : "Start Hotspot") {
                if hotspot.running { hotspot.stop() } else { hotspot.start(ssid: ssid, channel: channel, dns: dns) }
            }
            .keyboardShortcut(.defaultAction)
            .controlSize(.large)
            .frame(maxWidth: .infinity)

            ScrollView {
                Text(hotspot.output.isEmpty ? "Not running." : hotspot.output)
                    .font(.system(.caption, design: .monospaced))
                    .textSelection(.enabled)
                    .frame(maxWidth: .infinity, alignment: .leading)
            }
            .frame(height: 120)
            .padding(6)
            .background(.quaternary.opacity(0.5), in: RoundedRectangle(cornerRadius: 6))
            .accessibilityLabel("Status")
        }
        .padding(20)
        .frame(width: 400)
    }
}
