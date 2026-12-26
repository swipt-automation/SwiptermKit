import Foundation
import SwiptermSupport

/// An Xcode in /Applications.
public struct DarwinXcode: Identifiable, Hashable, Sendable {
    public let path: String
    public let version: String
    public let build: String
    /// Whether the developer tools of the system are those of this Xcode.
    public let isSelected: Bool

    public var id: String { path }

    fileprivate var developerDirectory: String { "\(path)/Contents/Developer" }

    fileprivate var isPrerelease: Bool {
        build.last?.isLowercase == true || path.localizedCaseInsensitiveContains("beta") || path.localizedCaseInsensitiveContains("-rc")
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
                .compactMap { app in
                    guard let bundle = XcodeBundle(at: app) else { return nil }
                    return DarwinXcode(
                        path: "/Applications/\(app.lastPathComponent)",
                        version: bundle.version,
                        build: bundle.build,
                        isSelected: selected?.path == app.appendingPathComponent("Contents/Developer").path
                    )
                }
        }.sorted {
            let order = $0.version.compare($1.version, options: .numeric)
            return (order == .orderedSame ? $0.build.compare($1.build, options: .numeric) : order) == .orderedDescending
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
        try await updateDefaultXcode(keepingManualSelection: false)
        _ = try await run("/usr/bin/xcode-select", arguments: ["--reset"], as: "root")
    }

    internal func updateDefaultXcode(keepingManualSelection: Bool, prepared: String? = nil) async throws {
        let installed = try await installedXcodes()
        let candidates = installed.filter { !$0.isPrerelease } + installed.filter(\.isPrerelease)
        var failure: DarwinCommandError?
        var selected = ""
        for candidate in candidates {
            do {
                if candidate.path != prepared {
                    try await prepareXcode(at: candidate.developerDirectory)
                }
                selected = candidate.developerDirectory
                break
            } catch let error as DarwinCommandError {
                if failure == nil { failure = error }
            }
        }
        if selected.isEmpty, let failure { throw failure }
        if keepingManualSelection, try await !usesAutomaticXcodeSelection(),
           let current = installed.first(where: \.isSelected), current.developerDirectory != selected
        {
            try await prepareXcode(at: current.developerDirectory)
        }
        try await fileSystem.createDirectory("/var/select", withIntermediateDirectories: true)
        try await fileSystem.writeFile("/var/select/default_developer_dir", contents: Data(selected.utf8))
    }

    func removeXcode(at path: String) async throws {
        let selected = try await installedXcodes().contains { $0.path == path && $0.isSelected }
        let app = try await fileSystem.hostURL(for: path, writable: true, followingLast: false)
        let trash = try await fileSystem.hostURL(for: "/Applications/.Xcode.removing", writable: true, followingLast: false)
        try await blocking {
            try Self.removeIfPresent(trash)
            try FileManager.default.moveItem(at: app, to: trash)
        }
        do {
            if selected {
                try await selectXcodeAutomatically()
            } else if try await !usesAutomaticXcodeSelection() {
                try await updateDefaultXcode(keepingManualSelection: true)
            }
        } catch {
            try await blocking { try FileManager.default.moveItem(at: trash, to: app) }
            throw error
        }
        try await blocking { try Self.removeIfPresent(trash) }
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

struct XcodeBundle {
    let version: String
    let build: String

    init?(at app: URL) {
        guard let info = Self.propertyList(at: app.appendingPathComponent("Contents/Info.plist")),
              info["CFBundleIdentifier"] as? String == "com.apple.dt.Xcode",
              let product = Self.propertyList(at: app.appendingPathComponent("Contents/version.plist")),
              let version = product["CFBundleShortVersionString"] as? String,
              let build = product["ProductBuildVersion"] as? String
        else { return nil }
        self.version = version
        self.build = build
    }

    private static func propertyList(at url: URL) -> [String: Any]? {
        guard let data = try? Data(contentsOf: url) else { return nil }
        return try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any]
    }
}
