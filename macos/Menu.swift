import AppKit
import SwiftUI
import UserNotifications

private let cli = Bundle.main.bundleURL.appendingPathComponent("Contents/MacOS/git-collab")
private let runtime = URL(fileURLWithPath: "/tmp/collab-sessions-\(geteuid())")
private func field(_ dir: URL, _ name: String) -> String? {
    let fd = open(dir.appendingPathComponent(name).path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK)
    guard fd >= 0 else { return nil }
    defer { close(fd) }
    var s = stat()
    guard fstat(fd, &s) == 0, s.st_uid == geteuid(), s.st_mode & 0o170077 == 0o100000,
          s.st_size > 0, s.st_size < 8192 else { return nil }
    var bytes = [UInt8](repeating: 0, count: Int(s.st_size))
    guard read(fd, &bytes, Int(s.st_size)) == s.st_size else { return nil }
    return String(bytes: bytes, encoding: .utf8)
}

struct Session: Identifiable, Equatable {
    let id: URL
    let folder: URL
    let branch, state, route, peer, request, sync: String
    let paused, canInvite: Bool
    var label: String {
        if !request.isEmpty { return "Approval needed" }
        if paused { return "Paused" }
        if route != "" {
            let routeName = route == "direct" ? "Direct" : "Relay"
            return routeName + (sync == "acked" ? " · Synced" : " · Syncing")
        }
        if canInvite { return "Waiting for guest" }
        if state == "joining" { return "Connecting" }
        if state == "local" { return "Local only" }
        return peer.isEmpty ? "Invite closed" : "Disconnected"
    }
    static func readSync(_ folder: URL) -> String {
        let task = Process(), out = Pipe()
        task.executableURL = cli
        task.arguments = ["status"]
        task.currentDirectoryURL = folder
        task.standardOutput = out
        task.standardError = FileHandle.nullDevice
        do {
            try task.run()
            let status = String(decoding: out.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
            task.waitUntilExit()
            return status.contains(" sync=acked ") ? "acked" : ""
        } catch { return "" }
    }
    static func scan(visible: Bool) -> [Session] {
        var root = stat()
        guard lstat(runtime.path, &root) == 0, root.st_uid == geteuid(),
              root.st_mode & 0o170077 == 0o040000,
              let dirs = try? FileManager.default.contentsOfDirectory(at: runtime,
                    includingPropertiesForKeys: nil) else { return [] }
        return dirs.compactMap { dir -> Session? in
            let fd = open(dir.path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
            guard fd >= 0 else { return nil }
            defer { close(fd) }
            var meta = stat()
            guard fstat(fd, &meta) == 0, meta.st_uid == geteuid(), meta.st_mode & 0o077 == 0,
                  flock(fd, LOCK_SH | LOCK_NB) != 0, errno == EWOULDBLOCK,
                  let repo = field(dir, "repo"), repo.hasPrefix("/"),
                  stat(repo, &meta) == 0,
                  dir.lastPathComponent == String(format: "%llx-%llx", UInt64(UInt32(bitPattern: meta.st_dev)), meta.st_ino)
                  else { return nil }
            let git = URL(fileURLWithPath: repo)
            let folder = git.lastPathComponent == ".git" ? git.deletingLastPathComponent() : git
            let expires = field(dir,"invite")?.components(separatedBy: "#c1.").last?.split(separator: ".").first
            let route = field(dir,"route") ?? ""
            return Session(id: dir, folder: folder, branch: field(dir,"branch") ?? "",
                state: field(dir,"state") ?? "", route: route,
                peer: field(dir,"peer") ?? "", request: field(dir,"request") ?? "",
                sync: visible && !route.isEmpty ? readSync(folder) : "",
                paused: field(dir,"pause") != nil,
                canInvite: (Double(expires ?? "0") ?? 0) > Date().timeIntervalSince1970)
        }.sorted { $0.folder.path < $1.folder.path }
    }
}

final class Controller: NSObject, ObservableObject, NSApplicationDelegate, UNUserNotificationCenterDelegate {
    @Published var sessions = [Session]()
    @Published var message = ""
    @Published var busy = false
    let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
    let popup = NSPopover()
    private var timer: Timer?
    private var notified = Set<String>()
    private var scanning = false
    func applicationDidFinishLaunching(_ note: Notification) {
        item.button?.target = self
        item.button?.action = #selector(toggle)
        popup.behavior = .transient
        popup.contentViewController = NSHostingController(rootView: Panel(model: self))
        UNUserNotificationCenter.current().delegate = self
        paint()
        scan()
        timer = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [weak self] _ in self?.scan() }
    }
    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        show()
        return true
    }
    func application(_ application: NSApplication, open urls: [URL]) {
        guard let url = urls.first, url.scheme == "collab", url.host == "join",
              let fragment = url.fragment else { return }
        choose(link: "https://collab.heidi.codes/join#" + fragment)
    }
    func paint() {
        let pending = sessions.filter { !$0.request.isEmpty }.count
        let symbol = pending > 0 ? "person.badge.plus" : sessions.isEmpty ? "person.2" : "person.2.fill"
        item.button?.image = NSImage(systemSymbolName: symbol, accessibilityDescription: "Collab for Git")
            ?? NSImage(systemSymbolName: "person.2", accessibilityDescription: "Collab for Git")
        item.button?.title = pending > 0 ? " \(pending)!" : sessions.isEmpty ? "" : " \(sessions.count)"
        item.button?.toolTip = "Collab for Git"
    }
    func scan() {
        guard !scanning else { return }
        scanning = true
        let visible = popup.isShown
        DispatchQueue.global(qos: .utility).async {
            let now = Session.scan(visible: visible)
            DispatchQueue.main.async {
                self.scanning = false
                if self.sessions != now { self.sessions = now; self.paint() }
                for s in now where !s.request.isEmpty && self.notified.insert(s.request).inserted {
                    let n = UNMutableNotificationContent()
                    n.title = "Collab for Git"
                    n.body = "Review a collaboration request in the menu bar."
                    UNUserNotificationCenter.current().add(UNNotificationRequest(
                        identifier: String(s.request.prefix(32)), content: n, trigger: nil))
                }
            }
        }
    }
    func userNotificationCenter(_ center: UNUserNotificationCenter, didReceive response: UNNotificationResponse,
                                withCompletionHandler done: @escaping () -> Void) {
        DispatchQueue.main.async { self.show() }
        done()
    }
    func show() {
        guard let button = item.button else { return }
        popup.show(relativeTo: button.bounds, of: button, preferredEdge: .minY)
        scan()
    }
    @objc func toggle() { if popup.isShown { popup.performClose(nil) } else { show() } }
    func run(_ folder: URL, _ args: [String], input: String? = nil) {
        guard !busy else { return }
        busy = true
        message = ""
        DispatchQueue.global().async {
            let task = Process(), out = Pipe(), inputPipe = Pipe()
            task.executableURL = cli
            task.currentDirectoryURL = folder
            task.arguments = args
            task.standardInput = inputPipe
            task.standardOutput = out
            task.standardError = out
            var error = ""
            var output = ""
            do {
                try task.run()
                if let input { try inputPipe.fileHandleForWriting.write(contentsOf: Data((input + "\n").utf8)) }
                try inputPipe.fileHandleForWriting.close()
                let bytes = out.fileHandleForReading.readDataToEndOfFile()
                task.waitUntilExit()
                output = String(decoding: bytes, as: UTF8.self)
                if task.terminationStatus != 0 {
                    error = output.contains("#c1.") ? "Could not start session." : String(output.prefix(350))
                }
            } catch let failure { error = failure.localizedDescription }
            let result = (error, output.split(separator: "\n").first { $0.hasPrefix("http") }.map(String.init))
            DispatchQueue.main.async {
                self.busy = false
                self.message = result.0
                if result.0.isEmpty, let invite = result.1 {
                    NSPasteboard.general.clearContents()
                    NSPasteboard.general.setString(invite, forType: .string)
                    self.message = "Private invite copied"
                }
                self.scan()
                if !self.popup.isShown { self.show() }
            }
        }
    }
    func choose(link: String? = nil) {
        show()
        if let link, (!link.contains("/join#c1.") || link.utf8.count > 699 ||
                      link.contains(where: { $0.isWhitespace }) ||
                      !(link.hasPrefix("https://") || link.hasPrefix("http://127.0.0.1:"))) {
            message = "Copy a valid invite link first."
            return
        }
        popup.performClose(nil)
        NSApp.activate(ignoringOtherApps: true)
        let picker = NSOpenPanel()
        picker.canChooseFiles = false
        picker.canChooseDirectories = true
        picker.prompt = link == nil ? "Start session" : "Join session"
        picker.message = "Choose an existing Git checkout"
        if picker.runModal() == .OK, let folder = picker.url {
            run(folder, link == nil ? ["start"] : ["join","-"], input: link)
        }
    }
}

struct Panel: View {
    @ObservedObject var model: Controller
    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            HStack {
                Image(systemName: "point.3.connected.trianglepath.dotted").font(.title2)
                Text("Collab for Git").font(.headline)
                Spacer()
                if model.busy { ProgressView().controlSize(.small) }
                Menu {
                    Button("Enable approval notifications") {
                        UNUserNotificationCenter.current().requestAuthorization(options: [.alert]) { ok, _ in
                            DispatchQueue.main.async {
                                model.message = ok ? "Notifications enabled" : "Check Notifications in System Settings."
                            }
                        }
                    }
                    Button("Quit menu bar app") { NSApp.terminate(nil) }
                } label: { Image(systemName: "ellipsis.circle") }.menuStyle(.borderlessButton).fixedSize()
            }
            if model.sessions.isEmpty {
                Divider()
                Text("No active sessions").font(.title3.bold())
                Text("Start from a Git checkout or join a teammate using a private link.").foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            } else {
                ScrollView {
                    VStack(spacing: 12) {
                        ForEach(model.sessions) { s in card(s) }
                    }
                }.frame(height: min(450, CGFloat(model.sessions.reduce(0) { $0 + ($1.request.isEmpty ? 126 : 220) })))
            }
            if !model.message.isEmpty {
                Text(model.message).font(.callout).textSelection(.enabled).fixedSize(horizontal: false, vertical: true)
            }
            HStack {
                Button("Start session…") { model.choose() }.buttonStyle(.borderedProminent)
                Button("Join from clipboard…") {
                    model.choose(link: NSPasteboard.general.string(forType: .string)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? "")
                }
            }.disabled(model.busy)
        }.padding(16).frame(width: 360)
    }
    func card(_ s: Session) -> some View {
        VStack(alignment: .leading, spacing: 9) {
            HStack {
                Button { NSWorkspace.shared.open(s.folder) } label: {
                    Label(s.folder.lastPathComponent, systemImage: "folder").font(.headline).lineLimit(1)
                }.buttonStyle(.plain).help(s.folder.path)
                Spacer()
                Text(s.branch).font(.caption.monospaced()).lineLimit(1).foregroundStyle(.secondary)
            }
            HStack {
                Circle().fill(s.paused || !s.request.isEmpty ? Color.orange : s.route.isEmpty ? .secondary : .green).frame(width: 8,height: 8)
                Text(s.label)
                Spacer()
                if !s.peer.isEmpty { Text(s.peer.prefix(10)).font(.caption.monospaced()).help(s.peer) }
            }
            if !s.request.isEmpty {
                let token = String(s.request.prefix(32))
                let key = s.request.split(separator: " ").first { $0.hasPrefix("key=") }?.dropFirst(4).prefix(64) ?? ""
                Text("Allow this peer to read history and edit files?").font(.callout.bold())
                Text(key).font(.caption.monospaced()).textSelection(.enabled).fixedSize(horizontal: false, vertical: true)
                HStack {
                    Button("Decline") { model.run(s.folder,["decline",token]) }
                    Button("Allow access") { model.run(s.folder,["approve",token]) }.buttonStyle(.borderedProminent)
                }
            } else {
                HStack {
                    if s.canInvite { Button("Copy invite") { model.run(s.folder,["invite"]) } }
                    if !s.route.isEmpty || s.paused {
                        Button(s.paused ? "Resume" : "Pause") { model.run(s.folder,[s.paused ? "resume" : "pause"]) }
                    }
                    Spacer()
                    Button("Stop", role: .destructive) { model.run(s.folder,["stop"]) }
                }
            }
        }.disabled(model.busy).padding(12).background(.quaternary.opacity(0.5),in: RoundedRectangle(cornerRadius: 12))
    }
}

let app = NSApplication.shared
let controller = Controller()
app.setActivationPolicy(.accessory)
app.delegate = controller
app.run()
