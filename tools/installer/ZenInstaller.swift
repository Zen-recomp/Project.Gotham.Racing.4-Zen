// Zen Installer: builds PGR4.app on this Mac from the player's own copy of the game.
// It runs mac/setup.sh (SDK, translation of the game's code, compile, app), shows the progress and keeps the Mac awake
// meanwhile. It holds no game files and downloads none.
// Built with Apple's Command Line Tools alone, so nothing here may need a macro plug-in of Xcode: no @State property
// wrapper of SwiftUI, no @Observable. The model is an ObservableObject. tools/release_check.sh looks for them.
import AppKit
import CryptoKit
import Darwin
import Foundation
import SwiftUI
import UniformTypeIdentifiers

private let accent = Color(red: 0.86, green: 0.16, blue: 0.19)
/// default.xex of the disc with media ID 5A381A4E, also in mac/setup.sh and the launcher.
private let gameSHA256 = "f9a411d8f1a1a3c38bd4a5ab509b40a9bf9c07338187c66c073f0493b89f423e"
/// The game's title update 2, default.xexp, also in mac/setup.sh and the launcher.
private let updateSHA256 = "7e7c672b542dc20d20bed72e27603335701a6eb9f243d2a8a2468bb966ee9401"

enum Stage: Int, CaseIterable {
    case mac, sdk, game, code, program, app

    var title: String {
        switch self {
        case .mac: return "Checking this Mac"
        case .sdk: return "Getting the ReXGlue SDK"
        case .game: return "Reading your game"
        case .code: return "Translating the game's code"
        case .program: return "Compiling the game"
        case .app: return "Making the app"
        }
    }

    /// The "== ..." headings mac/setup.sh prints.
    static func from(heading: String) -> Stage? { allCases.first { $0.title == heading } }
}

enum Phase: Equatable {
    case idle, running, failed(String), done
}

final class InstallerModel: ObservableObject {
    @Published var repoRoot: URL?
    @Published var isAppleSilicon = false
    @Published var hasCommandLineTools = false
    @Published var freeGB: Double = 0
    @Published var gameURL: URL?
    @Published var gameProblem: String?
    @Published var updateURL: URL?
    @Published var updateProblem: String?
    @Published var destination: URL = FileManager.default.homeDirectoryForCurrentUser
        .appendingPathComponent("Applications")
    @Published var phase: Phase = .idle
    @Published var stage: Stage = .mac
    @Published var log: [String] = []
    @Published var startedAt: Date?
    @Published var cleaned = ""

    /// As in mac/setup.sh: the build, and the disc's files when they still have to be copied out of an image.
    var neededGB: Double {
        let copy = FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Application Support/pgr4/game/default.xex")
        return gameIsImage && !FileManager.default.fileExists(atPath: copy.path) ? 9.8 : 2.7
    }
    @Published var gameIsImage = true
    private var process: Process?
    private var activity: NSObjectProtocol?
    private var partial = ""

    var appURL: URL { destination.appendingPathComponent("PGR4.app") }

    var ready: Bool {
        repoRoot != nil && isAppleSilicon && hasCommandLineTools && freeGB >= neededGB
            && gameURL != nil && gameProblem == nil && updateProblem == nil
    }

    /// Title update 2 is picked, in the game's folder, or kept by mac/setup.sh from an earlier build.
    @Published var updateIsHere = false

    private func lookForUpdate() {
        let kept = FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Application Support/pgr4/update/default.xexp")
        let beside = gameIsImage ? nil : gameURL?.appendingPathComponent("default.xexp")
        updateIsHere = [kept, beside].compactMap { $0 }.contains { Self.sum($0) == updateSHA256 }
    }

    private static func sum(_ url: URL) -> String? {
        guard let data = try? Data(contentsOf: url) else { return nil }
        return SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    }

    init() {
        if let txt = Bundle.main.url(forResource: "repo_root", withExtension: "txt"),
           let path = try? String(contentsOf: txt, encoding: .utf8).trimmingCharacters(in: .whitespacesAndNewlines),
           FileManager.default.fileExists(atPath: path + "/mac/setup.sh") {
            repoRoot = URL(fileURLWithPath: path)
        }
        checkMac()
        rememberLastTime()
        // Unattended use: "Zen Installer.app" --args --game /path/to/game.iso [--build]
        let args = CommandLine.arguments
        if let i = args.firstIndex(of: "--update"), i + 1 < args.count {
            setUpdate(URL(fileURLWithPath: (args[i + 1] as NSString).expandingTildeInPath))
        }
        if let i = args.firstIndex(of: "--game"), i + 1 < args.count {
            setGame(URL(fileURLWithPath: (args[i + 1] as NSString).expandingTildeInPath))
            if args.contains("--build") {
                DispatchQueue.main.async { [weak self] in self?.build() }
            }
        }
    }

    /// The app folder and the game of an earlier build, so that the install line also updates.
    private func rememberLastTime() {
        guard let root = repoRoot else { return }
        if let folder = try? String(contentsOf: root.appendingPathComponent("pgr4/out/app_folder.txt"), encoding: .utf8) {
            destination = URL(fileURLWithPath: folder.trimmingCharacters(in: .whitespacesAndNewlines))
        }
        let home = FileManager.default.homeDirectoryForCurrentUser.path
        for path in [root.path + "/pgr4/assets", home + "/Library/Application Support/pgr4/game"]
        where gameURL == nil && FileManager.default.fileExists(atPath: path + "/default.xex") {
            setGame(URL(fileURLWithPath: path).resolvingSymlinksInPath())
        }
    }

    static var logFileURL: URL {
        FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Library/Logs/Zen Installer.log")
    }

    private var logFile: FileHandle?

    func checkMac() {
        var sys = utsname()
        uname(&sys)
        let machine = withUnsafeBytes(of: &sys.machine) { raw in
            String(decoding: raw.prefix(while: { $0 != 0 }), as: UTF8.self)
        }
        isAppleSilicon = machine.hasPrefix("arm64")
        hasCommandLineTools = run("/usr/bin/xcode-select", ["-p"]) == 0 && run("/usr/bin/xcrun", ["--find", "swiftc"]) == 0
        let home = FileManager.default.homeDirectoryForCurrentUser
        if let values = try? home.resourceValues(forKeys: [.volumeAvailableCapacityKey]),
           let bytes = values.volumeAvailableCapacity {
            freeGB = Double(bytes) / 1_000_000_000
        }
    }

    private func run(_ tool: String, _ args: [String]) -> Int32 {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: tool)
        p.arguments = args
        p.standardOutput = FileHandle.nullDevice
        p.standardError = FileHandle.nullDevice
        do { try p.run() } catch { return -1 }
        p.waitUntilExit()
        return p.terminationStatus
    }

    func installCommandLineTools() {
        _ = run("/usr/bin/xcode-select", ["--install"])
    }

    func chooseGame() {
        let panel = NSOpenPanel()
        panel.title = "Choose your game"
        panel.message = "Your own copy of the game: a disc image (ISO), or the folder with default.xex."
        panel.canChooseFiles = true
        panel.canChooseDirectories = true
        panel.allowsMultipleSelection = false
        guard panel.runModal() == .OK, let url = panel.url else { return }
        setGame(url)
    }

    func setGame(_ url: URL) {
        var isDir: ObjCBool = false
        FileManager.default.fileExists(atPath: url.path, isDirectory: &isDir)
        let folder = url.lastPathComponent == "default.xex" ? url.deletingLastPathComponent() : url
        gameURL = isDir.boolValue ? url : folder
        gameIsImage = !isDir.boolValue && folder == url
        gameProblem = gameIsImage ? problem(image: url) : problem(folder: folder)
        lookForUpdate()
    }

    func chooseUpdate() {
        let panel = NSOpenPanel()
        panel.title = "Choose the title update"
        panel.message = "The game's title update 2: the file as an Xbox 360 stores it, or default.xexp with Pgr4TitleUpdate.bin beside it."
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        guard panel.runModal() == .OK, let url = panel.url else { return }
        setUpdate(url)
    }

    func setUpdate(_ url: URL) {
        updateURL = url
        updateProblem = Self.problem(update: url)
    }

    static func isPackage(_ url: URL) -> Bool {
        guard let file = try? FileHandle(forReadingFrom: url) else { return false }
        defer { try? file.close() }
        let mark = (try? file.read(upToCount: 4)) ?? Data()
        return ["LIVE", "PIRS", "CON "].contains { Data($0.utf8) == mark }
    }

    /// The header only, mac/setup.sh reads the rest (mac/launcher/dlc.cpp has the format).
    private static func problem(update url: URL) -> String? {
        guard isPackage(url) else {
            return sum(url) == updateSHA256 ? nil : "This is not title update 2 of the game."
        }
        guard let file = try? FileHandle(forReadingFrom: url) else { return "This file cannot be read." }
        defer { try? file.close() }
        guard let head = try? file.read(upToCount: 0x364), head.count == 0x364 else { return "This file is not complete." }
        func number(_ at: Int) -> UInt32 { head[at..<at + 4].reduce(0) { $0 << 8 | UInt32($1) } }
        guard number(0x344) == 0xB0000, number(0x360) == 0x4D5307F9 else { return "This is not a title update of PGR4." }
        return number(0x354) == 0x5A381A4E ? nil
            : String(format: "This update is for the disc with media ID %08X. The one for 5A381A4E is needed.", number(0x354))
    }

    /// Dropped on the window: the update is known by its contents.
    func take(_ url: URL) {
        if url.pathExtension.lowercased() == "xexp" || Self.isPackage(url) { setUpdate(url) } else { setGame(url) }
    }

    private func problem(folder: URL) -> String? {
        guard let data = try? Data(contentsOf: folder.appendingPathComponent("default.xex")) else {
            return "No default.xex in this folder. Choose the folder with the disc's files, or a disc image (ISO)."
        }
        let sum = SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
        return sum == gameSHA256 ? nil
            : "This is a different version of the game. The files of the disc with media ID 5A381A4E are needed (see the README)."
    }

    /// The places where the game's part of a disc image can start, as in mac/launcher/xiso.cpp.
    private func problem(image: URL) -> String? {
        guard let file = try? FileHandle(forReadingFrom: image) else { return "This file cannot be read." }
        defer { try? file.close() }
        let mark = Data("MICROSOFT*XBOX*MEDIA".utf8)
        for start: UInt64 in [0, 0xFD90000, 0x2080000, 0x18300000] {
            guard (try? file.seek(toOffset: start + 0x10000)) != nil else { continue }
            if let bytes = try? file.read(upToCount: mark.count), bytes == mark { return nil }
        }
        return "This is not an Xbox 360 disc image (ISO). The README lists what works."
    }

    func chooseDestination() {
        let panel = NSOpenPanel()
        panel.title = "Where should the app go?"
        panel.canChooseFiles = false
        panel.canChooseDirectories = true
        panel.canCreateDirectories = true
        panel.directoryURL = destination
        guard panel.runModal() == .OK, let url = panel.url else { return }
        destination = url
    }

    // MARK: Build

    func build() {
        guard ready, let root = repoRoot, let game = gameURL, phase != .running else { return }
        log = []
        partial = ""
        stage = .mac
        phase = .running
        startedAt = Date()
        let logURL = Self.logFileURL
        try? FileManager.default.createDirectory(at: logURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        FileManager.default.createFile(atPath: logURL.path, contents: nil)
        logFile = try? FileHandle(forWritingTo: logURL)
        activity = ProcessInfo.processInfo.beginActivity(
            options: [.userInitiated, .idleSystemSleepDisabled],
            reason: "Building PGR4")
        try? FileManager.default.createDirectory(at: destination, withIntermediateDirectories: true)
        cleaned = ""
        let setup = root.appendingPathComponent("mac/setup.sh").path
        let update = updateURL.map { ["--update", $0.path] } ?? []
        launch([setup, "--app-folder", destination.path] + update + [game.path], in: root) { [weak self] status in
            self?.finish(failure: status == 0 ? nil : "The build stopped (exit code \(status)). The log above says why.")
        }
    }

    /// After a finished build: the compiler's files. The app and the game's files stay.
    func cleanUp() {
        guard let root = repoRoot, phase == .done, process == nil else { return }
        launch([root.appendingPathComponent("mac/cleanup.sh").path], in: root) { [weak self] _ in
            self?.process = nil
            self?.cleaned = self?.log.last(where: { !$0.isEmpty }) ?? ""
        }
    }

    private func launch(_ args: [String], in dir: URL, then: @escaping (Int32) -> Void) {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: "/bin/bash")
        p.arguments = args
        p.currentDirectoryURL = dir
        let pipe = Pipe()
        p.standardOutput = pipe
        p.standardError = pipe
        p.standardInput = FileHandle.nullDevice
        pipe.fileHandleForReading.readabilityHandler = { [weak self] h in
            let data = h.availableData
            guard !data.isEmpty else { return }
            let text = String(decoding: data, as: UTF8.self)
            DispatchQueue.main.async { self?.append(text) }
        }
        p.terminationHandler = { proc in
            pipe.fileHandleForReading.readabilityHandler = nil
            let rest = pipe.fileHandleForReading.readDataToEndOfFile()
            DispatchQueue.main.async { [weak self] in
                self?.append(String(decoding: rest, as: UTF8.self) + "\n")
                then(proc.terminationStatus)
            }
        }
        do {
            try p.run()
            setpgid(p.processIdentifier, p.processIdentifier)  // so Cancel can stop the compilers it starts
            process = p
        } catch {
            finish(failure: "Could not start \(args.first ?? "the build"): \(error.localizedDescription)")
        }
    }

    private func append(_ text: String) {
        logFile?.write(Data(text.utf8))
        let joined = partial + text.replacingOccurrences(of: "\r", with: "\n")
        var lines = joined.components(separatedBy: "\n")
        partial = lines.removeLast()
        for line in lines {
            if line.hasPrefix("== "), let s = Stage.from(heading: String(line.dropFirst(3))) { stage = s }
            log.append(line)
        }
        if log.count > 4000 { log.removeFirst(log.count - 3000) }
    }

    private func finish(failure: String?) {
        process = nil
        logFile?.write(Data("\n== \(failure ?? "Done")\n".utf8))
        try? logFile?.close()
        logFile = nil
        if let a = activity { ProcessInfo.processInfo.endActivity(a); activity = nil }
        if let failure { phase = .failed(failure) } else { phase = .done }
    }

    func cancel() {
        guard let p = process, p.isRunning else { return }
        kill(-p.processIdentifier, SIGTERM)
        p.terminate()
    }

    func copyLog() {
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(log.joined(separator: "\n"), forType: .string)
    }

    func openGame() {
        NSWorkspace.shared.open(appURL)
    }
}

// MARK: - Views

struct CheckRow: View {
    let ok: Bool
    let title: String
    let detail: String

    var body: some View {
        HStack(alignment: .firstTextBaseline, spacing: 8) {
            Image(systemName: ok ? "checkmark.circle.fill" : "xmark.circle.fill")
                .foregroundStyle(ok ? Color.green : Color.red)
            VStack(alignment: .leading, spacing: 2) {
                Text(title)
                if !detail.isEmpty {
                    Text(detail).font(.caption).foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
        }
    }
}

struct InstallerView: View {
    @StateObject private var model = InstallerModel()

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            header
            if model.repoRoot == nil {
                Text("This installer was moved away from its folder. Open Install.command in the downloaded folder again.")
                    .foregroundStyle(.red)
            } else if model.phase == .idle {
                setupForm
            } else {
                progressView
            }
        }
        .padding(22)
        .frame(width: 620)
        .frame(minHeight: 560)
        .tint(accent)
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)) { _ in
            if model.phase == .idle { model.checkMac() }
        }
    }

    private var header: some View {
        HStack(spacing: 12) {
            ZStack {
                RoundedRectangle(cornerRadius: 10, style: .continuous).fill(accent.opacity(0.16))
                    .frame(width: 44, height: 44)
                Image(systemName: "flag.checkered").font(.title2).foregroundStyle(accent)
            }
            VStack(alignment: .leading, spacing: 2) {
                Text("Zen Recomp Installer").font(.title3.weight(.semibold))
                Text("Project Gotham Racing 4, built natively for this Mac from your own copy")
                    .font(.caption).foregroundStyle(.secondary)
            }
        }
    }

    private var setupForm: some View {
        VStack(alignment: .leading, spacing: 16) {
            GroupBox("1. This Mac") {
                VStack(alignment: .leading, spacing: 8) {
                    CheckRow(ok: model.isAppleSilicon, title: "Apple silicon (M1 or newer)",
                             detail: model.isAppleSilicon ? "" : "Intel Macs are not supported.")
                    HStack {
                        CheckRow(ok: model.hasCommandLineTools, title: "Apple's Command Line Tools",
                                 detail: model.hasCommandLineTools ? "" : "Apple's compilers. Install them, then come back here.")
                        Spacer()
                        if !model.hasCommandLineTools {
                            Button("Install") { model.installCommandLineTools() }
                        }
                    }
                    CheckRow(ok: model.freeGB >= model.neededGB,
                             title: String(format: "%.0f GB free", model.freeGB),
                             detail: model.freeGB >= model.neededGB ? "" : String(format: "%.1f GB are needed: the game's files and the build.", model.neededGB))
                    Button("Check again") { model.checkMac() }.controlSize(.small)
                }
                .frame(maxWidth: .infinity, alignment: .leading)
                .padding(6)
            }

            GroupBox("2. Your game") {
                VStack(alignment: .leading, spacing: 8) {
                    HStack {
                        Text(model.gameURL?.lastPathComponent ?? "No game chosen")
                            .foregroundStyle(model.gameURL == nil ? .secondary : .primary)
                            .lineLimit(1).truncationMode(.middle)
                        Spacer()
                        Button("Choose\u{2026}") { model.chooseGame() }
                    }
                    if let problem = model.gameProblem {
                        Text(problem).font(.caption).foregroundStyle(.red)
                            .fixedSize(horizontal: false, vertical: true)
                    } else {
                        Text("A disc image (ISO), or the folder with default.xex. The files of an ISO are copied to Application Support (6.2 GB).")
                            .font(.caption).foregroundStyle(.secondary)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                    Divider()
                    HStack {
                        Text(model.updateURL?.lastPathComponent ?? (model.updateIsHere ? "Title update 2 is here" : "Title update 2 (optional)"))
                            .foregroundStyle(model.updateURL == nil && !model.updateIsHere ? .secondary : .primary)
                            .lineLimit(1).truncationMode(.middle)
                        Spacer()
                        Button("Choose\u{2026}") { model.chooseUpdate() }
                    }
                    if let problem = model.updateProblem {
                        Text(problem).font(.caption).foregroundStyle(.red)
                            .fixedSize(horizontal: false, vertical: true)
                    } else {
                        Text("Only the Premium Challenge Pack needs it. The file as an Xbox 360 stores it. You can add it later.")
                            .font(.caption).foregroundStyle(.secondary)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }
                .frame(maxWidth: .infinity, alignment: .leading)
                .padding(6)
            }
            .onDrop(of: [.fileURL], isTargeted: nil) { providers in
                guard let item = providers.first else { return false }
                _ = item.loadObject(ofClass: URL.self) { url, _ in
                    if let url { DispatchQueue.main.async { model.take(url) } }
                }
                return true
            }

            GroupBox("3. Install") {
                VStack(alignment: .leading, spacing: 8) {
                    HStack {
                        Text(model.destination.path.replacingOccurrences(
                            of: FileManager.default.homeDirectoryForCurrentUser.path, with: "~"))
                            .lineLimit(1).truncationMode(.middle)
                        Spacer()
                        Button("Change\u{2026}") { model.chooseDestination() }
                    }
                    Text("The compiler's files stay, so that updates are quick. Free Up Space removes them when the build is done.")
                        .font(.caption).foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                    Text("Downloads the free ReXGlue SDK (34 MB), translates the game's code and compiles it. Your game stays on this Mac.")
                        .font(.caption).foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
                .frame(maxWidth: .infinity, alignment: .leading)
                .padding(6)
            }

            HStack {
                Spacer()
                Button {
                    model.build()
                } label: {
                    Label("Build PGR4", systemImage: "hammer.fill").frame(minWidth: 200)
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.large)
                .disabled(!model.ready)
                .keyboardShortcut(.defaultAction)
            }
        }
    }

    private var progressView: some View {
        VStack(alignment: .leading, spacing: 12) {
            VStack(alignment: .leading, spacing: 6) {
                ForEach(Stage.allCases, id: \.rawValue) { s in
                    HStack(spacing: 8) {
                        stageIcon(s).frame(width: 16)
                        Text(s.title)
                            .foregroundStyle(s.rawValue <= model.stage.rawValue || model.phase == .done ? .primary : .secondary)
                    }
                }
            }
            if let start = model.startedAt, model.phase == .running {
                TimelineView(.periodic(from: .now, by: 1)) { ctx in
                    let s = Int(ctx.date.timeIntervalSince(start))
                    Text(String(format: "Elapsed %d:%02d:%02d. Keep the Mac plugged in; it will not sleep while this runs.",
                                s / 3600, s / 60 % 60, s % 60))
                        .font(.caption).foregroundStyle(.secondary)
                }
            }
            logView
            HStack {
                switch model.phase {
                case .running:
                    Button("Cancel", role: .destructive) { model.cancel() }
                case .failed(let why):
                    Text(why).foregroundStyle(.red).fixedSize(horizontal: false, vertical: true)
                    Spacer()
                    Button("Copy log") { model.copyLog() }
                    Button("Back") { model.phase = .idle }
                case .done:
                    Text(model.cleaned.isEmpty ? "Done. PGR4 is in \(model.destination.lastPathComponent)." : model.cleaned)
                    Spacer()
                    if model.cleaned.isEmpty { Button("Free Up Space") { model.cleanUp() } }
                    Button("Show in Finder") { NSWorkspace.shared.activateFileViewerSelecting([model.appURL]) }
                    Button("Open Game") { model.openGame() }.buttonStyle(.borderedProminent)
                case .idle:
                    EmptyView()
                }
            }
        }
    }

    @ViewBuilder
    private func stageIcon(_ s: Stage) -> some View {
        if model.phase == .done || s.rawValue < model.stage.rawValue {
            Image(systemName: "checkmark.circle.fill").foregroundStyle(.green)
        } else if s == model.stage {
            if case .failed = model.phase {
                Image(systemName: "xmark.circle.fill").foregroundStyle(.red)
            } else {
                ProgressView().controlSize(.small)
            }
        } else {
            Image(systemName: "circle").foregroundStyle(.secondary)
        }
    }

    private var logView: some View {
        ScrollViewReader { proxy in
            ScrollView {
                LazyVStack(alignment: .leading, spacing: 0) {
                    ForEach(Array(model.log.suffix(600).enumerated()), id: \.offset) { i, line in
                        Text(line.isEmpty ? " " : line)
                            .font(.system(size: 10.5, design: .monospaced))
                            .textSelection(.enabled)
                            .id(i)
                    }
                }
                .frame(maxWidth: .infinity, alignment: .leading)
                .padding(8)
            }
            .background(Color(nsColor: .textBackgroundColor))
            .clipShape(RoundedRectangle(cornerRadius: 8))
            .frame(minHeight: 240)
            .onChange(of: model.log.count) {
                proxy.scrollTo(min(model.log.count, 600) - 1, anchor: .bottom)
            }
        }
    }
}

@main
struct ZenInstallerApp: App {
    var body: some Scene {
        Window("Zen Installer", id: "main") {
            InstallerView()
        }
        .windowResizability(.contentSize)
    }
}
