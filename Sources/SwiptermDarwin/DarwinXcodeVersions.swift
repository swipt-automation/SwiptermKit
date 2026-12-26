import Foundation
import SwiptermSupport

/// An Xcode in /Applications.
public struct DarwinXcode: Identifiable, Hashable, Sendable {
    public fileprivate(set) var path: String
    public let version: String
    public let build: String
    /// Whether the developer tools of the system are those of this Xcode.
    public let isSelected: Bool

    public var id: String { build }

    var developerDirectory: String { "\(path)/Contents/Developer" }

    fileprivate let prerelease: String?

    fileprivate var versionedPath: String {
        "/Applications/Xcode-\(version)" + (prerelease.map { "-\($0)" } ?? "")
    }

    init?(at app: URL, directory: String, selected: URL? = nil, archive: FileHandle? = nil) {
        guard let info = Self.propertyList(at: app.appendingPathComponent("Contents/Info.plist")),
              info["CFBundleIdentifier"] as? String == "com.apple.dt.Xcode",
              let product = Self.propertyList(at: app.appendingPathComponent("Contents/version.plist")),
              let version = product["CFBundleShortVersionString"] as? String,
              let build = product["ProductBuildVersion"] as? String
        else { return nil }
        self.path = "\(directory)/\(app.lastPathComponent)"
        self.version = version
        self.build = build
        isSelected = selected?.path == app.appendingPathComponent("Contents/Developer").path

        var name = app.lastPathComponent
        if let archive {
            var buffer = [CChar](repeating: 0, count: Int(PATH_MAX))
            if fcntl(archive.fileDescriptor, F_GETPATH, &buffer) == 0 {
                let url = URL(fileURLWithFileSystemRepresentation: buffer, isDirectory: false, relativeTo: nil)
                name += " " + url.lastPathComponent
            }
        }
        name = name.lowercased().replacingOccurrences(of: "_", with: "-").replacingOccurrences(of: " ", with: "-")
        let license = Self.propertyList(at: app.appendingPathComponent("Contents/Resources/LicenseInfo.plist"))
        let type = license?["licenseType"] as? String
        if name.contains("-rc") || name.contains("release-candidate") {
            prerelease = "rc"
        } else if build.last?.isLowercase == true || name.contains("beta") || type?.contains("Beta") == true {
            prerelease = "beta"
        } else {
            prerelease = nil
        }
    }

    private static func propertyList(at url: URL) -> [String: Any]? {
        guard let data = try? Data(contentsOf: url) else { return nil }
        return try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any]
    }

    fileprivate static func newer(_ lhs: Self, _ rhs: Self) -> Bool {
        let order = lhs.version.compare(rhs.version, options: .numeric)
        return (order == .orderedSame ? lhs.build.compare(rhs.build, options: .numeric) : order) == .orderedDescending
    }
}

enum XcodeChange {
    case install(DarwinXcode)
    case remove(String)
}

private struct XcodeMoves {
    let fileSystem: DarwinFileSystem
    var undo: [() throws -> Void] = []

    mutating func move(_ path: String, to target: String, swap: Bool = false) async throws {
        let source = try await fileSystem.hostURL(for: path, writable: true, followingLast: false)
        let destination = try await fileSystem.hostURL(for: target, writable: true, followingLast: false)
        let flags = UInt32(swap ? RENAME_SWAP : RENAME_EXCL)
        func rename(_ from: URL, _ to: URL) throws {
            guard renamex_np(from.path, to.path, flags) == 0 else {
                throw POSIXError(POSIXErrorCode(rawValue: errno)!)
            }
        }
        try rename(source, destination)
        undo.append { try rename(destination, source) }
    }

    mutating func addVersion(to xcode: inout DarwinXcode) async throws {
        var target = "\(xcode.versionedPath).app"
        do {
            try await move(xcode.path, to: target)
        } catch POSIXError.EEXIST {
            target = "\(xcode.versionedPath)-\(xcode.build).app"
            try await move(xcode.path, to: target)
        }
        xcode.path = target
    }
}

public extension DarwinRuntime {
    /// Returns the Xcodes in /Applications from the newest to the oldest.
    func installedXcodes() async throws -> [DarwinXcode] {
        let selected = try await selectedDeveloperDirectory()
        let applications = try await fileSystem.hostURL(for: "/Applications")
        return try await blocking {
            try FileManager.default.contentsOfDirectory(at: applications, includingPropertiesForKeys: [.isDirectoryKey])
                .filter { try $0.pathExtension == "app" && $0.resourceValues(forKeys: [.isDirectoryKey]).isDirectory! }
                .compactMap { DarwinXcode(at: $0, directory: "/Applications", selected: selected) }
                .sorted(by: DarwinXcode.newer)
        }
    }

    /// Makes the developer tools of the system those of the Xcode at `path`.
    func selectXcode(at path: String) async throws {
        // The system records the license of only one Xcode, so preparing another one may have revoked this one's.
        try await prepareXcode(at: "\(path)/Contents/Developer")
        _ = try await run("/usr/bin/xcode-select", arguments: ["--switch", path], as: "root")
    }

    func usesAutomaticXcodeSelection() async throws -> Bool {
        for path in ["/var/select/developer_dir", "/var/db/xcode_select_link"] {
            let link = try await fileSystem.hostURL(for: path, followingLast: false)
            var info = stat()
            if lstat(link.path, &info) == 0 {
                return false
            }
            if errno != ENOENT {
                throw POSIXError(POSIXErrorCode(rawValue: errno)!)
            }
        }
        return true
    }

    func selectXcodeAutomatically() async throws {
        try await updateDefaultXcode(installedXcodes())
        _ = try await run("/usr/bin/xcode-select", arguments: ["--reset"], as: "root")
    }

    private func updateDefaultXcode(
        _ installed: [DarwinXcode], manual: DarwinXcode? = nil, prepared: String? = nil
    ) async throws {
        let candidates = installed.filter { $0.prerelease == nil } + installed.filter { $0.prerelease != nil }
        var failure: DarwinCommandError?
        var selected = ""
        for candidate in candidates {
            do {
                if candidate.build != prepared {
                    try await prepareXcode(at: candidate.developerDirectory)
                }
                selected = candidate.developerDirectory
                break
            } catch let error as DarwinCommandError {
                if failure == nil { failure = error }
            }
        }
        if selected.isEmpty, let failure { throw failure }
        if let manual, manual.developerDirectory != selected {
            try await prepareXcode(at: manual.developerDirectory)
        }
        try await fileSystem.createDirectory("/var/select", withIntermediateDirectories: true)
        try await fileSystem.writeFile("/var/select/default_developer_dir", contents: Data(selected.utf8))
    }

    func removeXcode(at path: String) async throws {
        try await withXcodeInstallation {
            let trash = try await fileSystem.hostURL(for: "/Applications/.Xcode.removing", writable: true, followingLast: false)
            try await blocking { try Self.removeIfPresent(trash) }
            _ = try await updateXcodes(.remove(path))
            try await blocking { try Self.removeIfPresent(trash) }
        }
    }

    internal func updateXcodes(_ change: XcodeChange) async throws -> String {
        var installed = try await installedXcodes()
        let manual = try await usesAutomaticXcodeSelection() ? nil : installed.first(where: \.isSelected)
        let standard = "/Applications/Xcode.app"
        var moves = XcodeMoves(fileSystem: fileSystem)
        var switched = false
        do {
            let changed: DarwinXcode
            var needsName: String?
            switch change {
            case .install(var xcode):
                if let index = installed.firstIndex(where: { $0.build == xcode.build }) {
                    let previous = installed.remove(at: index)
                    try await moves.move(xcode.path, to: previous.path, swap: true)
                    xcode.path = previous.path
                    if previous.prerelease != xcode.prerelease { needsName = xcode.path }
                } else {
                    needsName = xcode.path
                }
                changed = xcode
                installed.append(xcode)
                installed.sort(by: DarwinXcode.newer)
            case let .remove(path):
                guard let index = installed.firstIndex(where: { $0.path == path }) else { throw POSIXError(.ENOENT) }
                changed = installed.remove(at: index)
                try await moves.move(path, to: "/Applications/.Xcode.removing")
            }

            let latest = installed.firstIndex { $0.prerelease == nil }
            for index in installed.indices where index != latest {
                let path = installed[index].path
                if path == standard || path == needsName {
                    try await moves.addVersion(to: &installed[index])
                }
            }
            if let latest, installed[latest].path != standard {
                try await moves.move(installed[latest].path, to: standard)
                installed[latest].path = standard
            }

            let current = manual.flatMap { old in installed.first { $0.build == old.build } }
            if let manual, manual.path != current?.path {
                switched = true
                let arguments = current.map { ["--switch", $0.path] } ?? ["--reset"]
                _ = try await run("/usr/bin/xcode-select", arguments: arguments, as: "root")
            }
            let incoming = installed.first { $0.build == changed.build }
            try await updateDefaultXcode(installed, manual: current, prepared: incoming?.build)
            return incoming?.path ?? changed.path
        } catch {
            for undo in moves.undo.reversed() {
                try undo()
            }
            if switched, let manual {
                _ = try await Task {
                    try await self.run("/usr/bin/xcode-select", arguments: ["--switch", manual.path], as: "root")
                }.value
            }
            throw error
        }
    }

    private func selectedDeveloperDirectory() async throws -> URL? {
        let path: String
        do {
            path = try await run("/usr/bin/xcode-select", arguments: ["--print-path"], as: "root")
        } catch is DarwinCommandError {
            // Without any developer tools, there is no path to print.
            return nil
        }
        return try? await fileSystem.hostURL(for: path.trimmingCharacters(in: .newlines))
    }
}
