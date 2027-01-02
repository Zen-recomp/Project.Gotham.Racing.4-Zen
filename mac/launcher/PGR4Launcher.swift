// The launcher of PGR4.app: choose the game, a few options, Play. macOS 14+, built by build.sh with swiftc alone.
// Nothing here may be a macro (State, Observable, Entry, Preview ...): in newer SDKs their plug-ins only come with
// Xcode, and players build with the Command Line Tools. What a view remembers is in the model, an ObservableObject.
import AppKit
import CryptoKit
import GameController
import IOKit
import SwiftUI
import SystemConfiguration
import UniformTypeIdentifiers

private let coffeeURL = URL(string: "https://buymeacoffee.com/zenrecomp")!
private let repository = "Zen-recomp/Project.Gotham.Racing.4-Zen"
/// The HD texture pack belongs to this project. It is never bundled or downloaded here.
private let hdProjectURL = URL(string: "https://github.com/tazzkiller/PGR4_2026")!
private let accent = Color(red: 0.86, green: 0.16, blue: 0.19)
/// default.xex of the disc with media ID 5A381A4E, the only one the translated code belongs to (also in mac/setup.sh).
private let gameSHA256 = "f9a411d8f1a1a3c38bd4a5ab509b40a9bf9c07338187c66c073f0493b89f423e"
/// The game's title update 2, default.xexp beside default.xex (also in mac/setup.sh).
private let updateSHA256 = "7e7c672b542dc20d20bed72e27603335701a6eb9f243d2a8a2468bb966ee9401"
/// Its other file, Pgr4TitleUpdate.bin.
private let updateDataSHA256 = "f4bc47545df5fe8d0301bd4593d3b7b6e3871520f98e5f7249921973781a4b74"

enum Places {
    static let library = FileManager.default.urls(for: .libraryDirectory, in: .userDomainMask)[0]
    /// Set when RecompLauncher installed this app: everything the game writes stays in this folder, and updates come
    /// from there. Without its environment (the app was opened by itself) the folder beside the app tells it.
    static let managed: URL? = {
        let environment = ProcessInfo.processInfo.environment
        if let path = environment["RECOMPLAUNCHER_DATA"], !path.isEmpty { return URL(fileURLWithPath: path, isDirectory: true) }
        let folder = Bundle.main.bundleURL.deletingLastPathComponent()
        let data = folder.appendingPathComponent("recompdata", isDirectory: true)
        let files = FileManager.default
        guard files.fileExists(atPath: folder.appendingPathComponent("recomplauncher.json").path),
              files.fileExists(atPath: data.appendingPathComponent("built.txt").path) else { return nil }
        return data
    }()
    static let isManaged = managed != nil || ProcessInfo.processInfo.environment["RECOMPLAUNCHER"] == "1"
    static let support = managed ?? library.appendingPathComponent("Application Support/pgr4", isDirectory: true)
    /// The SDK's app.user_root, {app.root}/user: profile, saved games, achievements.
    static let user = support.appendingPathComponent("user", isDirectory: true)
    static let backups = support.appendingPathComponent("Saved game backups", isDirectory: true)
    static let logs = managed?.appendingPathComponent("logs", isDirectory: true)
        ?? library.appendingPathComponent("Logs/PGR4", isDirectory: true)
    static let liveLog = logs.appendingPathComponent("live.log")
    static let crashes = library.appendingPathComponent("Logs/DiagnosticReports", isDirectory: true)
    /// Read at the start: an update moves this app to the Trash and puts the new one in its place.
    static let app = Bundle.main.bundleURL
    static let programs = app.appendingPathComponent("Contents/MacOS", isDirectory: true)
    static let game = programs.appendingPathComponent("pgr4")
    static let settingsOverride: String? = {
        let path = ProcessInfo.processInfo.environment["PGR4_SETTINGS"] ?? ""
        return path.isEmpty ? nil : URL(fileURLWithPath: path).path
    }()
    static let settings = settingsOverride.map { URL(fileURLWithPath: $0) } ?? support.appendingPathComponent("settings.ini")
    static let repository: URL? = {
        if isManaged { return app.deletingLastPathComponent() }
        let path = AppInfo.value("PGR4RepoRoot")
        return path.isEmpty ? nil : URL(fileURLWithPath: path, isDirectory: true)
    }()
    /// Where updates are built: the folder this app was made in or, when that is gone, the one of the install line.
    static var updateFolder: URL {
        if let folder = repository,
           FileManager.default.fileExists(atPath: folder.appendingPathComponent("mac/setup.sh").path) { return folder }
        return FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Project.Gotham.Racing.4-Zen", isDirectory: true)
    }
}

/// What build.sh wrote into Info.plist.
enum AppInfo {
    static func value(_ key: String) -> String {
        let text = Bundle.main.object(forInfoDictionaryKey: key) as? String ?? ""
        return text.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    static let version = value("CFBundleShortVersionString")
    static let release = value("PGR4Release")
    static let commit = value("PGR4Commit")
    /// The code in this app was translated from the game with title update 2; else from the disc alone.
    static let hasUpdate = value("PGR4Update") == "1"
    /// "0.1.0, Beta 1"
    /// Which app an update was found for. A build without a commit has only its name.
    static let identity = commit.isEmpty ? name : commit
    static let name = [version, release].filter { !$0.isEmpty }.joined(separator: ", ")
}

struct LauncherError: LocalizedError {
    let text: String
    init(_ text: String) { self.text = text }
    var errorDescription: String? { text }
}

// MARK: - settings.ini

/// The game writes this file too. Nothing is kept in memory: every change reads the file again and replaces its keys.
enum SettingsFile {
    typealias Pair = (key: String, value: String)

    private static func read() throws -> String {
        guard FileManager.default.fileExists(atPath: Places.settings.path) else { return "" }
        return try String(contentsOf: Places.settings, encoding: .utf8)
    }

    private static func lines(_ text: String) -> [String] {
        var lines = text.split(omittingEmptySubsequences: false) { $0 == "\n" || $0 == "\r\n" }.map { String($0) }
        if lines.last == "" { lines.removeLast() }
        if let first = lines.first, first.hasPrefix("\u{FEFF}") { lines[0] = String(first.dropFirst()) }
        return lines
    }

    private static func parse(_ line: String) -> Pair? {
        let text = line.trimmingCharacters(in: .whitespaces)
        guard !text.hasPrefix("#"), let equals = text.firstIndex(of: "=") else { return nil }
        let key = text[..<equals].trimmingCharacters(in: .whitespaces)
        let value = text[text.index(after: equals)...].trimmingCharacters(in: .whitespaces)
        return (key, value)
    }

    static func values(in text: String) -> [String: String] {
        var result: [String: String] = [:]
        for line in lines(text) {
            if let pair = parse(line) { result[pair.key] = pair.value }
        }
        return result
    }

    static func values() throws -> [String: String] { values(in: try read()) }

    /// The text with these keys set. Comments and all other keys stay as they are.
    static func merge(_ text: String, _ pairs: [Pair]) -> String {
        var all = lines(text)
        for pair in pairs {
            let places = all.indices.filter { parse(all[$0])?.key == pair.key }
            for index in places { all[index] = "\(pair.key)=\(pair.value)" }
            if places.isEmpty { all.append("\(pair.key)=\(pair.value)") }
        }
        return all.joined(separator: "\n") + "\n"
    }

    static func set(_ pairs: [Pair]) throws {
        if pairs.contains(where: { $0.value.contains(where: { $0.isNewline }) }) {
            throw LauncherError("This path cannot be used, it has a line break.")
        }
        let text = merge(try read(), pairs)
        let target = Places.settings.resolvingSymlinksInPath()
        let folder = target.deletingLastPathComponent()
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        let name = ".\(target.lastPathComponent).launcher.\(ProcessInfo.processInfo.processIdentifier)"
        let temporary = folder.appendingPathComponent(name)
        try Data(text.utf8).write(to: temporary)
        if rename(temporary.path, target.path) != 0 {
            let reason = String(cString: strerror(errno))
            try? FileManager.default.removeItem(at: temporary)
            throw LauncherError("settings.ini could not be written: \(reason)")
        }
    }
}

// MARK: - Graphics settings and presets

/// The graphics settings of the in-game menu (pgr4/src/menu.cpp), without the HD textures.
struct Picture: Equatable {
    var scale = 1.0
    var msaa = 0
    var anisotropy = 0
    var metalFX = false

    init(scale: Double = 1, msaa: Int = 0, anisotropy: Int = 0, metalFX: Bool = false) {
        self.scale = scale
        self.msaa = msaa
        self.anisotropy = anisotropy
        self.metalFX = metalFX
    }

    /// A missing or bad value means the default, like in the game.
    init(_ values: [String: String]) {
        if let number = Double(values["render_scale"] ?? ""), number >= 0.5, number <= 3 { scale = number }
        msaa = Self.choice(values["msaa"], [0, 1, 2, 4], 0)
        anisotropy = Self.choice(values["anisotropy"], [0, 2, 4, 8, 16], 0)
        metalFX = values["upscaler"] == "metalfx"
    }

    static func choice(_ text: String?, _ allowed: [Int], _ standard: Int) -> Int {
        guard let number = Int(text ?? ""), allowed.contains(number) else { return standard }
        return number
    }

    static func number(_ value: Double) -> String {
        value == value.rounded() ? String(Int(value)) : String(value)
    }

    var pairs: [SettingsFile.Pair] {
        [("render_scale", Self.number(scale)), ("msaa", String(msaa)), ("anisotropy", String(anisotropy)),
         ("upscaler", metalFX ? "metalfx" : "bilinear")]
    }
}

enum Preset: String, CaseIterable, Identifiable {
    case p720, p1080, p1440, p4k

    var id: String { rawValue }

    /// 720p is the same as "Reset to defaults" in the game.
    var picture: Picture {
        switch self {
        case .p720: return Picture()
        case .p1080: return Picture(scale: 1.5)
        case .p1440: return Picture(scale: 2, anisotropy: 8)
        case .p4k: return Picture(scale: 3, anisotropy: 8)
        }
    }

    var size: String {
        switch self {
        case .p720: return "720p"
        case .p1080: return "1080p"
        case .p1440: return "1440p"
        case .p4k: return "4K"
        }
    }

    var label: String {
        switch self {
        case .p720: return "Coolest (720p)"
        case .p1080: return "Sharp (1080p)"
        case .p1440: return "Very sharp (1440p)"
        case .p4k: return "Ultra (4K)"
        }
    }

    /// nil = Custom
    static func matching(_ picture: Picture) -> Preset? { allCases.first { $0.picture == picture } }

    static func recommended(chip: String) -> Preset {
        if chip.contains("Max") || chip.contains("Ultra") { return .p4k }
        return chip.contains("Pro") ? .p1440 : .p1080
    }

    /// The settings of the very first start. Empty as soon as the file has any graphics or frame rate choice.
    static func firstStart(_ values: [String: String], chip: String) -> [SettingsFile.Pair] {
        let chosen = ["render_scale", "msaa", "anisotropy", "upscaler", "hd_textures", "fps"]
        if chosen.contains(where: { values[$0] != nil }) { return [] }
        return recommended(chip: chip).picture.pairs + [("fps", "60")]
    }
}

enum Mac {
    private static func system(_ name: String) -> String {
        var size = 0
        guard sysctlbyname(name, nil, &size, nil, 0) == 0, size > 1 else { return "" }
        var bytes = [UInt8](repeating: 0, count: size)
        guard sysctlbyname(name, &bytes, &size, nil, 0) == 0 else { return "" }
        return String(decoding: bytes.prefix(while: { $0 != 0 }), as: UTF8.self)
    }

    /// "M4 Max"
    static let chip: String = {
        let brand = system("machdep.cpu.brand_string")
        return brand.hasPrefix("Apple ") ? String(brand.dropFirst(6)) : brand
    }()
    /// "MacBookAir10,1"
    static let model = system("hw.model")
    static let memory = "\(ProcessInfo.processInfo.physicalMemory / (1 << 30)) GB"

    static func platform(_ key: String) -> String {
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPlatformExpertDevice"))
        guard service != 0 else { return "" }
        defer { IOObjectRelease(service) }
        let value = IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0)
        return value?.takeRetainedValue() as? String ?? ""
    }
}

struct Option<Value: Hashable>: Identifiable {
    let value: Value
    let label: String
    var id: Value { value }

    init(_ value: Value, _ label: String) {
        self.value = value
        self.label = label
    }
}

enum Choices {
    static let samples = [Option(0, "Game default"), Option(1, "Off"), Option(2, "2x"), Option(4, "4x")]
    static let sharpness = [Option(0, "Game default"), Option(2, "2x"), Option(4, "4x"), Option(8, "8x"), Option(16, "16x")]

    /// settings.ini: picture = fit | fill
    static let shapes = [Option(false, "Original shape"), Option(true, "Stretched")]

    /// A size from the file that is none of ours stays visible.
    static func sizes(saved: Double) -> [Option<Double>] {
        var all = [Option(1.0, "720p"), Option(1.5, "1080p"), Option(2.0, "1440p"), Option(3.0, "4K")]
        if !all.contains(where: { $0.value == saved }) { all.append(Option(saved, "\(Int((saved * 720).rounded()))p")) }
        return all
    }

    /// Only what the best connected screen shows. A saved rate it cannot show stays in the list and says so.
    static func rates(screen: Int, saved: Int) -> [Option<Int>] {
        var all = [Option(30, "30"), Option(60, "60")]
        for rate in [90, 120] where screen >= rate { all.append(Option(rate, "\(rate)")) }
        if screen > 60 { all.append(Option(0, "Maximum (\(screen))")) }
        if !all.contains(where: { $0.value == saved }) {
            all.append(Option(saved, saved == 0 ? "Maximum (\(screen))" : "\(saved)"))
        }
        return all
    }
}

// MARK: - The player's name

/// As pgr4/src/settings.cpp reads it. Empty = the game's own choice.
enum PlayerName {
    static let standard = "Zen"

    static func allowed(_ text: String) -> String {
        String(text.unicodeScalars.filter {
            $0.isASCII && ($0.properties.isAlphabetic || $0.properties.numericType != nil || " -_.".unicodeScalars.contains($0))
        }.prefix(15).map { Character($0) })
    }

    static func clean(_ text: String) -> String { allowed(text.trimmingCharacters(in: .whitespaces)).trimmingCharacters(in: .whitespaces) }
}

// MARK: - Controls

/// What the two buttons that open the graphics menu are called. The SDK takes a controller's buttons by their place:
/// Y is the top one, Back the small one on the left (sdl3_input_driver.cpp, kButtonLookup).
struct PadNames: Equatable {
    var back = "Back"
    var top = "Y"

    static func of(_ pad: GCController?) -> PadNames {
        guard let pad else { return PadNames() }
        let kind = pad.productCategory
        if kind.hasPrefix("DualSense") { return PadNames(back: "Create", top: "Triangle") }
        if kind.hasPrefix("DualShock") { return PadNames(back: "Share", top: "Triangle") }
        if kind.hasPrefix("Xbox") { return PadNames(back: "View", top: "Y") }
        if kind.hasPrefix("Switch") || kind.contains("Joy-Con") { return PadNames(back: "Minus", top: "X") }
        return PadNames()
    }
}

/// The keyboard as a controller: the SDK's settings hid.keybind_*. Each is a list of key chords, "E,O" or "Shift+Up".
enum KeyMap {
    struct Input: Identifiable {
        let id: String
        let label: String
        let standard: String

        init(_ id: String, _ label: String, _ standard: String) {
            self.id = id
            self.label = label
            self.standard = standard
        }
    }

    /// Names and defaults of the SDK (input_internal.h, kKeyBindDescs).
    static let inputs: [Input] = [
        Input("right_trigger", "Accelerate (right trigger)", "E,O"),
        Input("left_trigger", "Brake (left trigger)", "Q,I"),
        Input("lstick_left", "Steer left (left stick)", "A"),
        Input("lstick_right", "Steer right (left stick)", "D"),
        Input("lstick_up", "Left stick up", "W"),
        Input("lstick_down", "Left stick down", "S"),
        Input("a", "A", "Semicolon,Space"),
        Input("b", "B", "Quote,Backspace"),
        Input("x", "X", "L"),
        Input("y", "Y", "P"),
        Input("left_shoulder", "Left shoulder", "1"),
        Input("right_shoulder", "Right shoulder", "3"),
        Input("start", "Start", "X,Return"),
        Input("back", "Back", "Z,Tab"),
        Input("dpad_up", "D-pad up", "Shift+Up"),
        Input("dpad_down", "D-pad down", "Shift+Down"),
        Input("dpad_left", "D-pad left", "Shift+Left"),
        Input("dpad_right", "D-pad right", "Shift+Right"),
        Input("rstick_up", "Right stick up", "Up"),
        Input("rstick_down", "Right stick down", "Down"),
        Input("rstick_left", "Right stick left", "Left"),
        Input("rstick_right", "Right stick right", "Right"),
        Input("lstick_press", "Left stick press", "F"),
        Input("rstick_press", "Right stick press", "K"),
    ]

    /// M and F1 open the graphics menu, the others belong to the SDK's own overlays.
    static let reserved: Set<String> = ["M", "F1", "F3", "F4", "F7", "Backtick", "Escape"]

    /// macOS key codes (places on the keyboard, like the SDK's) and the SDK's names (virtual_key.cpp).
    static let names: [UInt16: String] = [
        0: "A", 11: "B", 8: "C", 2: "D", 14: "E", 3: "F", 5: "G", 4: "H", 34: "I", 38: "J", 40: "K", 37: "L", 46: "M",
        45: "N", 31: "O", 35: "P", 12: "Q", 15: "R", 1: "S", 17: "T", 32: "U", 9: "V", 13: "W", 7: "X", 16: "Y", 6: "Z",
        29: "0", 18: "1", 19: "2", 20: "3", 21: "4", 23: "5", 22: "6", 26: "7", 28: "8", 25: "9",
        36: "Return", 51: "Backspace", 48: "Tab", 49: "Space", 53: "Escape", 117: "Delete",
        27: "Minus", 24: "Plus", 33: "LBracket", 30: "RBracket", 41: "Semicolon", 39: "Quote", 50: "Backtick",
        43: "Comma", 47: "Period", 44: "Slash", 42: "Backslash",
        122: "F1", 120: "F2", 99: "F3", 118: "F4", 96: "F5", 97: "F6", 98: "F7", 100: "F8", 101: "F9", 109: "F10",
        103: "F11", 111: "F12",
        115: "Home", 119: "End", 116: "PageUp", 121: "PageDown", 123: "Left", 124: "Right", 125: "Down", 126: "Up",
        82: "Numpad0", 83: "Numpad1", 84: "Numpad2", 85: "Numpad3", 86: "Numpad4", 87: "Numpad5", 88: "Numpad6",
        89: "Numpad7", 91: "Numpad8", 92: "Numpad9", 69: "NumpadPlus", 78: "NumpadMinus", 67: "NumpadStar",
        75: "NumpadSlash", 76: "Return",
    ]
    private static let known = Set(names.values)

    private static let symbols: [String: String] = [
        "Up": "↑", "Down": "↓", "Left": "←", "Right": "→", "Minus": "-", "Plus": "=", "LBracket": "[", "RBracket": "]",
        "Semicolon": ";", "Quote": "'", "Comma": ",", "Period": ".", "Slash": "/", "Backslash": "\\",
        "PageUp": "Page Up", "PageDown": "Page Down",
    ]

    static func chords(_ text: String) -> [String] {
        text.split(separator: ",").map { $0.trimmingCharacters(in: .whitespaces) }.filter { !$0.isEmpty }
    }

    static func isValid(_ chord: String) -> Bool {
        var parts = chord.components(separatedBy: "+")
        let key = parts.removeLast()
        return known.contains(key) && !reserved.contains(key) && parts.allSatisfy { ["Shift", "Ctrl", "Alt"].contains($0) }
    }

    static func display(_ text: String) -> String {
        let keys = chords(text).map { chord -> String in
            var parts = chord.components(separatedBy: "+")
            let key = parts.removeLast()
            return (parts + [symbols[key] ?? key]).joined(separator: " ")
        }
        return keys.isEmpty ? "None" : keys.joined(separator: "  or  ")
    }

    static func defaults() -> [String: String] {
        var map: [String: String] = [:]
        for input in inputs { map[input.id] = input.standard }
        return map
    }

    /// The keys from settings.ini (launcher_key_*). A binding the SDK would not take is replaced by its default.
    static func load(_ values: [String: String]) -> [String: String] {
        var map = defaults()
        for input in inputs {
            if let text = values["launcher_key_\(input.id)"], chords(text).allSatisfy(isValid) { map[input.id] = text }
        }
        return map
    }

    /// The input gets this one key. If another input had it, that one loses it, and takes over the old key when it has no other.
    static func assign(_ chord: String, to id: String, in map: [String: String]) -> [String: String] {
        var result = map
        let old = chords(map[id] ?? "").first { $0 != chord }
        for (other, text) in map where other != id {
            var list = chords(text)
            guard list.contains(chord) else { continue }
            list.removeAll { $0 == chord }
            if list.isEmpty, let old { list = [old] }
            result[other] = list.joined(separator: ",")
        }
        result[id] = chord
        return result
    }

    static func arguments(_ map: [String: String]) -> [String] {
        inputs.compactMap { input in
            guard let text = map[input.id], text != input.standard else { return nil }
            return "--hid.keybind_\(input.id)=\(text)"
        }
    }
}

// MARK: - The game's files

enum GameFolder {
    /// The two files of title update 2, and the folder where mac/setup.sh keeps them.
    private static let storedUpdate = Places.support.appendingPathComponent("update", isDirectory: true)
    private static let updateFiles = ["Pgr4TitleUpdate.bin", "default.xexp"]

    /// The player gave the update, and this app was built without it.
    static var updateWaits: Bool {
        !AppInfo.hasUpdate && updateFiles.allSatisfy { FileManager.default.fileExists(atPath: storedUpdate.appendingPathComponent($0).path) }
    }

    /// Takes title update 2 out of the picked files to where mac/setup.sh looks for it. Throws why there is none.
    static func storeUpdate(from picked: [URL], with helper: HelperProgram) throws {
        let files = "default.xexp=\(updateSHA256),Pgr4TitleUpdate.bin=\(updateDataSHA256)"
        try helper.run("dlc", ["update", storedUpdate.path, files] + picked.map { $0.path }) { _ in }
    }

    /// Puts the update beside default.xex when this folder has none. Nothing that is there is replaced.
    static func addUpdate(to path: String) {
        guard AppInfo.hasUpdate, FileManager.default.fileExists(atPath: path + "/default.xex") else { return }
        for name in updateFiles {
            try? FileManager.default.copyItem(at: storedUpdate.appendingPathComponent(name),
                                              to: URL(fileURLWithPath: path).appendingPathComponent(name))
        }
    }

    private static func sum(_ url: URL) -> String? {
        guard let data = try? Data(contentsOf: url) else { return nil }
        return SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    }

    /// nil when the game can start from this folder, else the reason for the player.
    static func problem(in path: String) -> String? {
        var isFolder: ObjCBool = false
        guard FileManager.default.fileExists(atPath: path, isDirectory: &isFolder), isFolder.boolValue else {
            return "The game folder is missing. If it is on another disk, connect the disk."
        }
        let folder = URL(fileURLWithPath: path)
        let program = folder.appendingPathComponent("default.xex")
        guard FileManager.default.fileExists(atPath: program.path) else { return "This folder has no default.xex." }
        guard let found = sum(program) else { return "default.xex cannot be read." }
        guard found == gameSHA256 else {
            return "This is a different version of the game. The files of the disc with media ID 5A381A4E are needed."
        }
        // The game takes default.xexp when it is there, so it must be the one this app was made with, or none.
        let update = folder.appendingPathComponent("default.xexp")
        let isThere = FileManager.default.fileExists(atPath: update.path)
        guard AppInfo.hasUpdate else {
            return isThere ? "This folder has a title update, and the game was built without one. Build it again with the Zen Installer." : nil
        }
        guard updateFiles.allSatisfy({ FileManager.default.fileExists(atPath: folder.appendingPathComponent($0).path) }) else {
            return "The game's title update 2 is missing in this folder. The Zen Installer adds it from your update file."
        }
        return sum(update) == updateSHA256 ? nil
            : "The default.xexp in this folder is not title update 2. Take it out and choose the folder again."
    }
}

/// Runs one of the small programs in the app, xiso or dlc, and reads what it says line by line.
final class HelperProgram: @unchecked Sendable {
    private let lock = NSLock()
    private var process: Process?
    private var cancelled = false

    func cancel(wait: Bool = false) {
        lock.lock()
        defer { lock.unlock() }
        cancelled = true
        process?.terminate()
        if wait { process?.waitUntilExit() }
    }

    var isCancelled: Bool {
        lock.lock()
        defer { lock.unlock() }
        return cancelled
    }

    private func start(_ tool: Process) throws {
        lock.lock()
        defer { lock.unlock() }
        if cancelled { throw LauncherError("The copy was cancelled.") }
        try tool.run()
        process = tool
    }

    /// Blocks until the program has ended. Its line "error ..." is what is thrown.
    func run(_ name: String, _ arguments: [String], line: (String) -> Void) throws {
        let tool = Process()
        let pipe = Pipe()
        tool.executableURL = Places.programs.appendingPathComponent(name)
        tool.arguments = arguments
        tool.standardInput = FileHandle.nullDevice
        tool.standardOutput = pipe
        tool.standardError = FileHandle.nullDevice
        try start(tool)
        var buffer = Data()
        var problem = "The copy stopped unexpectedly."
        while true {
            let data = pipe.fileHandleForReading.availableData
            if data.isEmpty { break }
            buffer.append(data)
            while let end = buffer.firstIndex(of: 10) {
                let text = String(decoding: buffer[buffer.startIndex..<end], as: UTF8.self)
                buffer.removeSubrange(buffer.startIndex...end)
                if text.hasPrefix("error ") || text.hasPrefix("error\t") {
                    let reason = String(text.dropFirst(6))
                    problem = reason.prefix(1).uppercased() + String(reason.dropFirst()) + "."
                } else {
                    line(text)
                }
            }
        }
        tool.waitUntilExit()
        if isCancelled { throw LauncherError("The copy was cancelled.") }
        if tool.terminationReason != .exit || tool.terminationStatus != 0 { throw LauncherError(problem) }
    }
}

/// Copies a disc image into Application Support with the helper program xiso (xiso.cpp).
final class DiscCopy: @unchecked Sendable {
    private let helper = HelperProgram()
    static let target = Places.support.appendingPathComponent("game", isDirectory: true)
    private static let part = Places.support.appendingPathComponent("game.part", isDirectory: true)

    func cancel(wait: Bool = false) { helper.cancel(wait: wait) }

    var isCancelled: Bool { helper.isCancelled }

    static func removePart() { try? FileManager.default.removeItem(at: part) }

    /// Blocks until the copy is complete and checked. The progress is given as bytes done and bytes in all.
    func run(image: URL, progress: @escaping (Int64, Int64) -> Void) throws {
        let files = FileManager.default
        try files.createDirectory(at: Places.support, withIntermediateDirectories: true)
        Self.removePart()
        defer { Self.removePart() }
        // The program first: a wrong version is refused before gigabytes are copied.
        try helper.run("xiso", [image.path, Self.part.path, "default.xex"]) { _ in }
        GameFolder.addUpdate(to: Self.part.path)
        if let problem = GameFolder.problem(in: Self.part.path) { throw LauncherError(problem) }
        Self.removePart()
        var total: Int64 = 0
        try helper.run("xiso", [image.path, Self.part.path]) { line in
            let words = line.split(separator: " ")
            guard words.count == 2, let bytes = Int64(words[1]) else { return }
            if words[0] == "total" { total = bytes } else { progress(bytes, total) }
        }
        GameFolder.addUpdate(to: Self.part.path)
        if let problem = GameFolder.problem(in: Self.part.path) { throw LauncherError(problem) }
        if files.fileExists(atPath: Self.target.path) { try files.trashItem(at: Self.target, resultingItemURL: nil) }
        try files.moveItem(at: Self.part, to: Self.target)
    }
}

// MARK: - Downloadable content

/// One package in the folder the game reads its downloadable content from.
struct Pack: Identifiable, Equatable, Sendable {
    /// Where it is in that folder.
    let path: String
    let name: String
    let bytes: Int64
    let isWhole: Bool
    var id: String { path }

    var size: String { ByteCountFormatter.string(fromByteCount: bytes, countStyle: .file) }
}

/// The helper program dlc (dlc.cpp) knows the format of the packages. The player's own files are only read.
enum Packs {
    /// Beside settings.ini, as in UseDownloadableContent (pgr4/src/main.cpp).
    static let folder = Places.settings.deletingLastPathComponent().appendingPathComponent("DLC", isDirectory: true)

    /// "pack <bytes> <ok|incomplete> <path> <name>", divided by tabs.
    static func parse(_ line: String) -> Pack? {
        let parts = line.components(separatedBy: "\t")
        guard parts.count == 5, parts[0] == "pack", let bytes = Int64(parts[1]) else { return nil }
        return Pack(path: parts[3], name: parts[4], bytes: bytes, isWhole: parts[2] == "ok")
    }

    static func list() -> [Pack] {
        var all: [Pack] = []
        guard FileManager.default.fileExists(atPath: folder.path) else { return all }
        try? HelperProgram().run("dlc", ["list", folder.path]) { line in
            if let pack = parse(line) { all.append(pack) }
        }
        return all
    }

    /// Blocks until all is copied. Returns what the player should know about it.
    static func add(_ picked: [URL], with helper: HelperProgram, progress: @escaping (Int64, Int64) -> Void) throws -> String {
        var total: Int64 = 0
        var result = AddResult()
        defer { if helper.isCancelled { removeParts() } }
        try helper.run("dlc", ["add", folder.path] + picked.map { $0.path }) { line in
            let parts = line.components(separatedBy: "\t")
            guard parts.count >= 2 else { return }
            switch parts[0] {
            case "total": total = Int64(parts[1]) ?? 0
            case "copied": progress(Int64(parts[1]) ?? 0, total)
            default: result.take(parts)
            }
        }
        if !AppInfo.hasUpdate && !Places.isManaged {
            do {
                try GameFolder.storeUpdate(from: picked, with: helper)
                result.update = .stored
            } catch {
                if helper.isCancelled { throw error }
                if result.update == .seen { result.refused.append(error.localizedDescription) }
            }
        }
        return result.text
    }

    /// What a copy that was cut short leaves: ".<name>.part".
    static func removeParts() {
        let names = (try? FileManager.default.contentsOfDirectory(atPath: folder.path)) ?? []
        for name in names where name.hasPrefix(".") && name.hasSuffix(".part") {
            try? FileManager.default.removeItem(at: folder.appendingPathComponent(name))
        }
    }

    static func remove(_ pack: Pack) throws {
        try FileManager.default.trashItem(at: folder.appendingPathComponent(pack.path), resultingItemURL: nil)
    }

    struct AddResult {
        var added: [String] = []
        var already = 0
        var refused: [String] = []
        var other = 0
        var foreign = 0
        /// Title update 2 is no pack: it was among the files, or it is now ready to be built in.
        enum Update { case none, seen, stored }
        var update = Update.none

        mutating func take(_ parts: [String]) {
            switch parts[0] {
            case "added": added.append(parts[1])
            case "already": already += 1
            case "refused": refused.append("\(parts[1]): \(parts.count > 2 ? parts[2] : "not usable").")
            case "other": other = Int(parts[1]) ?? 0
            case "foreign": foreign = Int(parts[1]) ?? 0
            case "update": update = .seen
            default: break
            }
        }

        var text: String {
            var lines: [String] = []
            if added.count == 1 { lines.append("Added: \(added[0]).") }
            if added.count > 1 { lines.append("Added \(added.count) packs.") }
            if already == 1 { lines.append("One pack was already here.") }
            if already > 1 { lines.append("\(already) packs were already here.") }
            lines += refused.prefix(3)
            if refused.count > 3 { lines.append("\(refused.count - 3) more files could not be used.") }
            if update == .seen && AppInfo.hasUpdate { lines.append("Title update 2 is already in the game.") }
            if update == .seen && Places.isManaged && !AppInfo.hasUpdate { lines.append("Choose the title update in RecompLauncher.") }
            if update == .stored { lines.append("Title update 2 is ready to be built in.") }
            if other > 0 { lines.append("Left out \(other) that the game itself does not use, such as avatar items.") }
            if foreign > 0 { lines.append("Left out \(foreign) of other games.") }
            return lines.isEmpty ? "Nothing for PGR4 was found there." : lines.joined(separator: " ")
        }
    }
}

// MARK: - Logs

/// One start of the game, as its log file tells it. It is also known after the launcher was opened again.
struct RunInfo: Sendable {
    let log: URL
    var start: Date
    var pid = 0

    static func newest() -> RunInfo? {
        guard let name = LogFiles.ours("pgr4", "log").first else { return nil }
        let log = Places.logs.appendingPathComponent(name)
        let written = (try? log.resourceValues(forKeys: [.creationDateKey]))?.creationDate
        var run = RunInfo(log: log, start: written ?? Date())
        for line in LogFiles.start(of: log, bytes: 4096).split(whereSeparator: { $0.isNewline }) {
            let words = line.split(separator: " ")
            guard words.count == 3, words[0] == "launcher:" else { continue }
            if words[1] == "pid", let pid = Int(words[2]) { run.pid = pid }
            if words[1] == "start", let date = ISO8601DateFormatter().date(from: String(words[2])) { run.start = date }
        }
        return run
    }
}

enum LogFiles {
    static func stamp() -> String {
        let time = DateFormatter()
        time.locale = Locale(identifier: "en_US_POSIX")
        time.dateFormat = "yyyyMMdd-HHmmss"
        return time.string(from: Date())
    }

    /// The files with our own name pattern, the newest first.
    static func ours(_ kind: String, _ type: String) -> [String] {
        let pattern = "^\(kind)-[0-9]{8}-[0-9]{6}\\.\(type)$"
        let names = (try? FileManager.default.contentsOfDirectory(atPath: Places.logs.path)) ?? []
        return names.filter { $0.range(of: pattern, options: .regularExpression) != nil }.sorted(by: >)
    }

    /// A new file. Of its kind the newest 10 stay.
    static func create(_ kind: String, _ type: String, _ text: String) throws -> URL {
        let files = FileManager.default
        try files.createDirectory(at: Places.logs, withIntermediateDirectories: true)
        let url = Places.logs.appendingPathComponent("\(kind)-\(stamp()).\(type)")
        try Data(text.utf8).write(to: url, options: kind == "pgr4" ? .withoutOverwriting : [])
        for name in ours(kind, type).dropFirst(10) {
            let old = Places.logs.appendingPathComponent(name)
            let isFile = (try? old.resourceValues(forKeys: [.isRegularFileKey]))?.isRegularFile ?? false
            if isFile { try? files.removeItem(at: old) }
        }
        return url
    }

    static func append(_ line: String, to url: URL) {
        guard let file = try? FileHandle(forWritingTo: url) else { return }
        defer { try? file.close() }
        _ = try? file.seekToEnd()
        try? file.write(contentsOf: Data((line + "\n").utf8))
    }

    static func start(of url: URL, bytes: Int) -> String {
        guard let file = try? FileHandle(forReadingFrom: url) else { return "" }
        defer { try? file.close() }
        let data = try? file.read(upToCount: bytes)
        return String(decoding: data ?? Data(), as: UTF8.self)
    }

    /// The last lines, at most `characters` of them. Reads only the end of the file.
    static func end(of url: URL, lines: Int, characters: Int) -> String {
        guard let file = try? FileHandle(forReadingFrom: url) else { return "" }
        defer { try? file.close() }
        let size = (try? file.seekToEnd()) ?? 0
        try? file.seek(toOffset: size > 262_144 ? size - 262_144 : 0)
        let data = try? file.readToEnd()
        let all = String(decoding: data ?? Data(), as: UTF8.self).split(whereSeparator: { $0.isNewline })
        return String(all.suffix(lines).map { String($0.prefix(400)) }.joined(separator: "\n").suffix(characters))
    }
}

// MARK: - Problem reports

/// Removes everything personal. All facts about the player come in as `Identity`, so this can be tested.
enum Scrubber {
    struct Identity {
        /// Folders and what is written in their place.
        var folders: [(path: String, name: String)] = []
        /// Login name, full name, computer and host names.
        var names: [String] = []
        var disks: [String] = []
        /// Serial number, hardware identifier.
        var codes: [String] = []
    }

    /// Names that say nothing about a person and are everywhere in a log.
    private static let common: Set<String> = [
        "", "mac", "macbook", "macbook air", "macbook pro", "mac mini", "mac studio", "mac pro", "imac", "macos", "apple",
        "macintosh hd", "macintosh", "preboot", "recovery", "update", "local", "localhost", "home", "user", "admin", "root",
        "guest", "game", "games", "pgr4", "metal", "data", "disk", "air", "pro", "mini", "studio", "the", "and",
    ]

    static func identity(settings: [String: String]) -> Identity {
        var who = Identity()
        who.folders = [(NSHomeDirectory(), "~")]
        if let folder = Places.repository { who.folders.append((folder.path, "<repository>")) }
        for (key, name) in [("game_root", "<game folder>"), ("hd_pack", "<HD pack>")] {
            if let path = settings[key], !path.isEmpty { who.folders.append((path, name)) }
        }
        var host = [CChar](repeating: 0, count: 256)
        if gethostname(&host, host.count - 1) == 0 { who.names.append(String(cString: host)) }
        if let name = SCDynamicStoreCopyComputerName(nil, nil) as String? { who.names.append(name) }
        if let name = SCDynamicStoreCopyLocalHostName(nil) as String? { who.names.append(name) }
        who.names += [NSUserName(), NSFullUserName()]
        if let name = settings["player_name"], name != PlayerName.standard { who.names.append(name) }
        let disks = FileManager.default.mountedVolumeURLs(includingResourceValuesForKeys: [.volumeNameKey],
                                                           options: [.skipHiddenVolumes]) ?? []
        for disk in disks {
            if let name = (try? disk.resourceValues(forKeys: [.volumeNameKey]))?.volumeName { who.disks.append(name) }
        }
        who.codes = [Mac.platform("IOPlatformSerialNumber"), Mac.platform("IOPlatformUUID")]
        return who
    }

    /// The full names, then their parts: "Ann Example" is also "Ann" and "Example", "Ann's Mac" also "Ann".
    private static func words(_ who: Identity) -> [String] {
        var all = Set(who.disks)
        for name in who.names {
            all.insert(name)
            if name.hasSuffix(".local") { all.insert(String(name.dropLast(6))) }
            for part in name.split(whereSeparator: { !$0.isLetter && !$0.isNumber }) where part.count >= 3 { all.insert(String(part)) }
        }
        let useful = all.filter { $0.count >= 2 && !common.contains($0.lowercased().replacingOccurrences(of: "-", with: " ")) }
        return useful.sorted { ($0.count, $0) > ($1.count, $1) }
    }

    static func clean(_ text: String, _ who: Identity) -> String {
        var result = text
        func replace(_ pattern: String, _ new: String) {
            result = result.replacingOccurrences(of: pattern, with: new, options: [.regularExpression, .caseInsensitive])
        }
        let quote = { (text: String) in NSRegularExpression.escapedPattern(for: text) }

        for folder in who.folders.sorted(by: { $0.path.count > $1.path.count }) where folder.path.count > 2 {
            let encoded = folder.path.addingPercentEncoding(withAllowedCharacters: .urlPathAllowed) ?? folder.path
            let escaped = folder.path.replacingOccurrences(of: " ", with: "\\ ")
            for path in Set([folder.path, encoded, escaped]) { replace(quote(path) + "(?![A-Za-z0-9_-])", folder.name) }
        }
        replace(#"/Users/[^/\s"']+"#, "~")
        replace(#"/Volumes/[^/\n"']+"#, "<disk>")
        replace(#"/var/folders/[^/\s]+/[^/\s]+"#, "<temporary folder>")

        for code in who.codes where code.count >= 6 { replace(quote(code), "<removed>") }
        replace(#"[A-Z0-9._%+-]+@[A-Z0-9.-]+\.[A-Z]{2,}"#, "<e-mail>")
        // "Name's AirPods": devices carry their owner's name.
        replace(#"[^\s"'’]+['’]s (?=AirPods|iPhone|iPad|Mac|iMac|Keyboard|Mouse|Trackpad|Headphones|Speaker|Beats|TV)"#, "<name>'s ")
        // The processor names "M4 Max" and "M4 Pro" stay, also when the player has such a name.
        for word in words(who) {
            replace("(?<!\\bM[0-9] )(?<!\\bM[0-9][0-9] )(?<![\\p{L}\\p{N}])" + quote(word) + "(?![\\p{L}\\p{N}])", "<name>")
        }

        replace(#"(?<![\d.])(?:\d{1,3}\.){3}\d{1,3}(?![\d.])"#, "<address>")
        replace(#"(?<![0-9A-Z:])(?:[0-9A-F]{2}[\-:]){5}[0-9A-F]{2}(?![0-9A-Z:])"#, "<address>")
        replace(#"(?<![0-9A-Z:])(?:[0-9A-F]{1,4}:){7}[0-9A-F]{1,4}(?![0-9A-Z:])"#, "<address>")
        replace(#"(?<![0-9A-Z:])(?=[A-F:]*[0-9])(?:[0-9A-F]{1,4}:){1,6}(?::[0-9A-F]{1,4}){1,6}(?:%\w+)?(?![0-9A-Z:])"#, "<address>")
        replace(#"(?<![0-9A-Z])[0-9A-F]{8}-(?:[0-9A-F]{4}-){3}[0-9A-F]{12}(?![0-9A-Z])"#, "<identifier>")
        replace(#"(?<![0-9A-Z])[0-9A-F]{32}(?![0-9A-Z])"#, "<identifier>")
        replace(#"(serial(?: ?number)?["']?\s*[:=]\s*)\S+"#, "$1<removed>")
        replace(#"(\d{2}:\d{2}:\d{2}(?:\.\d+)?) ?[+-]\d{2}:?\d{2}(?!\d)"#, "$1")  // the time zone
        return result
    }
}

/// The useful part of a macOS crash file (.ips): one line of JSON, then the report as JSON.
enum CrashFile {
    static func summary(_ text: String) -> String? {
        guard let line = text.firstIndex(of: "\n") else { return nil }
        let body = Data(text[text.index(after: line)...].utf8)
        guard let report = (try? JSONSerialization.jsonObject(with: body)) as? [String: Any] else { return nil }
        var lines: [String] = []

        func fields(_ title: String, _ keys: [String]) {
            guard let group = report[title] as? [String: Any] else { return }
            let found = keys.compactMap { key in group[key].map { "\(key) \($0)" } }
            if !found.isEmpty { lines.append("\(title): " + found.joined(separator: ", ")) }
        }
        fields("exception", ["type", "signal", "subtype", "codes", "message"])
        fields("termination", ["namespace", "code", "indicator", "byProc"])
        for (library, messages) in (report["asi"] as? [String: [String]] ?? [:]) {
            lines.append("\(library): " + messages.joined(separator: " | "))
        }

        let images = report["usedImages"] as? [[String: Any]] ?? []
        func frames(_ list: [[String: Any]]) {
            for (number, frame) in list.prefix(40).enumerated() {
                let index = frame["imageIndex"] as? Int ?? -1
                let image = images.indices.contains(index) ? images[index]["name"] as? String ?? "?" : "?"
                var place = "at \(frame["imageOffset"] as? Int ?? 0)"
                if let symbol = frame["symbol"] as? String { place = "\(symbol) + \(frame["symbolLocation"] as? Int ?? 0)" }
                lines.append("\(number)  \(image)  \(place)")
            }
        }
        if let thrown = report["lastExceptionBacktrace"] as? [[String: Any]], !thrown.isEmpty {
            lines.append("exception thrown at:")
            frames(thrown)
        }
        let threads = report["threads"] as? [[String: Any]] ?? []
        let faulting = report["faultingThread"] as? Int ?? -1
        if threads.indices.contains(faulting) {
            let thread = threads[faulting]
            let name = (thread["name"] ?? thread["queue"]) as? String ?? "no name"
            lines.append("faulting thread \(faulting) (\(name)):")
            frames(thread["frames"] as? [[String: Any]] ?? [])
        }
        return lines.isEmpty ? nil : lines.joined(separator: "\n")
    }

    static func pid(_ text: String) -> Int? {
        guard let place = text.range(of: #""pid"\s*:\s*[0-9]+"#, options: .regularExpression) else { return nil }
        return Int(text[place].filter { $0.isNumber })
    }

    /// The newest crash file of this start of the game. macOS writes it some seconds after the end.
    static func find(_ run: RunInfo, wait seconds: Int) -> String? {
        for attempt in 0...max(0, seconds) {
            if attempt > 0 { Thread.sleep(forTimeInterval: 1) }
            let files = (try? FileManager.default.contentsOfDirectory(at: Places.crashes, includingPropertiesForKeys: [.creationDateKey])) ?? []
            var found: [(date: Date, url: URL)] = []
            for url in files where url.lastPathComponent.hasPrefix("pgr4-") && url.pathExtension == "ips" {
                let date = (try? url.resourceValues(forKeys: [.creationDateKey]))?.creationDate ?? .distantPast
                if date > run.start.addingTimeInterval(-2) { found.append((date, url)) }
            }
            for file in found.sorted(by: { $0.date > $1.date }) {
                guard let text = try? String(contentsOf: file.url, encoding: .utf8) else { continue }
                if run.pid != 0, let pid = Self.pid(text), pid != run.pid { continue }
                if let summary = Self.summary(text) { return summary }
            }
        }
        return nil
    }
}

/// A text file the player can read, and posts on GitHub if they want to. Nothing is sent by the launcher.
struct Report: Sendable {
    let file: URL
    let text: String
    let summary: String
    let title: String

    /// GitHub takes at most 65536 characters in one text.
    static let limit = 58_000

    /// Slow: may wait for the crash file. Not on the main thread.
    static func make(_ reason: String, crashed: Bool, run: RunInfo?, screen: String) throws -> Report {
        let values = (try? SettingsFile.values()) ?? [:]
        let who = Scrubber.identity(settings: values)
        let commit = AppInfo.commit.isEmpty ? "" : ", commit \(AppInfo.commit)"
        let summary = Scrubber.clean("""
        What happened: \(reason)
        PGR4: \(AppInfo.name)\(commit)
        Title update 2: \(AppInfo.hasUpdate ? "yes" : "no")
        Mac: \(Mac.model), \(Mac.chip), \(Mac.memory)
        macOS: \(ProcessInfo.processInfo.operatingSystemVersionString)
        Screen: \(screen)
        """, who)

        let personal = ["game_root", "hd_pack", "player_name"]
        let settings = values.filter { !personal.contains($0.key) }.sorted { $0.key < $1.key }.map { "\($0.key)=\($0.value)" }
        var parts = [summary, "--- Settings ---\n" + settings.joined(separator: "\n")]
        let packs = Packs.list().map { $0.isWhole ? $0.name : "\($0.name) (not complete)" }
        if !packs.isEmpty { parts.append("--- Downloadable content ---\n" + packs.joined(separator: "\n")) }
        if let run {
            let crash = CrashFile.find(run, wait: crashed ? 45 : 0)
            if crashed || crash != nil {
                parts.append("--- Crash ---\n" + String((crash ?? "macOS has written no crash file.").prefix(12_000)))
            }
            parts.append("--- End of the game log ---\n" + LogFiles.end(of: run.log, lines: 200, characters: 30_000))
            let written = (try? FileManager.default.attributesOfItem(atPath: Places.liveLog.path))?[.modificationDate] as? Date
            if let written, written >= run.start {
                parts.append("--- End of the detailed log ---\n" + LogFiles.end(of: Places.liveLog, lines: 60, characters: 12_000))
            }
        } else {
            parts.append("The game has not been started yet.")
        }
        let text = String(Scrubber.clean(parts.joined(separator: "\n\n"), who).prefix(limit)) + "\n"
        let file = try LogFiles.create("report", "txt", text)
        return Report(file: file, text: text, summary: summary, title: crashed ? "Crash on \(Mac.chip)" : "Problem on \(Mac.chip)")
    }

    /// A new issue with a short text. Browsers and GitHub refuse very long addresses.
    static func issueURL(title: String, summary: String) -> URL? {
        var length = summary.count
        while true {
            var parts = URLComponents(string: "https://github.com/\(repository)/issues/new")
            let body = """
            \(summary.prefix(length))

            What I was doing:

            The report (press Command and V below this line to paste it, or drag the file from the Finder here):

            """
            parts?.queryItems = [URLQueryItem(name: "title", value: title), URLQueryItem(name: "body", value: body)]
            let query = parts?.percentEncodedQuery?.replacingOccurrences(of: "+", with: "%2B")
            parts?.percentEncodedQuery = query
            if let url = parts?.url, url.absoluteString.count <= 6000 { return url }
            if length == 0 { return nil }
            length /= 2
        }
    }

    @MainActor
    func openIssue() {
        let quoted = text.replacingOccurrences(of: "```", with: "'''")
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString("```\n\(quoted)```\n", forType: .string)
        NSWorkspace.shared.activateFileViewerSelecting([file])
        if let url = Report.issueURL(title: title, summary: summary) { NSWorkspace.shared.open(url) }
    }
}

// MARK: - Saved games

/// Everything below {app.root}/user belongs to the player's progress, except the folder of downloaded content.
/// Nothing is ever deleted: what has to go moves into a backup.
enum Saves {
    private static let downloads = "0000000000000000"

    static func items(_ folder: URL) -> [String] {
        let names = (try? FileManager.default.contentsOfDirectory(atPath: folder.path)) ?? []
        return names.filter { !$0.hasPrefix(".") && $0 != downloads }.sorted()
    }

    /// A folder of the profile, named with its 16 hexadecimal digits.
    private static func isProfile(_ name: String) -> Bool {
        name.range(of: "^[0-9A-Fa-f]{16}$", options: .regularExpression) != nil && name != downloads
    }

    private static func newBackup(_ backups: URL, _ note: String) throws -> URL {
        let time = DateFormatter()
        time.locale = Locale(identifier: "en_US_POSIX")
        time.dateFormat = "yyyy-MM-dd HH.mm.ss"
        let name = time.string(from: Date()) + note
        var folder = backups.appendingPathComponent(name, isDirectory: true)
        var number = 2
        while FileManager.default.fileExists(atPath: folder.path) {
            folder = backups.appendingPathComponent("\(name) \(number)", isDirectory: true)
            number += 1
        }
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        return folder
    }

    private static func copy(_ names: [String], from source: URL, to target: URL) throws {
        for name in names {
            try FileManager.default.copyItem(at: source.appendingPathComponent(name), to: target.appendingPathComponent(name))
        }
    }

    /// All or nothing: after an error everything is back in its old place.
    private static func move(_ names: [String], from source: URL, to target: URL) throws {
        var done: [String] = []
        do {
            for name in names {
                try FileManager.default.moveItem(at: source.appendingPathComponent(name), to: target.appendingPathComponent(name))
                done.append(name)
            }
        } catch {
            for name in done {
                try? FileManager.default.moveItem(at: target.appendingPathComponent(name), to: source.appendingPathComponent(name))
            }
            throw error
        }
    }

    /// nil = there is nothing to back up.
    static func backUp(_ user: URL, to backups: URL) throws -> URL? {
        let names = items(user)
        if names.isEmpty { return nil }
        let folder = try newBackup(backups, "")
        try copy(names, from: user, to: folder)
        return folder
    }

    static func newGame(_ user: URL, backups: URL) throws {
        let names = items(user)
        if names.isEmpty { return }
        try move(names, from: user, to: try newBackup(backups, " (before new game)"))
    }

    static func restore(_ chosen: URL, to user: URL, backups: URL) throws {
        let names = items(chosen)
        guard names.contains(where: isProfile) else {
            throw LauncherError("This folder is not a backup of a saved game. Choose one of the dated folders.")
        }
        // A complete copy first, beside the target, so that the last steps only move folders.
        let files = FileManager.default
        try files.createDirectory(at: user, withIntermediateDirectories: true)
        let ready = user.deletingLastPathComponent().appendingPathComponent(".restore-\(UUID().uuidString)", isDirectory: true)
        try files.createDirectory(at: ready, withIntermediateDirectories: true)
        defer { try? files.removeItem(at: ready) }  // only our own copy
        try copy(names, from: chosen, to: ready)
        let old = items(user)
        let backup = old.isEmpty ? nil : try newBackup(backups, " (before restore)")
        if let backup { try move(old, from: user, to: backup) }
        do {
            try move(names, from: ready, to: user)
        } catch {
            if let backup { try? move(old, from: backup, to: user) }
            throw error
        }
    }
}

// MARK: - Updates

/// WHATS_NEW.md: "## " headings, the newest first, with "- " lines.
enum WhatsNew {
    struct Section: Identifiable, Equatable {
        let id: Int
        let title: String
        var lines: [String] = []
    }

    /// The text of this app's own version, also when the project folder is a newer one or gone.
    static let installed = (try? String(contentsOf: Places.app.appendingPathComponent("Contents/Resources/WHATS_NEW.md"), encoding: .utf8)) ?? ""

    static func sections(_ text: String) -> [Section] {
        var all: [Section] = []
        for raw in text.split(whereSeparator: { $0.isNewline }) {
            let line = raw.trimmingCharacters(in: .whitespaces)
            if line.hasPrefix("## ") {
                all.append(Section(id: all.count, title: String(line.dropFirst(3))))
            } else if !line.isEmpty && !line.hasPrefix("#") && !all.isEmpty {
                let isPoint = line.hasPrefix("- ") || line.hasPrefix("* ")
                all[all.count - 1].lines.append(isPoint ? String(line.dropFirst(2)) : line)
            }
        }
        return all
    }

    /// The sections this app does not have yet. Never empty when there is any section.
    static func news(_ newest: String, installed: String) -> [Section] {
        let known = Set(sections(installed).map { $0.title })
        let all = sections(newest)
        let new = all.prefix(while: { !known.contains($0.title) })
        return new.isEmpty ? Array(all.prefix(1)) : Array(new)
    }
}

enum UpdateCheck {
    enum Answer { case unknown, current, update(String) }

    /// Only text for readers. A change to nothing else is no update for a player.
    private static func isForReaders(_ path: String) -> Bool {
        path.hasSuffix(".md") || path.hasPrefix("docs/") || path.hasPrefix("LICENSE") || path.hasPrefix(".git")
    }

    static func isNewer(_ data: Data) -> Bool? {
        guard let answer = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
              let status = answer["status"] as? String else { return nil }
        guard status == "ahead" || status == "diverged" else { return false }
        let files = (answer["files"] as? [[String: Any]] ?? []).compactMap { $0["filename"] as? String }
        return files.isEmpty ? status == "diverged" : files.contains { !isForReaders($0) }
    }

    private static func fetch(_ address: String) async -> Data? {
        guard let url = URL(string: address) else { return nil }
        var request = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 20)
        request.setValue("PGR4-Launcher", forHTTPHeaderField: "User-Agent")
        request.setValue("en", forHTTPHeaderField: "Accept-Language")
        let session = URLSession(configuration: .ephemeral)
        defer { session.finishTasksAndInvalidate() }
        guard let (data, response) = try? await session.data(for: request) else { return nil }
        return (response as? HTTPURLResponse)?.statusCode == 200 ? data : nil
    }

    static func ask() async -> Answer {
        // The commit of this app against the newest one. When GitHub does not know it, the newest version's name decides.
        var newer: Bool?
        if !AppInfo.commit.isEmpty,
           let data = await fetch("https://api.github.com/repos/\(repository)/compare/\(AppInfo.commit)...main") {
            newer = isNewer(data)
        }
        if newer == false { return .current }
        let data = await fetch("https://raw.githubusercontent.com/\(repository)/main/WHATS_NEW.md")
        let notes = String(decoding: data ?? Data(), as: UTF8.self)
        if newer == nil {
            guard let newest = WhatsNew.sections(notes).first?.title, !AppInfo.release.isEmpty else { return .unknown }
            if WhatsNew.sections(WhatsNew.installed).contains(where: { $0.title == newest }) { return .current }
        }
        return .update(notes)
    }
}

/// Runs the update.sh that came with this app. Its output goes to a log and to the window.
final class UpdateRun: @unchecked Sendable {
    private let lock = NSLock()
    private var process: Process?
    private var stopped = false
    let log: URL

    init() throws { log = try LogFiles.create("update", "log", "PGR4 \(AppInfo.name), update\n") }

    static var script: URL? {
        let url = Places.app.appendingPathComponent("Contents/Resources/update.sh")
        return FileManager.default.fileExists(atPath: url.path) ? url : nil
    }

    var isStopped: Bool {
        lock.lock()
        defer { lock.unlock() }
        return stopped
    }

    func stop() {
        lock.lock()
        defer { lock.unlock() }
        stopped = true
        guard let process, process.isRunning else { return }
        let pid = process.processIdentifier
        // The compilers it started too, if it has a process group of its own.
        if getpgid(pid) == pid { _ = killpg(pid, SIGTERM) } else { process.terminate() }
    }

    private func start(_ tool: Process) throws {
        lock.lock()
        defer { lock.unlock() }
        if stopped { throw LauncherError("The update was stopped.") }
        try tool.run()
        process = tool
    }

    /// Blocks until the script has ended.
    func run(line: @escaping (String) -> Void) throws {
        guard let script = Self.script else { throw LauncherError("The app is not complete: update.sh is missing.") }
        let output = try FileHandle(forWritingTo: log)
        defer { try? output.close() }
        _ = try output.seekToEnd()
        let tool = Process()
        let pipe = Pipe()
        tool.executableURL = URL(fileURLWithPath: "/bin/bash")
        tool.arguments = [script.path, "--folder", Places.updateFolder.path, "--app-folder", Places.app.deletingLastPathComponent().path]
        tool.currentDirectoryURL = FileManager.default.homeDirectoryForCurrentUser
        var environment = ProcessInfo.processInfo.environment
        // An app opened from the Finder has only the system's folders in PATH.
        environment["PATH"] = "/opt/homebrew/bin:/usr/local/bin:" + (environment["PATH"] ?? "/usr/bin:/bin:/usr/sbin:/sbin")
        environment["GIT_TERMINAL_PROMPT"] = "0"
        tool.environment = environment
        tool.standardInput = FileHandle.nullDevice
        tool.standardOutput = pipe
        tool.standardError = pipe
        try start(tool)
        var buffer = Data()
        while true {
            let data = pipe.fileHandleForReading.availableData
            if data.isEmpty { break }
            try? output.write(contentsOf: data)
            buffer.append(data)
            while let end = buffer.firstIndex(where: { $0 == 10 || $0 == 13 }) {
                let text = String(decoding: buffer[buffer.startIndex..<end], as: UTF8.self).trimmingCharacters(in: .whitespaces)
                buffer.removeSubrange(buffer.startIndex...end)
                if !text.isEmpty { line(text) }
            }
        }
        tool.waitUntilExit()
        if isStopped { throw LauncherError("The update was stopped. The app you have still works.") }
        if tool.terminationReason != .exit || tool.terminationStatus != 0 {
            throw LauncherError("The update did not finish. The app you have still works.")
        }
    }
}

// MARK: - Model

@MainActor
final class LauncherModel: ObservableObject {
    static let shared = LauncherModel()

    enum GameState: Equatable {
        case none, checking, ready
        case problem(String)
    }

    enum HDPack { case none, missing, installed }

    enum Sheet: Identifiable {
        case menuHelp, hdHelp, controls, packs, problem, whatsNew, update
        var id: Self { self }
    }

    struct Problem {
        let title: String
        let text: String
        let log: URL?
    }

    @Published private(set) var game: GameState = .none
    @Published private(set) var gameRoot = ""
    @Published private(set) var picture = Picture()
    @Published private(set) var fps = 60
    @Published private(set) var fullScreen = true
    @Published private(set) var stretched = false
    @Published private(set) var metalHud = false
    @Published private(set) var detailedLog = false
    @Published var playerName = "" { didSet { savePlayerName() } }
    private var savedName = ""
    @Published private(set) var hdTextures = true
    @Published private(set) var hdPack = HDPack.none
    @Published private(set) var hasHDPath = false
    @Published private(set) var keys = KeyMap.defaults()
    @Published private(set) var capturing: String?
    @Published private(set) var controller: String?
    @Published private(set) var pad = PadNames()
    @Published private(set) var screenRate = 60
    @Published private(set) var isRunning = false
    @Published private(set) var copying: DiscCopy?
    @Published private(set) var copyPart = 0.0
    @Published private(set) var copyText = ""
    @Published private(set) var packs: [Pack] = []
    @Published private(set) var adding: HelperProgram?
    @Published private(set) var addPart = 0.0
    /// What the last adding or removing did.
    @Published private(set) var packNote = ""
    @Published private(set) var problem: Problem?
    @Published private(set) var report: Report?
    @Published private(set) var reportError: String?
    @Published private(set) var news: [WhatsNew.Section] = []
    @Published private(set) var updateReady = false
    @Published private(set) var updating: UpdateRun?
    /// The running update is there for the game's title update.
    @Published private(set) var isAddingTitleUpdate = false
    @Published private(set) var updateLines: [String] = []
    @Published private(set) var updateLog: URL?
    @Published private(set) var updateError: String?
    @Published private(set) var updateDone = false
    @Published var sheet: Sheet?
    @Published var showMore = false

    /// The window was closed, or Quit chosen, while the game runs: quit after it, so that the Mac stays awake until then.
    var quitAfterGame = false
    /// Opens the window again after it was closed. Set by the window's content.
    var openWindow: (() -> Void)?
    /// Pictures of the windows with made-up values: nothing is read, written or asked.
    let demo = Snapshot.folder != nil
    let chip: String
    private var menuHelpSeen = false
    private var process: Process?
    private var activity: NSObjectProtocol?
    private var checkNumber = 0
    private var packsNumber = 0
    private var reportNumber = 0
    private var keyMonitor: Any?

    private init() {
        chip = Snapshot.folder == nil ? Mac.chip : "M4 Max"
        if demo {
            game = .ready
            gameRoot = "/Games/PGR4"
            picture = Preset.p4k.picture
            screenRate = 120
            hdPack = .none
            packs = [Pack(path: "1", name: "Vehicle Pack 1", bytes: 31_289_344, isWhole: true)]
            return
        }
        applyFirstStart()
        findScreens()
        reload()
        findController()
        observe(.GCControllerDidConnect) { $0.findController() }
        observe(.GCControllerDidDisconnect) { $0.findController() }
        observe(NSApplication.didChangeScreenParametersNotification) { $0.findScreens() }
        observe(NSApplication.didBecomeActiveNotification) { model in
            if model.canChange { model.reload() }
        }
        checkForUpdate(asked: false)
    }

    private func observe(_ name: Notification.Name, _ action: @escaping @MainActor (LauncherModel) -> Void) {
        NotificationCenter.default.addObserver(forName: name, object: nil, queue: .main) { _ in
            MainActor.assumeIsolated { action(LauncherModel.shared) }
        }
    }

    private func findController() {
        let first = GCController.controllers().first
        controller = first.map { $0.vendorName ?? "Controller" }
        pad = PadNames.of(first)
    }

    private func findScreens() {
        screenRate = NSScreen.screens.map { $0.maximumFramesPerSecond }.max() ?? 60
    }

    var canPlay: Bool { game == .ready && canChange }
    var canChange: Bool { !isRunning && copying == nil && adding == nil && updating == nil }

    var recommendation: String {
        "Detected \(chip), \(screenRate) Hz screen. Recommended: \(Preset.recommended(chip: chip).size)"
    }

    // Settings

    private func applyFirstStart() {
        guard let values = try? SettingsFile.values() else { return }
        let pairs = Preset.firstStart(values, chip: chip)
        if !pairs.isEmpty { try? SettingsFile.set(pairs) }
    }

    func reload() {
        if demo { return }
        let values: [String: String]
        do {
            values = try SettingsFile.values()
        } catch {
            game = .problem("settings.ini cannot be read: \(error.localizedDescription)")
            return
        }
        picture = Picture(values)
        fps = Picture.choice(values["fps"], [0, 30, 60, 90, 120], 60)
        fullScreen = values["fullscreen"] != "0"
        stretched = values["picture"] == "fill"
        metalHud = values["metal_hud"] == "1"
        detailedLog = values["launcher_debug"] == "1"
        savedName = PlayerName.clean(values["player_name"] ?? "")
        if PlayerName.clean(playerName) != savedName { playerName = savedName }
        menuHelpSeen = values["launcher_menu_help"] == "1"
        hdTextures = values["hd_textures"] != "0"
        keys = KeyMap.load(values)
        var root = values["game_root"] ?? ""
        // RecompLauncher can move the whole folder.
        if Places.managed != nil, !FileManager.default.fileExists(atPath: root + "/default.xex"),
           FileManager.default.fileExists(atPath: DiscCopy.target.path + "/default.xex") { root = DiscCopy.target.path }
        if root != gameRoot || root.isEmpty { game = .none }
        gameRoot = root

        let path = values["hd_pack"] ?? ""
        hasHDPath = !path.isEmpty
        let standard = Places.settings.deletingLastPathComponent().appendingPathComponent("textures_hd.pak").path
        var isFolder: ObjCBool = false
        let found = FileManager.default.fileExists(atPath: path.isEmpty ? standard : path, isDirectory: &isFolder)
        hdPack = found && !isFolder.boolValue ? .installed : (path.isEmpty ? .none : .missing)
        checkGame()
        findPacks()
    }

    private func findPacks() {
        packsNumber += 1
        let number = packsNumber
        Task {
            let found = await Task.detached { Packs.list() }.value
            if number == self.packsNumber { self.packs = found }
        }
    }

    /// While the player types. Setting `playerName` in its own didSet does not call it again.
    private func savePlayerName() {
        let typed = PlayerName.allowed(playerName)
        if typed != playerName { playerName = typed }
        let name = PlayerName.clean(typed)
        if name != savedName { save("player_name", name) }
    }

    func save(_ pairs: [SettingsFile.Pair]) {
        if demo { return }
        do {
            try SettingsFile.set(pairs)
        } catch {
            show("The setting was not saved", error.localizedDescription)
        }
        reload()
    }

    func save(_ key: String, _ value: String) { save([(key, value)]) }
    func save(_ key: String, _ value: Bool) { save([(key, value ? "1" : "0")]) }

    private func checkGame() {
        checkNumber += 1
        guard !gameRoot.isEmpty else { return }
        if game == .none { game = .checking }
        let number = checkNumber
        let root = gameRoot
        Task {
            let problem = await Task.detached { GameFolder.problem(in: root) }.value
            guard number == self.checkNumber else { return }
            if let problem { self.game = .problem(problem) } else { self.game = .ready }
        }
    }

    // Keys

    func capture(_ id: String) {
        let same = capturing == id
        stopCapture()
        if same { return }
        capturing = id
        keyMonitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { event in
            MainActor.assumeIsolated { LauncherModel.shared.take(event) }
            return nil
        }
    }

    func stopCapture() {
        if let keyMonitor { NSEvent.removeMonitor(keyMonitor) }
        keyMonitor = nil
        capturing = nil
    }

    private func take(_ event: NSEvent) {
        guard let id = capturing, !event.isARepeat else { return }
        let name = KeyMap.names[event.keyCode] ?? ""
        if name == "Escape" {
            stopCapture()
            return
        }
        let flags = event.modifierFlags
        if name.isEmpty || KeyMap.reserved.contains(name) || flags.contains(.command) {
            NSSound.beep()
            return
        }
        var chord = ""
        if flags.contains(.shift) { chord += "Shift+" }
        if flags.contains(.control) { chord += "Ctrl+" }
        if flags.contains(.option) { chord += "Alt+" }
        stopCapture()
        saveKeys(KeyMap.assign(chord + name, to: id, in: keys))
    }

    func resetKeys() {
        stopCapture()
        saveKeys(KeyMap.defaults())
    }

    private func saveKeys(_ new: [String: String]) {
        var pairs: [SettingsFile.Pair] = []
        for input in KeyMap.inputs {
            if let text = new[input.id], text != keys[input.id] { pairs.append(("launcher_key_\(input.id)", text)) }
        }
        if !pairs.isEmpty { save(pairs) }
    }

    // Choosing files

    private func choose(_ message: String, types: [UTType], files: Bool = true, folders: Bool, start: URL? = nil) -> URL? {
        let panel = NSOpenPanel()
        panel.message = message
        panel.prompt = "Choose"
        panel.canChooseFiles = files
        panel.canChooseDirectories = folders
        panel.allowsMultipleSelection = false
        panel.allowedContentTypes = types
        if let start { panel.directoryURL = start }
        return panel.runModal() == .OK ? panel.url : nil
    }

    func chooseGame() {
        let types = [UTType("public.iso-image"), UTType(filenameExtension: "iso")].compactMap { $0 }
        let text = "Choose your own copy of the game: the folder with default.xex, or a disc image (ISO)."
        guard let url = choose(text, types: types, folders: true) else { return }
        let isFolder = (try? url.resourceValues(forKeys: [.isDirectoryKey]))?.isDirectory ?? false
        if isFolder {
            GameFolder.addUpdate(to: url.path)
            save("game_root", url.path)
        } else { copyDisc(url) }
    }

    func chooseHDPack() {
        let types = [UTType(filenameExtension: "pak")].compactMap { $0 }
        guard let url = choose("Choose the HD texture pack (textures_hd.pak).", types: types, folders: false) else { return }
        // The first bytes of the format the game reads (render/metal/core/hd_pack.h).
        guard LogFiles.start(of: url, bytes: 8) == "PGR4HDP1" else {
            show("This is not the HD texture pack", "The file is called textures_hd.pak and is about 6.5 GB. Check that the download is complete.")
            return
        }
        save([("hd_pack", url.path), ("hd_textures", "1")])
        if sheet == .hdHelp { sheet = nil }
    }

    private func copyDisc(_ image: URL) {
        if FileManager.default.fileExists(atPath: DiscCopy.target.path) {
            guard ask("Copy the game again?", "The earlier copy moves to the Trash when the new one is complete.", "Copy") else { return }
        }
        let copy = DiscCopy()
        copying = copy
        copyPart = 0
        copyText = "Checking the disc image"
        DispatchQueue.global(qos: .userInitiated).async {
            var failure: String?
            do {
                try copy.run(image: image) { done, total in
                    DispatchQueue.main.async {
                        MainActor.assumeIsolated { LauncherModel.shared.copied(done, of: total) }
                    }
                }
            } catch {
                failure = error.localizedDescription
            }
            let result = failure
            DispatchQueue.main.async {
                MainActor.assumeIsolated { LauncherModel.shared.copyEnded(copy, failure: result) }
            }
        }
    }

    private func copied(_ done: Int64, of total: Int64) {
        copyPart = total > 0 ? min(1, Double(done) / Double(total)) : 0
        let sizes = [done, total].map { ByteCountFormatter.string(fromByteCount: $0, countStyle: .file) }
        copyText = "Copying the game: \(sizes[0]) of \(sizes[1])"
    }

    private func copyEnded(_ copy: DiscCopy, failure: String?) {
        copying = nil
        if let failure {
            if !copy.isCancelled { show("The game was not copied", failure) }
            reload()
        } else {
            game = .none  // the same path may hold new files
            save("game_root", DiscCopy.target.path)
        }
    }

    // Downloadable content

    func choosePacks() {
        guard canChange, gameIsClosed() else { return }
        let panel = NSOpenPanel()
        panel.message = "Choose the package files, or a folder that holds them. Folders inside it are searched too."
        panel.prompt = "Add"
        panel.canChooseFiles = true
        panel.canChooseDirectories = true
        panel.allowsMultipleSelection = true
        guard panel.runModal() == .OK, !panel.urls.isEmpty else { return }
        addPacks(panel.urls)
    }

    private func addPacks(_ picked: [URL]) {
        let helper = HelperProgram()
        adding = helper
        addPart = 0
        packNote = "Looking for packs"
        DispatchQueue.global(qos: .userInitiated).async {
            var note = ""
            do {
                note = try Packs.add(picked, with: helper) { done, total in
                    DispatchQueue.main.async {
                        MainActor.assumeIsolated { LauncherModel.shared.packsCopied(done, of: total) }
                    }
                }
            } catch {
                note = error.localizedDescription
            }
            let result = note
            DispatchQueue.main.async {
                MainActor.assumeIsolated { LauncherModel.shared.packsEnded(result) }
            }
        }
    }

    private func packsCopied(_ done: Int64, of total: Int64) {
        addPart = total > 0 ? min(1, Double(done) / Double(total)) : 0
        let sizes = [done, total].map { ByteCountFormatter.string(fromByteCount: $0, countStyle: .file) }
        packNote = "Copying: \(sizes[0]) of \(sizes[1])"
    }

    private func packsEnded(_ note: String) {
        adding = nil
        packNote = note
        reload()
        if GameFolder.updateWaits { buildUpdateIn() }
    }

    /// The code of the title update becomes a part of the app: the same steps as an update of the app.
    func buildUpdateIn() {
        update()
        isAddingTitleUpdate = updating != nil
    }

    func removePack(_ pack: Pack) {
        guard canChange, gameIsClosed() else { return }
        let text = "The launcher's copy moves to the Trash. The file you added it from stays."
        guard ask("Remove \(pack.name)?", text, "Remove") else { return }
        do {
            try Packs.remove(pack)
            packNote = "Removed: \(pack.name)."
        } catch {
            packNote = "\(pack.name) was not removed: \(error.localizedDescription)"
        }
        reload()
    }

    /// The sheet, without the note of the last time.
    func showPacks() {
        if adding == nil { packNote = "" }
        sheet = .packs
    }

    // Playing

    private var isGameOpen: Bool {
        let path = Places.game.resolvingSymlinksInPath().path
        return NSWorkspace.shared.runningApplications.contains { $0.executableURL?.resolvingSymlinksInPath().path == path }
    }

    /// For everything that must not happen while the game is open, also when another launcher started it.
    private func gameIsClosed() -> Bool {
        if isRunning || isGameOpen {
            show("The game is open", "Quit it first.")
            return false
        }
        return true
    }

    /// For tests: PGR4_LAUNCHER_PLAY="<more options for the game>" presses Play by itself.
    static let testArguments: [String]? = ProcessInfo.processInfo.environment["PGR4_LAUNCHER_PLAY"].map {
        $0.split(separator: " ").map(String.init)
    }

    func play() {
        reload()
        guard canPlay, gameIsClosed() else { return }
        if !menuHelpSeen {
            sheet = .menuHelp
            return
        }
        launch()
    }

    func menuHelpRead() {
        sheet = nil
        save("launcher_menu_help", true)
        menuHelpSeen = true  // also when the file cannot be written
        // The sheet first, the launcher hides when the game starts.
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.4) {
            MainActor.assumeIsolated { LauncherModel.shared.launch() }
        }
    }

    private func launch() {
        guard canPlay, gameIsClosed() else { return }
        do {
            try start()
        } catch {
            gameEnded(failure: nil, crashed: false, log: nil)
            show("The game could not be started", error.localizedDescription)
        }
    }

    private func start() throws {
        let system = ProcessInfo.processInfo
        let settings = picture.pairs.map { "\($0.key)=\($0.value)" }.joined(separator: " ")
        let begin = ISO8601DateFormatter().string(from: Date())
        let log = try LogFiles.create("pgr4", "log", """
        PGR4 \(AppInfo.name) \(AppInfo.commit), macOS \(system.operatingSystemVersionString)
        fps=\(fps) fullscreen=\(fullScreen) \(settings)
        launcher: start \(begin)

        """)
        // Appending: the game and the launcher write into the same file.
        let descriptor = open(log.path, O_WRONLY | O_APPEND)
        guard descriptor >= 0 else { throw LauncherError("The log file cannot be written.") }
        let output = FileHandle(fileDescriptor: descriptor, closeOnDealloc: true)
        defer { try? output.close() }

        // The real program inside the bundle, not a copy or a script: this is how macOS finds Info.plist for Game Mode.
        let game = Process()
        game.executableURL = Places.game
        game.currentDirectoryURL = Places.support
        game.arguments = [
            "--gpu.driver=null", "--title.game_root=\(gameRoot)", "--gpu.xenos.readback_resolve=fast",
            "--gpu.xenos.readback_memexport=true", "--hid.drivers=sdl3", "--hid.mnk_mode=true",
            "--ui.fullscreen=\(fullScreen)",
            "--app.root=\(Places.support.path)",  // saves and logs never go into the signed app
        ] + KeyMap.arguments(keys) + (Self.testArguments ?? [])
        var environment = system.environment
        // Apple's own overlay with frame rate, GPU time and memory.
        environment["MTL_HUD_ENABLED"] = metalHud ? "1" : nil
        environment["SDL_VIDEO_MAC_FULLSCREEN_SPACES"] = "1"  // Game Mode needs a real full screen space
        if detailedLog { environment["PGR4_LIVE_LOG"] = Places.liveLog.path }
        if Places.settingsOverride != nil || Places.managed != nil { environment["PGR4_SETTINGS"] = Places.settings.path }
        if let data = Places.managed { environment["PGR4_CACHE"] = data.appendingPathComponent("cache").path }
        game.environment = environment
        game.standardInput = FileHandle.nullDevice
        game.standardOutput = output
        game.standardError = output
        game.terminationHandler = { ended in
            let status = ended.terminationStatus
            let crashed = ended.terminationReason == .uncaughtSignal
            var failure: String?
            if crashed {
                let asked = [SIGTERM, SIGINT, SIGHUP].contains(status)  // someone asked it to quit
                if !asked { failure = "The game stopped because of an error (signal \(status))." }
            } else if status != 0 {
                failure = "The game ended with an error (code \(status))."
            }
            let result = failure
            LogFiles.append("launcher: end, \(crashed ? "signal" : "code") \(status)", to: log)
            DispatchQueue.main.async {
                MainActor.assumeIsolated { LauncherModel.shared.gameEnded(failure: result, crashed: crashed, log: log) }
            }
        }
        try FileManager.default.createDirectory(at: Places.support, withIntermediateDirectories: true)
        activity = system.beginActivity(options: [.userInitiated, .idleDisplaySleepDisabled], reason: "PGR4 is running")
        try game.run()
        LogFiles.append("launcher: pid \(game.processIdentifier)", to: log)
        process = game
        isRunning = true
        NSApp.hide(nil)
    }

    private func gameEnded(failure: String?, crashed: Bool, log: URL?) {
        if let activity { ProcessInfo.processInfo.endActivity(activity) }
        activity = nil
        process = nil
        isRunning = false
        if quitAfterGame && failure == nil {
            NSApp.terminate(nil)
            return
        }
        quitAfterGame = false
        NSApp.unhide(nil)
        NSApp.activate()
        reload()  // the menu in the game changes the settings too
        guard let failure else { return }
        problem = Problem(title: "PGR4 stopped", text: failure, log: log)
        makeReport(failure, crashed: crashed)
        present(.problem)
    }

    // Problem reports

    private func makeReport(_ reason: String, crashed: Bool) {
        report = nil
        reportError = nil
        reportNumber += 1
        let number = reportNumber
        let screens = NSScreen.screens.map { screen in
            let size = screen.frame.size
            let scale = Picture.number(Double(screen.backingScaleFactor))
            return "\(Int(size.width)) x \(Int(size.height)) at \(scale)x, \(screen.maximumFramesPerSecond) Hz"
        }.joined(separator: "; ")
        Task {
            let result = await Task.detached { () -> Result<Report, Error> in
                Result { try Report.make(reason, crashed: crashed, run: RunInfo.newest(), screen: screens) }
            }.value
            guard number == self.reportNumber else { return }
            switch result {
            case .success(let report): self.report = report
            case .failure(let error): self.reportError = error.localizedDescription
            }
        }
    }

    /// The same report without a crash, from the last start of the game.
    func reportProblem() {
        problem = Problem(title: "Report a problem", text: "The report is about the last time you played.", log: RunInfo.newest()?.log)
        makeReport("Reported by the player", crashed: false)
        present(.problem)
    }

    func showLogs() {
        try? FileManager.default.createDirectory(at: Places.logs, withIntermediateDirectories: true)
        NSWorkspace.shared.open(Places.logs)
    }

    /// Shows a sheet, and the window first if it was closed. Without a window an alert has the same choices.
    private func present(_ new: Sheet) {
        openWindow?()
        // Nothing replaces the progress of an update, or its button for the new version.
        if updating != nil || updateDone {
            sheet = .update
            return
        }
        sheet = new
        guard new == .problem else { return }
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) {
            MainActor.assumeIsolated { LauncherModel.shared.problemWithoutWindow() }
        }
    }

    private func problemWithoutWindow() {
        guard sheet == .problem, let problem, !NSApp.windows.contains(where: { $0.isVisible && $0.canBecomeMain }) else { return }
        sheet = nil
        let alert = NSAlert()
        alert.messageText = problem.title
        alert.informativeText = problem.text
        alert.addButton(withTitle: "Close")
        if problem.log != nil { alert.addButton(withTitle: "Show Log") }
        if alert.runModal() == .alertSecondButtonReturn, let log = problem.log { NSWorkspace.shared.open(log) }
    }

    // Saved games

    func backUpSaves() {
        guard gameIsClosed() else { return }
        do {
            if let folder = try Saves.backUp(Places.user, to: Places.backups) {
                show("Your saved game is backed up", "The backup is called \"\(folder.lastPathComponent)\".")
            } else {
                show("There is no saved game yet", "Play first, then you can back up your progress.")
            }
        } catch {
            show("The backup was not made", error.localizedDescription)
        }
    }

    func restoreSaves() {
        guard gameIsClosed() else { return }
        try? FileManager.default.createDirectory(at: Places.backups, withIntermediateDirectories: true)
        let text = "Choose a backup. Your current progress is backed up first."
        guard let folder = choose(text, types: [], files: false, folders: true, start: Places.backups) else { return }
        do {
            try Saves.restore(folder, to: Places.user, backups: Places.backups)
            show("Your saved game is restored", "It is the one from \"\(folder.lastPathComponent)\".")
        } catch {
            show("The backup was not restored", error.localizedDescription)
        }
    }

    func showSaves() {
        let files = FileManager.default
        try? files.createDirectory(at: Places.backups, withIntermediateDirectories: true)
        let shown = [Places.user, Places.backups].filter { files.fileExists(atPath: $0.path) }
        NSWorkspace.shared.activateFileViewerSelecting(shown)
    }

    func newGame() {
        guard gameIsClosed() else { return }
        let text = "Your progress moves into a backup. You can restore it at any time."
        guard ask("Start from the beginning?", text, "Start a New Game") else { return }
        do {
            try Saves.newGame(Places.user, backups: Places.backups)
        } catch {
            show("The saved game was not moved", error.localizedDescription)
            return
        }
        play()
    }

    // Updates

    /// Once a day by itself and then silent, or when the player asks.
    func checkForUpdate(asked: Bool) {
        if Places.isManaged {
            if asked { show("Updates come from RecompLauncher", "It keeps this game up to date.") }
            return
        }
        if updating != nil || updateDone {
            present(.update)
            return
        }
        let memory = UserDefaults.standard
        if UpdateRun.script == nil {
            if asked { show("Updates are not available", "This app is not complete. Install it again.") }
            return
        }
        // An update that was found stays offered until this app is a newer one.
        if memory.string(forKey: "updateFor") == AppInfo.identity {
            offerUpdate(memory.string(forKey: "updateNotes") ?? "")
        }
        let last = memory.object(forKey: "updateChecked") as? Date ?? .distantPast
        if !asked && abs(last.timeIntervalSinceNow) < 24 * 3600 { return }
        memory.set(Date(), forKey: "updateChecked")
        Task {
            switch await UpdateCheck.ask() {
            case .update(let notes):
                memory.set(AppInfo.identity, forKey: "updateFor")
                memory.set(notes, forKey: "updateNotes")
                self.offerUpdate(notes)
                if asked { self.present(.whatsNew) }
            case .current:
                memory.removeObject(forKey: "updateFor")
                self.updateReady = false
                if asked { self.show("PGR4 is up to date", "Version \(AppInfo.name)") }
            case .unknown:
                if asked { self.show("The check for updates got no answer", "Try again later.") }
            }
        }
    }

    private func offerUpdate(_ notes: String) {
        news = WhatsNew.news(notes, installed: WhatsNew.installed)
        updateReady = true
    }

    /// The Help menu: the new version's text when there is one, else this version's.
    func showWhatsNew() {
        if !updateReady { news = WhatsNew.sections(WhatsNew.installed) }
        present(.whatsNew)
    }

    func update() {
        guard canChange, gameIsClosed() else { return }
        let run: UpdateRun
        do {
            run = try UpdateRun()
        } catch {
            show("The update was not started", error.localizedDescription)
            return
        }
        updating = run
        updateLog = run.log
        updateLines = []
        updateError = nil
        updateDone = false
        sheet = .update
        let activity = ProcessInfo.processInfo.beginActivity(options: .userInitiated, reason: "PGR4 is being updated")
        DispatchQueue.global(qos: .userInitiated).async {
            var failure: String?
            do {
                try run.run { line in
                    DispatchQueue.main.async {
                        MainActor.assumeIsolated { LauncherModel.shared.updateSays(line) }
                    }
                }
            } catch {
                failure = error.localizedDescription
            }
            let result = failure
            DispatchQueue.main.async {
                ProcessInfo.processInfo.endActivity(activity)
                MainActor.assumeIsolated { LauncherModel.shared.updateEnded(result) }
            }
        }
    }

    private func updateSays(_ line: String) {
        updateLines.append(String(line.prefix(200)))
        if updateLines.count > 8 { updateLines.removeFirst(updateLines.count - 8) }
    }

    private func updateEnded(_ failure: String?) {
        updating = nil
        updateError = failure
        updateDone = failure == nil
        isAddingTitleUpdate = false
        if updateDone { updateReady = false }
        sheet = .update
        reload()
    }

    func stopUpdate() { updating?.stop() }

    /// This program is the old app, now in the Trash. The new one opens as soon as it has ended.
    func openNewApp() {
        // mac/setup.sh puts it where this one was, or into the usual folder: the newer one is meant.
        let usual = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Applications/PGR4.app")
        let built = { (url: URL) -> Date in
            (try? FileManager.default.attributesOfItem(atPath: url.path))?[.modificationDate] as? Date ?? .distantPast
        }
        var app = built(usual) > built(Places.app) ? usual : Places.app
        if let folder = try? String(contentsOfFile: Places.updateFolder.path + "/pgr4/out/app_folder.txt", encoding: .utf8) {
            let named = URL(fileURLWithPath: folder.trimmingCharacters(in: .whitespacesAndNewlines), isDirectory: true)
                .appendingPathComponent("PGR4.app")
            if FileManager.default.fileExists(atPath: named.path) { app = named }
        }
        let opener = Process()
        opener.executableURL = URL(fileURLWithPath: "/bin/sh")
        let script = "while kill -0 \"$1\" 2>/dev/null; do sleep 0.2; done; exec open \"$2\""
        opener.arguments = ["-c", script, "sh", String(ProcessInfo.processInfo.processIdentifier), app.path]
        do {
            try opener.run()
            exit(0)  // terminate() waits for sheets
        } catch {
            show("Open PGR4 again", "The new version is in place. Quit this window and open PGR4.")
        }
    }

    // Messages

    func ask(_ title: String, _ text: String, _ action: String) -> Bool {
        let alert = NSAlert()
        alert.messageText = title
        alert.informativeText = text
        alert.addButton(withTitle: action)
        alert.addButton(withTitle: "Cancel")
        return alert.runModal() == .alertFirstButtonReturn
    }

    /// Shows a message as soon as the current event is done. It works without a window too.
    private func show(_ title: String, _ text: String) {
        RunLoop.main.perform {
            MainActor.assumeIsolated {
                let alert = NSAlert()
                alert.messageText = title
                alert.informativeText = text
                alert.addButton(withTitle: "OK")
                alert.runModal()
            }
        }
    }

    /// For the pictures (PGR4_LAUNCHER_SNAPSHOT).
    func showDemoProblem() {
        problem = Problem(title: "PGR4 stopped", text: "The game stopped because of an error (signal 11).", log: Places.logs)
        report = Report(file: Places.logs, text: "", summary: "", title: "")
        sheet = .problem
    }
}

// MARK: - Views

@MainActor
struct Row<Control: View>: View {
    let symbol: String
    let title: String
    let detail: String
    let control: Control

    init(_ symbol: String, _ title: String, _ detail: String = "", @ViewBuilder control: () -> Control) {
        self.symbol = symbol
        self.title = title
        self.detail = detail
        self.control = control()
    }

    var body: some View {
        HStack(spacing: 12) {
            Image(systemName: symbol).foregroundStyle(.secondary).frame(width: 22).accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 2) {
                Text(title).lineLimit(1).layoutPriority(1)
                if !detail.isEmpty {
                    Text(detail).font(.caption).foregroundStyle(.secondary).lineLimit(2).truncationMode(.middle)
                }
            }
            Spacer(minLength: 12)
            control
        }
        .padding(.horizontal, 14)
        .padding(.vertical, 9)
    }
}

/// A row with a menu of choices.
@MainActor
struct ChoiceRow<Value: Hashable>: View {
    let symbol: String
    let title: String
    let detail: String
    let options: [Option<Value>]
    let value: Value
    let change: (Value) -> Void

    init(_ symbol: String, _ title: String, _ detail: String = "", _ options: [Option<Value>], _ value: Value,
         change: @escaping (Value) -> Void) {
        self.symbol = symbol
        self.title = title
        self.detail = detail
        self.options = options
        self.value = value
        self.change = change
    }

    var body: some View {
        Row(symbol, title, detail) {
            Picker(title, selection: Binding(get: { value }, set: { change($0) })) {
                ForEach(options) { option in Text(option.label).tag(option.value) }
            }
            .labelsHidden()
            .fixedSize()
        }
    }
}

@MainActor
struct SwitchRow: View {
    let symbol: String
    let title: String
    let detail: String
    let isOn: Bool
    let change: (Bool) -> Void

    init(_ symbol: String, _ title: String, _ detail: String = "", _ isOn: Bool, change: @escaping (Bool) -> Void) {
        self.symbol = symbol
        self.title = title
        self.detail = detail
        self.isOn = isOn
        self.change = change
    }

    var body: some View {
        Row(symbol, title, detail) {
            Toggle(title, isOn: Binding(get: { isOn }, set: { change($0) })).labelsHidden().toggleStyle(.switch)
        }
    }
}

/// Rows on one card.
@MainActor
struct Card<Content: View>: View {
    let title: String
    let content: Content

    init(_ title: String = "", @ViewBuilder content: () -> Content) {
        self.title = title
        self.content = content()
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            if !title.isEmpty {
                Text(title).font(.callout.weight(.semibold)).foregroundStyle(.secondary).accessibilityAddTraits(.isHeader)
            }
            VStack(spacing: 0) { content }
                .background(Color.primary.opacity(0.06), in: RoundedRectangle(cornerRadius: 10))
        }
    }
}

/// A drawn key or controller button.
@MainActor
struct KeyCap: View {
    let text: String
    let large: Bool

    init(_ text: String, large: Bool = false) {
        self.text = text
        self.large = large
    }

    var body: some View {
        let shape = RoundedRectangle(cornerRadius: large ? 12 : 5)
        Text(text)
            .font(.system(size: large ? 26 : 11, weight: .semibold, design: .rounded))
            .foregroundStyle(.primary)
            .lineLimit(1)
            .fixedSize()
            .padding(.horizontal, large ? 18 : 6)
            .frame(minWidth: large ? 64 : 20, minHeight: large ? 64 : 20)
            .background(Color(nsColor: .controlBackgroundColor), in: shape)
            .overlay(shape.strokeBorder(Color.primary.opacity(0.3), lineWidth: large ? 1.5 : 1))
            .background(shape.fill(Color.primary.opacity(0.35)).offset(y: large ? 4 : 1.5))
    }
}

@MainActor
struct PlayArea: View {
    @ObservedObject var model: LauncherModel

    var body: some View {
        VStack(spacing: 12) {
            Button(action: { model.play() }) {
                Label("Play", systemImage: "play.fill")
                    .font(.title2.weight(.semibold))
                    .frame(maxWidth: .infinity)
                    .padding(.vertical, 8)
            }
            .buttonStyle(.borderedProminent)
            .controlSize(.large)
            .keyboardShortcut(.defaultAction)
            .disabled(!model.canPlay)
            menuLine
            if model.copying != nil { copyStatus } else { status }
        }
    }

    private var menuLine: some View {
        HStack(spacing: 6) {
            Text("Graphics menu in the game:").foregroundStyle(.secondary)
            KeyCap("M")
            Text("or").foregroundStyle(.secondary)
            KeyCap(model.pad.back)
            Text("+").foregroundStyle(.secondary)
            KeyCap(model.pad.top)
        }
        .font(.callout)
        .accessibilityElement(children: .ignore)
        .accessibilityLabel("Graphics menu in the game: press M, or hold \(model.pad.back) and press \(model.pad.top) on a controller")
    }

    private var copyStatus: some View {
        VStack(spacing: 6) {
            ProgressView(value: model.copyPart)
            HStack {
                Text(model.copyText).monospacedDigit()
                Spacer()
                Button("Cancel") { model.copying?.cancel() }.buttonStyle(.link)
            }
            .font(.callout)
        }
    }

    private var status: some View {
        let line = statusLine
        return Label(line.text, systemImage: line.symbol)
            .font(.callout)
            .foregroundStyle(.secondary)
            .multilineTextAlignment(.center)
            .fixedSize(horizontal: false, vertical: true)
    }

    private var statusLine: (symbol: String, text: String) {
        if model.isRunning { return ("flag.checkered", "The game is running") }
        switch model.game {
        case .none: return ("folder", "Choose your game to begin")
        case .checking: return ("hourglass", "Checking the game")
        case .ready: return ("checkmark.circle", "Ready")
        case .problem(let reason): return ("exclamationmark.triangle", reason)
        }
    }
}

@MainActor
struct MainOptions: View {
    @ObservedObject var model: LauncherModel

    var body: some View {
        Card {
            Row("opticaldisc", "Game", gameText) {
                Button("Choose…") { model.chooseGame() }
            }
            Divider()
            presetRow
            Divider()
            ChoiceRow("speedometer", "Frame rate", rateText, Choices.rates(screen: model.screenRate, saved: model.fps), model.fps) {
                model.save("fps", String($0))
            }
            Divider()
            Row("photo.stack", "HD textures", packText) { packControl }
            Divider()
            Row("shippingbox", "Downloadable content", packsText) {
                Button(model.packs.isEmpty ? "Add…" : "Manage…") { model.showPacks() }
            }
        }
        .disabled(!model.canChange)
    }

    private var rateText: String {
        if model.fps > model.screenRate { return "\(model.fps) needs a faster screen" }
        return model.screenRate > 60 ? "Above 60 is experimental" : ""
    }

    private var packsText: String {
        if model.adding != nil { return model.packNote }
        switch model.packs.count {
        case 0: return "Packs you own"
        case 1: return model.packs[0].name
        default: return "\(model.packs.count) packs"
        }
    }

    private var gameText: String {
        if model.gameRoot.isEmpty { return "Your own copy: a folder with default.xex, or an ISO" }
        return (model.gameRoot as NSString).abbreviatingWithTildeInPath
    }

    private var presetRow: some View {
        let current = Preset.matching(model.picture)
        var options: [Option<Preset?>] = Preset.allCases.map { Option($0, $0.label) }
        if current == nil { options.append(Option(nil, "Custom")) }
        return ChoiceRow("sparkles.tv", "Graphics", model.recommendation, options, current) { preset in
            if let preset { model.save(preset.picture.pairs) }
        }
    }

    private var packText: String {
        switch model.hdPack {
        case .none: return "Not installed"
        case .missing: return "The chosen file is missing"
        case .installed: return ""
        }
    }

    @ViewBuilder private var packControl: some View {
        if model.hdPack == .installed {
            HStack(spacing: 8) {
                Menu {
                    Button("Choose Another File…") { model.chooseHDPack() }
                    if model.hasHDPath { Button("Forget This File") { model.save("hd_pack", "") } }
                } label: {
                    Image(systemName: "ellipsis.circle")
                }
                .menuStyle(.borderlessButton)
                .menuIndicator(.hidden)
                .fixedSize()
                .accessibilityLabel("HD texture file")
                Toggle("HD textures", isOn: Binding(get: { model.hdTextures }, set: { model.save("hd_textures", $0) }))
                    .labelsHidden()
                    .toggleStyle(.switch)
            }
        } else {
            Button("How to Get It…") { model.sheet = .hdHelp }
        }
    }
}

@MainActor
struct MoreOptions: View {
    @ObservedObject var model: LauncherModel

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            Card("Picture") { pictureRows }
            Card("Game") {
                Row("person", "Player name", "Shown in the game, up to 15 letters") {
                    TextField("Player name", text: $model.playerName, prompt: Text(PlayerName.standard))
                        .labelsHidden()
                        .textFieldStyle(.roundedBorder)
                        .frame(width: 150)
                }
                Divider()
                Row("gamecontroller", "Controls", controlText) {
                    Button("Show…") { model.sheet = .controls }
                }
                Divider()
                Row("externaldrive", "Saved game", "A backup is made before anything changes") { savesMenu }
            }
            Card("Diagnostics") {
                SwitchRow("gauge", "Metal HUD", "Frame rate, GPU time and memory in the game", model.metalHud) {
                    model.save("metal_hud", $0)
                }
                Divider()
                SwitchRow("doc.text.magnifyingglass", "Detailed log", "Becomes part of a report", model.detailedLog) {
                    model.save("launcher_debug", $0)
                }
            }
        }
        .disabled(!model.canChange)
    }

    private var controlText: String {
        model.controller.map { "\($0) is connected" } ?? "Keyboard. A controller works as soon as it is connected."
    }

    @ViewBuilder private var pictureRows: some View {
        ChoiceRow("aspectratio", "Resolution", "", Choices.sizes(saved: model.picture.scale), model.picture.scale) {
            model.save("render_scale", Picture.number($0))
        }
        Divider()
        ChoiceRow("square.stack.3d.down.right", "Anti-aliasing", "Smooth edges", Choices.samples, model.picture.msaa) {
            model.save("msaa", String($0))
        }
        Divider()
        ChoiceRow("road.lanes", "Texture sharpness", "A clear road in the distance", Choices.sharpness, model.picture.anisotropy) {
            model.save("anisotropy", String($0))
        }
        Divider()
        SwitchRow("wand.and.stars", "MetalFX", "Crisper edges on a large screen", model.picture.metalFX) {
            model.save("upscaler", $0 ? "metalfx" : "bilinear")
        }
        Divider()
        Group {
            ChoiceRow("arrow.left.and.right", "Picture", "Stretched fills the black bars", Choices.shapes, model.stretched) {
                model.save("picture", $0 ? "fill" : "fit")
            }
            Divider()
            SwitchRow("arrow.up.left.and.arrow.down.right", "Full screen", "", model.fullScreen) { model.save("fullscreen", $0) }
        }
    }

    private var savesMenu: some View {
        Menu("Manage") {
            Button("Back Up Now") { model.backUpSaves() }
            Button("Restore a Backup…") { model.restoreSaves() }
            Button("Show in Finder") { model.showSaves() }
            Divider()
            Button("New Game…") { model.newGame() }
        }
        .fixedSize()
    }
}

@MainActor
struct UpdateBanner: View {
    @ObservedObject var model: LauncherModel

    var body: some View {
        HStack(spacing: 10) {
            Image(systemName: "arrow.down.circle.fill").foregroundStyle(accent).accessibilityHidden(true)
            Text("A new version is ready")
            Spacer()
            Button("Update…") { model.showWhatsNew() }.buttonStyle(.borderedProminent).disabled(!model.canChange)
        }
        .padding(.horizontal, 24)
        .padding(.vertical, 8)
        .background(accent.opacity(0.1))
    }
}

@MainActor
struct Footer: View {
    @ObservedObject var model: LauncherModel

    var body: some View {
        VStack(spacing: 6) {
            HStack(spacing: 18) {
                Button("Report a problem") { model.reportProblem() }
                Button("Show logs") { model.showLogs() }
                Button(action: { NSWorkspace.shared.open(coffeeURL) }) {
                    Label("Buy me a coffee", systemImage: "cup.and.saucer")
                }
            }
            .buttonStyle(.link)
            .font(.callout)
            HStack(spacing: 8) {
                Text("Zen Recomp, version \(AppInfo.name)").foregroundStyle(.secondary)
                if !Places.isManaged {
                    Button(model.updateReady ? "Update now" : "Check for updates") {
                        if model.updateReady { model.showWhatsNew() } else { model.checkForUpdate(asked: true) }
                    }
                    .buttonStyle(.link)
                    .disabled(!model.canChange)
                }
            }
            .font(.callout)
        }
        .padding(.horizontal, 16)
        .padding(.vertical, 10)
    }
}

// MARK: - Sheets

@MainActor
struct SheetTitle: View {
    let symbol: String
    let title: String
    let text: String

    init(_ symbol: String, _ title: String, _ text: String = "") {
        self.symbol = symbol
        self.title = title
        self.text = text
    }

    var body: some View {
        HStack(alignment: .top, spacing: 12) {
            Image(systemName: symbol).font(.title2).foregroundStyle(accent).accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 4) {
                Text(title).font(.title3.weight(.semibold)).accessibilityAddTraits(.isHeader)
                if !text.isEmpty {
                    Text(text).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
                }
            }
            Spacer(minLength: 0)
        }
    }
}

@MainActor
struct MenuHelpSheet: View {
    @ObservedObject var model: LauncherModel

    var body: some View {
        VStack(spacing: 22) {
            Text("Change the graphics while you play").font(.title2.weight(.semibold)).multilineTextAlignment(.center)
            VStack(spacing: 10) {
                KeyCap("M", large: true)
                Text("on the keyboard").foregroundStyle(.secondary)
            }
            Text("or").foregroundStyle(.secondary)
            VStack(spacing: 10) {
                HStack(spacing: 12) {
                    KeyCap(model.pad.back, large: true)
                    Text("+").font(.title)
                    KeyCap(model.pad.top, large: true)
                }
                Text("on a controller: hold \(model.pad.back), then press \(model.pad.top)").foregroundStyle(.secondary)
            }
            Text("The same buttons close the menu. F1 works too.").font(.callout).foregroundStyle(.secondary)
            Button(action: { model.menuHelpRead() }) {
                Text("Got it, play").font(.headline).frame(maxWidth: .infinity).padding(.vertical, 4)
            }
            .buttonStyle(.borderedProminent)
            .controlSize(.large)
            .keyboardShortcut(.defaultAction)
        }
        .padding(28)
        .frame(width: 420)
    }
}

@MainActor
struct HDHelpSheet: View {
    @ObservedObject var model: LauncherModel

    var body: some View {
        VStack(alignment: .leading, spacing: 18) {
            SheetTitle("photo.stack", "HD textures", "An optional pack made by another project, PGR4 2026. You download it from them.")
            step(1, "Open their page, go to Releases and download textures_hd.pak (about 6.5 GB).") {
                Button("Open Their Page") { NSWorkspace.shared.open(hdProjectURL) }
            }
            step(2, "Choose the downloaded file here. It stays where it is.") {
                Button("Choose…") { model.chooseHDPack() }
            }
            HStack {
                Spacer()
                Button("Close") { model.sheet = nil }.keyboardShortcut(.cancelAction)
            }
        }
        .padding(24)
        .frame(width: 440)
    }

    private func step<Action: View>(_ number: Int, _ text: String, @ViewBuilder action: () -> Action) -> some View {
        HStack(alignment: .top, spacing: 12) {
            Text("\(number)").font(.title2.weight(.bold)).foregroundStyle(accent).frame(width: 22)
            VStack(alignment: .leading, spacing: 8) {
                Text(text).fixedSize(horizontal: false, vertical: true)
                action()
            }
        }
    }
}

@MainActor
struct ControlsSheet: View {
    @ObservedObject var model: LauncherModel

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            SheetTitle("gamecontroller", "Controls", """
            On a controller: right trigger accelerates, left trigger brakes, the left stick steers. \
            For the keyboard, click a key and press the new one. Esc cancels.
            """)
            ScrollView {
                VStack(spacing: 0) {
                    ForEach(KeyMap.inputs) { input in
                        keyRow(input)
                        Divider()
                    }
                    HStack {
                        Text("Graphics menu")
                        Spacer()
                        Text("M  or  F1").foregroundStyle(.secondary)
                    }
                    .padding(.vertical, 8)
                }
                .padding(.trailing, 12)
            }
            .frame(height: 340)
            HStack {
                Button("Reset Keys") { model.resetKeys() }.disabled(model.keys == KeyMap.defaults())
                Spacer()
                Button("Done") { model.sheet = nil }.keyboardShortcut(.defaultAction)
            }
        }
        .padding(24)
        .frame(width: 440)
        .onDisappear { model.stopCapture() }
    }

    private func keyRow(_ input: KeyMap.Input) -> some View {
        let keys = KeyMap.display(model.keys[input.id] ?? input.standard)
        let text = model.capturing == input.id ? "Press a key…" : keys
        return HStack {
            Text(input.label)
            Spacer()
            Button(action: { model.capture(input.id) }) { Text(text).frame(minWidth: 120) }
                .accessibilityLabel("\(input.label): \(text)")
        }
        .padding(.vertical, 5)
    }
}

@MainActor
struct PacksSheet: View {
    @ObservedObject var model: LauncherModel

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            SheetTitle("shippingbox", "Downloadable content", """
            Add the package files you own, or a folder that holds them. They are copied, your files stay as they are.
            """)
            if !AppInfo.hasUpdate {
                Text(needsUpdate)
                    .font(.callout)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
            list
            if model.adding != nil { ProgressView(value: model.addPart) }
            if !model.packNote.isEmpty {
                Text(model.packNote)
                    .font(.callout)
                    .monospacedDigit()
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
            HStack {
                if let adding = model.adding {
                    Button("Cancel") { adding.cancel() }
                } else {
                    Button("Add…") { model.choosePacks() }.disabled(!model.canChange)
                    if GameFolder.updateWaits && !Places.isManaged {
                        Button("Build In Title Update 2") { model.buildUpdateIn() }.disabled(!model.canChange)
                    }
                }
                Spacer()
                Button("Done") { model.sheet = nil }.keyboardShortcut(.defaultAction).disabled(model.adding != nil)
            }
        }
        .padding(24)
        .frame(width: 440)
        .interactiveDismissDisabled(model.adding != nil)
    }

    private var needsUpdate: String {
        if Places.isManaged { return "The Premium Challenge Pack needs the game's title update 2. Choose it in RecompLauncher." }
        return """
        The Premium Challenge Pack needs the game's title update 2. Add both files here: \
        the update is then built into the game, which takes 5 to 20 minutes.
        """
    }

    private var list: some View {
        ScrollView {
            VStack(spacing: 0) {
                if model.packs.isEmpty {
                    Text("Nothing added yet").foregroundStyle(.secondary).frame(maxWidth: .infinity).padding(.vertical, 24)
                }
                ForEach(model.packs) { pack in
                    if pack != model.packs.first { Divider() }
                    row(pack)
                }
            }
            .background(Color.primary.opacity(0.06), in: RoundedRectangle(cornerRadius: 10))
        }
        .frame(height: 230)
    }

    private func row(_ pack: Pack) -> some View {
        HStack(spacing: 10) {
            VStack(alignment: .leading, spacing: 2) {
                Text(pack.name).lineLimit(1).truncationMode(.middle)
                Text(pack.isWhole ? pack.size : "Not complete. Add it again.").font(.caption).foregroundStyle(.secondary)
            }
            Spacer(minLength: 12)
            Button(action: { model.removePack(pack) }) { Image(systemName: "trash") }
                .buttonStyle(.borderless)
                .disabled(!model.canChange)
                .help("Remove")
                .accessibilityLabel("Remove \(pack.name)")
        }
        .padding(.horizontal, 14)
        .padding(.vertical, 8)
    }
}

@MainActor
struct ProblemSheet: View {
    @ObservedObject var model: LauncherModel

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            SheetTitle("exclamationmark.bubble", model.problem?.title ?? "", model.problem?.text ?? "")
            Text("""
            You can post a report on GitHub. It has your Mac model, macOS version, settings and the end of the game log. \
            Your name, folders and network addresses are taken out. Nothing is sent until you post it yourself.
            """)
            .fixedSize(horizontal: false, vertical: true)
            if let error = model.reportError {
                Text("The report could not be written: \(error)").foregroundStyle(.secondary)
            } else if let report = model.report {
                Button("See exactly what will be sent") { NSWorkspace.shared.open(report.file) }.buttonStyle(.link)
                Text("The report is copied when you press the button. Paste it into the page that opens, or drag the file there.")
                    .font(.callout)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            } else {
                HStack(spacing: 8) {
                    ProgressView().controlSize(.small)
                    Text("Preparing the report").foregroundStyle(.secondary)
                }
            }
            HStack {
                if let log = model.problem?.log {
                    Button("Show Log") { NSWorkspace.shared.open(log) }
                }
                Spacer()
                Button("Close") { model.sheet = nil }.keyboardShortcut(.cancelAction)
                Button("Report on GitHub") { model.report?.openIssue() }
                    .buttonStyle(.borderedProminent)
                    .disabled(model.report == nil)
            }
        }
        .padding(24)
        .frame(width: 460)
    }
}

@MainActor
struct WhatsNewSheet: View {
    @ObservedObject var model: LauncherModel

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            SheetTitle("sparkles", model.updateReady ? "A new version is ready" : "What’s new")
            ScrollView {
                VStack(alignment: .leading, spacing: 14) {
                    if model.news.isEmpty { Text("There is no text for this version.").foregroundStyle(.secondary) }
                    ForEach(model.news) { part in section(part) }
                }
                .frame(maxWidth: .infinity, alignment: .leading)
            }
            .frame(height: 260)
            if model.updateReady {
                Text("The game is built again on this Mac from your own files. This can take up to 20 minutes. Your saved game and settings stay.")
                    .font(.callout)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
            HStack {
                Spacer()
                Button(model.updateReady ? "Later" : "Close") { model.sheet = nil }.keyboardShortcut(.cancelAction)
                if model.updateReady {
                    Button("Update Now") { model.update() }
                        .buttonStyle(.borderedProminent)
                        .keyboardShortcut(.defaultAction)
                        .disabled(!model.canChange)
                }
            }
        }
        .padding(24)
        .frame(width: 440)
    }

    /// **Bold** and links as they are on GitHub.
    private func marked(_ line: String) -> AttributedString {
        (try? AttributedString(markdown: line)) ?? AttributedString(line)
    }

    private func section(_ part: WhatsNew.Section) -> some View {
        VStack(alignment: .leading, spacing: 6) {
            Text(part.title).font(.headline)
            ForEach(Array(part.lines.enumerated()), id: \.offset) { _, line in
                HStack(alignment: .firstTextBaseline, spacing: 8) {
                    Text("•").foregroundStyle(accent)
                    Text(marked(line)).fixedSize(horizontal: false, vertical: true)
                }
            }
        }
    }
}

@MainActor
struct UpdateSheet: View {
    @ObservedObject var model: LauncherModel

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            SheetTitle("arrow.down.circle", title, model.updateError ?? "")
            if model.updating != nil { ProgressView().progressViewStyle(.linear) }
            Text(model.updateLines.joined(separator: "\n"))
                .font(.caption.monospaced())
                .foregroundStyle(.secondary)
                .lineLimit(8)
                .truncationMode(.tail)
                .frame(maxWidth: .infinity, minHeight: 120, alignment: .topLeading)
            HStack {
                if let log = model.updateLog { Button("Show Log") { NSWorkspace.shared.open(log) } }
                Spacer()
                if model.updating != nil {
                    Button("Stop") { model.stopUpdate() }
                } else if model.updateDone {
                    Button("Open the New Version") { model.openNewApp() }
                        .buttonStyle(.borderedProminent)
                        .keyboardShortcut(.defaultAction)
                } else {
                    Button("Close") { model.sheet = nil }.keyboardShortcut(.cancelAction)
                }
            }
        }
        .padding(24)
        .frame(width: 460)
        .interactiveDismissDisabled(model.updating != nil || model.updateDone)
    }

    private var title: String {
        if model.updating != nil { return model.isAddingTitleUpdate ? "Building in title update 2" : "Updating PGR4" }
        return model.updateDone ? "The new version is ready" : "Not updated"
    }
}

// MARK: - Window

@MainActor
struct ContentView: View {
    @ObservedObject var model: LauncherModel
    @Environment(\.openWindow) private var openWindow

    var body: some View {
        VStack(spacing: 0) {
            if model.updateReady { UpdateBanner(model: model) }
            PlayArea(model: model).padding(.horizontal, 24).padding(.vertical, 18)
            Divider()
            options
            Divider()
            Footer(model: model)
        }
        .frame(width: 480)
        .frame(minHeight: 560, idealHeight: 630, maxHeight: 1200)
        .tint(accent)
        .sheet(item: $model.sheet) { sheet in content(sheet).tint(accent) }
        .onAppear {
            let open = openWindow
            model.openWindow = { open(id: "main") }
            Snapshot.start(model)
            if LauncherModel.testArguments != nil {
                DispatchQueue.main.asyncAfter(deadline: .now() + 3) { MainActor.assumeIsolated { LauncherModel.shared.play() } }
            }
        }
    }

    private var options: some View {
        ScrollViewReader { reader in
            ScrollView {
                VStack(alignment: .leading, spacing: 14) {
                    MainOptions(model: model)
                    moreButton.id("more")
                    if model.showMore { MoreOptions(model: model) }
                }
                .padding(.horizontal, 24)
                .padding(.vertical, 16)
            }
            .onChange(of: model.showMore) { _, open in
                if open { withAnimation { reader.scrollTo("more", anchor: .top) } }
            }
        }
    }

    private var moreButton: some View {
        Button(action: { model.showMore.toggle() }) {
            HStack(spacing: 8) {
                Image(systemName: model.showMore ? "chevron.down" : "chevron.right").frame(width: 14)
                Text("More options")
                Spacer()
            }
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .accessibilityValue(model.showMore ? "open" : "closed")
    }

    @ViewBuilder private func content(_ sheet: LauncherModel.Sheet) -> some View {
        switch sheet {
        case .menuHelp: MenuHelpSheet(model: model)
        case .hdHelp: HDHelpSheet(model: model)
        case .controls: ControlsSheet(model: model)
        case .packs: PacksSheet(model: model)
        case .problem: ProblemSheet(model: model)
        case .whatsNew: WhatsNewSheet(model: model)
        case .update: UpdateSheet(model: model)
        }
    }
}

// MARK: - Checks

/// PGR4_LAUNCHER_SNAPSHOT=<folder>: pictures of the windows with made-up values, then the end.
/// With PGR4_LAUNCHER_SNAPSHOT_UPDATE=1: looks for a new version and installs it, with pictures of every step.
@MainActor
enum Snapshot {
    nonisolated static let folder: URL? = {
        let path = ProcessInfo.processInfo.environment["PGR4_LAUNCHER_SNAPSHOT"] ?? ""
        return path.isEmpty ? nil : URL(fileURLWithPath: path, isDirectory: true)
    }()
    private static var started = false

    static func start(_ model: LauncherModel) {
        guard let folder, !started else { return }
        started = true
        Task { await take(model, folder) }
    }

    private static func pause(_ seconds: Double) async {
        try? await Task.sleep(nanoseconds: UInt64(seconds * 1_000_000_000))
    }

    private static func take(_ model: LauncherModel, _ folder: URL) async {
        try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        var good = true
        if ProcessInfo.processInfo.environment["PGR4_LAUNCHER_SNAPSHOT_UPDATE"] == "1" {
            await pause(2)
            good = shoot("update-1-start", folder) && good
            model.checkForUpdate(asked: true)
            for _ in 0..<30 where !model.updateReady { await pause(1) }
            await pause(1.5)
            good = shoot("update-2-news", folder) && model.updateReady
            model.sheet = nil
            await pause(1)
            good = shoot("update-3-button", folder) && good
            model.update()
            await pause(4)
            good = shoot("update-4-running", folder) && good
            while model.updating != nil { await pause(1) }
            await pause(1.5)
            good = shoot("update-5-end", folder) && good && model.updateDone
            print(good ? "Updated" : "Not updated: \(model.updateError ?? "no new version was found")")
            exit(good ? 0 : 1)
        }
        for ending in [""] {
            await pause(0.5)
            model.showMore = true
            await pause(0.5)
            model.showMore = false
            await pause(1.5)
            good = shoot("main\(ending)", folder) && good
            model.showMore = true
            await pause(1)
            good = shoot("more-options\(ending)", folder) && good
            resize(1100)
            await pause(1)
            good = shoot("more-options-full\(ending)", folder) && good
            resize(630)
            model.showMore = false
            model.sheet = .menuHelp
            await pause(1.5)
            good = shoot("menu-help\(ending)", folder) && good
            model.sheet = nil
            await pause(1)
            model.sheet = .packs
            await pause(1.5)
            good = shoot("packs\(ending)", folder) && good
            model.sheet = nil
            await pause(1)
            model.showDemoProblem()
            await pause(1.5)
            good = shoot("crash\(ending)", folder) && good
            model.sheet = nil
            await pause(1)
        }
        print(good ? "Pictures are in \(folder.path)" : "Some pictures could not be made")
        exit(good ? 0 : 1)
    }

    private static var window: NSWindow? { NSApp.windows.first { $0.isVisible && $0.sheetParent == nil && $0.canBecomeMain } }

    private static func resize(_ height: CGFloat) { window?.setContentSize(NSSize(width: 480, height: height)) }

    private static func shoot(_ name: String, _ folder: URL) -> Bool {
        guard let window, let view = (window.attachedSheet ?? window).contentView,
              let content = view.bitmapImageRepForCachingDisplay(in: view.bounds) else { return false }
        view.cacheDisplay(in: view.bounds, to: content)
        let image = NSImage(size: view.bounds.size)
        image.lockFocus()
        view.effectiveAppearance.performAsCurrentDrawingAppearance {
            NSColor.windowBackgroundColor.setFill()
            NSRect(origin: .zero, size: view.bounds.size).fill()
        }
        content.draw(in: NSRect(origin: .zero, size: view.bounds.size), from: .zero, operation: .sourceOver, fraction: 1,
                     respectFlipped: false, hints: nil)
        image.unlockFocus()
        guard let data = image.tiffRepresentation, let bitmap = NSBitmapImageRep(data: data),
              let png = bitmap.representation(using: .png, properties: [:]) else { return false }
        return (try? png.write(to: folder.appendingPathComponent(name + ".png"))) != nil
    }
}

/// PGR4_LAUNCHER_SELFTEST=1: checks what needs no window. All names in it are made up.
enum SelfTest {
    static func run() -> Int32 {
        var count = 0
        var failed = 0
        func check(_ good: Bool, _ what: String) {
            count += 1
            if !good {
                failed += 1
                print("FAILED: \(what)")
            }
        }
        scrubber(check)
        settings(check)
        controls(check)
        reports(check)
        saves(check)
        packs(check)
        print(failed == 0 ? "Self check: all \(count) are good" : "Self check: \(failed) of \(count) failed")
        return failed == 0 ? 0 : 1
    }

    private typealias Check = (Bool, String) -> Void

    private static func packs(_ check: Check) {
        let pack = Packs.parse("pack\t196608\tok\ta b/c\tVehicle Pack 1")
        check(pack == Pack(path: "a b/c", name: "Vehicle Pack 1", bytes: 196_608, isWhole: true), "a pack")
        check(Packs.parse("pack\t1\tincomplete\tc\tX")?.isWhole == false && Packs.parse("copied\t5") == nil, "other lines")
        var result = Packs.AddResult()
        check(result.text == "Nothing for PGR4 was found there.", "nothing found")
        for line in ["added\tOne", "already\tTwo", "other\t7", "foreign\t2", "refused\tx.bin\tthis is not a package", "new\tword"] {
            result.take(line.components(separatedBy: "\t"))
        }
        let parts = ["Added: One.", "One pack was already here.", "x.bin: this is not a package.", "7 that", "2 of other games"]
        for part in parts { check(result.text.contains(part), "adding: \(part) in \(result.text)") }
        var withUpdate = Packs.AddResult()
        withUpdate.take(["update", "TU_1"])
        check(withUpdate.update == .seen, "a title update among the files")
        withUpdate.update = .stored
        check(withUpdate.text == "Title update 2 is ready to be built in.", "a stored title update: \(withUpdate.text)")
        check(Packs.folder.lastPathComponent == "DLC", "the folder of the packs")
        // The helper programs are there and answer (only in the app).
        guard FileManager.default.fileExists(atPath: Places.programs.appendingPathComponent("dlc").path) else { return }
        let empty = FileManager.default.temporaryDirectory.appendingPathComponent("pgr4-selftest-\(UUID().uuidString)")
        defer { try? FileManager.default.removeItem(at: empty) }
        do {
            try FileManager.default.createDirectory(at: empty, withIntermediateDirectories: true)
            try HelperProgram().run("dlc", ["list", empty.path]) { line in check(false, "dlc list: \(line)") }
            try Data("XEX1".utf8).write(to: empty.appendingPathComponent("default.xex"))
        } catch {
            check(false, "dlc: \(error.localizedDescription)")
        }
        let problem = GameFolder.problem(in: empty.path)
        check(problem?.hasPrefix("This is a different version") == true, "game check: \(problem ?? "no problem")")
    }

    private static func scrubber(_ check: Check) {
        var who = Scrubber.Identity()
        who.folders = [("/Users/example", "~"), ("/Volumes/Blue Box/Games/PGR4", "<game folder>"), ("/Users/example/My Packs/a.pak", "<HD pack>")]
        who.names = ["example", "Ann Example", "Ann’s MacBook Air", "Anns-MacBook-Air.local", "Max"]
        who.disks = ["Blue Box", "Macintosh HD"]
        who.codes = ["C02XK1ABCDEF"]
        let gone: [(String, String)] = [
            ("open /Users/example/Library/x.log", "example"), ("open /Users/example2/x", "example2"),
            ("root /Volumes/Blue Box/Games/PGR4/data", "Blue"), ("/Volumes/Red Disk/a", "Red"),
            ("pack /Users/example/My Packs/a.pak", "Packs"), ("file:///Users/example/My%20Packs/a.pak", "Packs"),
            ("name EXAMPLE here", "example"), ("by Ann Example.", "example"), ("only Example", "example"),
            ("host Anns-MacBook-Air", "anns"), ("Ann's AirPods", "ann"), ("audio: Zoe’s AirPods Pro", "zoe"),
            ("hello Max!", "max"), ("disk Blue Box", "blue"), ("mail ann.b+c@example.org ok", "example.org"),
            ("ip 203.0.113.16:80", "203"), ("ip fe80::1%en0 up", "fe80"), ("ip 2001:db8:0:0:0:0:0:1", "2001"),
            ("mac a4:83:e7:01:02:03", "a4:83"), ("id 12F3C645-8B80-317C-B91E-460D3059C752", "12F3"),
            ("pad 030000004c050000e60c000000006800", "4c05"), ("sn C02XK1ABCDEF", "C02X"), ("Serial Number: ZZ91", "ZZ91"),
            ("at 2026-12-25 17:15:35.73 +0100", "+0100"), ("/var/folders/ab/xyz123/T/q", "xyz123"),
        ]
        for (text, word) in gone {
            let result = Scrubber.clean(text, who)
            check(result.range(of: word, options: .caseInsensitive) == nil, "scrub: \(text) -> \(result)")
        }
        let kept = [
            "Apple M4 Max, 48 GB", "rex::ThreadStop at 0x00000003701c0000", "17:15:35 frame 12", "std::vector<int> a::b",
            "MacBookAir10,1", "Macintosh HD", "macOS 26.3.1", "exampled", "render_scale=1.5", "pgr4  sub_8286BEF8 + 12",
        ]
        for text in kept {
            let result = Scrubber.clean(text, who)
            check(result == text, "keep: \(text) -> \(result)")
        }
        let path = Scrubber.clean("/Volumes/Blue Box/Games/PGR4/default.xex", who)
        check(path == "<game folder>/default.xex", "the longest folder first: \(path)")
    }

    private static func settings(_ check: Check) {
        let old = "# note\nfps=30\ngame_root=/a b/c=d\nother=1\nfps=90\n"
        let values = SettingsFile.values(in: old)
        check(PlayerName.clean("  Max_1! P. 23456789") == "Max_1 P. 234567" && PlayerName.clean("  ") == "", "player name")
        check(values["fps"] == "90" && values["game_root"] == "/a b/c=d", "reading settings")
        let new = SettingsFile.merge(old, [("fps", "60"), ("msaa", "4")])
        check(new == "# note\nfps=60\ngame_root=/a b/c=d\nother=1\nfps=60\nmsaa=4\n", "changing settings: \(new)")
        check(SettingsFile.merge("", [("a", "1")]) == "a=1\n", "a new settings file")
        check(SettingsFile.values(in: "\u{FEFF}fps=30\r\nmsaa=2\r\n") == ["fps": "30", "msaa": "2"], "BOM and line ends")

        for preset in Preset.allCases {
            var read: [String: String] = [:]
            for pair in preset.picture.pairs { read[pair.key] = pair.value }
            check(Preset.matching(Picture(read)) == preset, "preset \(preset.rawValue)")
        }
        check(Picture(scale: 1.5).pairs[0].value == "1.5" && Picture(scale: 2).pairs[0].value == "2", "scale as text")
        check(Preset.matching(Picture(scale: 1.25)) == nil, "custom")
        check(Picture(["render_scale": "9", "msaa": "3"]) == Picture(), "bad values are the defaults")
        let chips: [(String, Preset)] = [("M1", .p1080), ("M4 Pro", .p1440), ("M4 Max", .p4k), ("M3 Ultra", .p4k), ("", .p1080)]
        for (chip, preset) in chips { check(Preset.recommended(chip: chip) == preset, "chip \(chip)") }
        check(!Preset.firstStart(["game_root": "/x"], chip: "M1").isEmpty, "first start")
        check(Preset.firstStart(["render_scale": "1"], chip: "M4 Max").isEmpty, "a saved size stays")
        check(Preset.firstStart(["fps": "30"], chip: "M4 Max").isEmpty, "a saved rate stays")

        check(Choices.rates(screen: 60, saved: 60).map { $0.value } == [30, 60], "rates at 60 Hz")
        check(Choices.rates(screen: 120, saved: 60).map { $0.value } == [30, 60, 90, 120, 0], "rates at 120 Hz")
        check(Choices.rates(screen: 60, saved: 120).map { $0.value } == [30, 60, 120], "a saved rate stays visible")
        check(Choices.sizes(saved: 1.25).last?.label == "900p", "a saved size stays visible")
    }

    private static func controls(_ check: Check) {
        let start = KeyMap.defaults()
        check(KeyMap.arguments(start).isEmpty, "default keys need no arguments")
        for input in KeyMap.inputs {
            check(KeyMap.chords(input.standard).allSatisfy(KeyMap.isValid), "the default of \(input.id) is valid")
        }
        let space = KeyMap.assign("Space", to: "right_trigger", in: start)
        check(space["right_trigger"] == "Space" && space["a"] == "Semicolon", "a key moves")
        check(KeyMap.arguments(space).contains("--hid.keybind_right_trigger=Space"), "key arguments")
        let swapped = KeyMap.assign("W", to: "lstick_left", in: start)
        check(swapped["lstick_left"] == "W" && swapped["lstick_up"] == "A", "two keys swap")
        check(KeyMap.assign("Up", to: "a", in: start)["dpad_up"] == "Shift+Up", "Shift+Up is another key than Up")
        check(KeyMap.load(["launcher_key_a": "M"]) == start && KeyMap.load(["launcher_key_a": "Nope"]) == start, "bad keys")
        check(KeyMap.names[46] == "M" && KeyMap.reserved.isSubset(of: Set(KeyMap.names.values)), "reserved keys have names")
    }

    private static func reports(_ check: Check) {
        let url = Report.issueURL(title: "Crash on M1", summary: "a + b & c")?.absoluteString ?? ""
        check(url.hasPrefix("https://github.com/\(repository)/issues/new?title=Crash%20on%20M1&body=a%20%2B%20b%20%26%20c"), "issue: \(url)")
        let long = Report.issueURL(title: "x", summary: String(repeating: "ä ", count: 5000))
        check((long?.absoluteString.count ?? 9999) <= 6000, "a long issue is cut")

        let crash = """
        {"app_name":"pgr4"}
        {"pid" : 42, "exception" : {"type":"EXC_CRASH","signal":"SIGABRT"}, "asi" : {"libc":["abort() called"]},
         "faultingThread" : 1, "usedImages" : [{"name":"pgr4"}],
         "threads" : [{"frames":[]}, {"name":"Main","frames":[{"imageIndex":0,"imageOffset":7,"symbol":"stop","symbolLocation":8},
         {"imageIndex":0,"imageOffset":9}]}]}
        """
        let text = CrashFile.summary(crash) ?? ""
        check(CrashFile.pid(crash) == 42, "crash file: pid")
        check(text.contains("SIGABRT") && text.contains("abort() called") && text.contains("faulting thread 1 (Main)"), "crash file: \(text)")
        check(text.contains("0  pgr4  stop + 8") && text.contains("1  pgr4  at 9"), "crash file, frames: \(text)")
        check(CrashFile.summary("no crash file") == nil, "a bad crash file")

        let notes = "# New\n\n## Beta 2\n- one\n- two\n\n## Beta 1\n- old\n"
        check(WhatsNew.news(notes, installed: "## Beta 1\n- old").map { $0.title } == ["Beta 2"], "what is new")
        check(WhatsNew.sections(notes).first?.lines == ["one", "two"], "lines of what is new")
        func newer(_ json: String) -> Bool? { UpdateCheck.isNewer(Data(json.utf8)) }
        check(newer(#"{"status":"ahead","files":[{"filename":"pgr4/src/a.cpp"}]}"#) == true, "an update")
        check(newer(#"{"status":"ahead","files":[{"filename":"README.md"}]}"#) == false, "only text")
        check(newer(#"{"status":"behind","files":[]}"#) == false && newer(#"{"message":"Not Found"}"#) == nil, "no update")
    }

    private static func saves(_ check: Check) {
        let files = FileManager.default
        let base = files.temporaryDirectory.appendingPathComponent("pgr4-selftest-\(UUID().uuidString)", isDirectory: true)
        defer { try? files.removeItem(at: base) }
        let user = base.appendingPathComponent("user"), backups = base.appendingPathComponent("backups")
        let profile = "B13EBABEBABEBABE", save = "B13EBABEBABEBABE/save", content = "0000000000000000/content"
        func write(_ text: String, _ path: String) throws {
            let url = user.appendingPathComponent(path)
            try files.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
            try Data(text.utf8).write(to: url)
        }
        func read(_ folder: URL, _ path: String) -> String? {
            try? String(contentsOf: folder.appendingPathComponent(path), encoding: .utf8)
        }
        do {
            check(try Saves.backUp(user, to: backups) == nil, "nothing to back up")
            try write("one", save)
            try write("big", content)
            guard let first = try Saves.backUp(user, to: backups) else { return check(false, "no backup was made") }
            check(read(first, save) == "one" && read(user, save) == "one", "a backup is a copy")
            check(Saves.items(first) == [profile], "downloaded content stays out of the backup")
            try write("two", save)
            try Saves.restore(first, to: user, backups: backups)
            check(read(user, save) == "one" && read(first, save) == "one", "restored")
            check(Saves.items(backups).contains { read(backups.appendingPathComponent($0), save) == "two" }, "the replaced save is kept")
            try Saves.newGame(user, backups: backups)
            check(Saves.items(user).isEmpty && read(user, content) == "big", "a new game keeps downloaded content")
            check(Saves.items(backups).count == 3, "nothing was deleted")
            var refused = false
            do { try Saves.restore(backups, to: user, backups: backups) } catch { refused = true }
            check(refused, "a wrong folder is refused")
        } catch {
            check(false, "saved games: \(error.localizedDescription)")
        }
    }
}

// MARK: - App

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate {
    func applicationWillFinishLaunching(_ notification: Notification) {
        NSApp.appearance = NSAppearance(named: .darkAqua)  // the launcher is always dark
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        if LauncherModel.shared.isRunning { LauncherModel.shared.quitAfterGame = true }
        return !LauncherModel.shared.isRunning
    }

    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        LauncherModel.shared.quitAfterGame = false
        return true
    }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        let model = LauncherModel.shared
        if model.isRunning {
            model.quitAfterGame = true
            sender.hide(nil)
            return .terminateCancel
        }
        if model.updating != nil {
            guard model.ask("Stop the update?", "The app you have now stays as it is.", "Stop and Quit") else {
                model.openWindow?()
                return .terminateCancel
            }
            model.stopUpdate()
        }
        if let copy = model.copying {
            copy.cancel(wait: true)
            DiscCopy.removePart()
        }
        if let adding = model.adding {
            adding.cancel(wait: true)
            Packs.removeParts()
        }
        return .terminateNow
    }
}

struct PGR4LauncherApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) private var delegate

    var body: some Scene {
        Window("PGR4", id: "main") {
            ContentView(model: LauncherModel.shared)
        }
        .defaultSize(width: 480, height: 630)
        .windowResizability(.contentSize)
        .commands {
            CommandGroup(replacing: .help) {
                Button("What’s New") { LauncherModel.shared.showWhatsNew() }
                Button("Check for Updates…") { LauncherModel.shared.checkForUpdate(asked: true) }
                Divider()
                Button("Report a Problem…") { LauncherModel.shared.reportProblem() }
                Button("Show Logs") { LauncherModel.shared.showLogs() }
            }
        }
    }
}

@main
enum Main {
    @MainActor
    static func main() {
        if ProcessInfo.processInfo.environment["PGR4_LAUNCHER_SELFTEST"] == "1" { exit(SelfTest.run()) }
        _ = Places.app  // before an update can move it
        PGR4LauncherApp.main()
    }
}
