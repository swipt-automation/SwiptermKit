import Foundation
import SwiptermSupport

public extension DarwinRuntime {
    /// Installs the Xcode of an archive from Apple as /Applications/Xcode.app in place of the one that is there, along
    /// with the components it needs, and returns its version. The app belongs to `user`. The container keeps nothing of an
    /// installation that fails or is cancelled.
    func installXcode(
        from archive: FileHandle,
        as user: String,
        progress: @escaping @Sendable (Double) -> Void
    ) async throws -> String {
        try await withXcodeInstallation {
            let directory = "/Applications/.Xcode.installing"
            let staging = try await fileSystem.hostURL(for: directory, writable: true, followingLast: false)
            let target = try await fileSystem.hostURL(for: "/Applications/Xcode.app", writable: true, followingLast: false)
            try await blocking {
                try Self.removeIfPresent(staging)
                try FileManager.default.createDirectory(at: staging, withIntermediateDirectories: false)
            }
            let result: Result<String, any Error>
            do {
                try await expandXcode(archive, in: directory, as: user) { progress($0 * 0.95) }
                let (name, version) = try await blocking { try Self.expandedXcode(in: staging) }
                let developer = "\(directory)/\(name)/Contents/Developer"
                _ = try await run(
                    "\(developer)/usr/bin/xcodebuild",
                    arguments: ["-runFirstLaunch"],
                    as: "root",
                    environment: ["DEVELOPER_DIR": developer, "HOME": "/var/root", "PATH": "/usr/bin:/bin:/usr/sbin:/sbin"]
                )
                try await blocking { try Self.replace(target, with: staging.appendingPathComponent(name)) }
                result = .success(version)
            } catch {
                result = .failure(error)
            }
            try? await blocking { try Self.removeIfPresent(staging) }
            let version = try result.get()
            progress(1)
            return version
        }
    }

    private func expandXcode(
        _ archive: FileHandle,
        in directory: String,
        as user: String,
        progress: @escaping @Sendable (Double) -> Void
    ) async throws {
        let size = try archive.seekToEnd()
        try archive.seek(toOffset: 0)
        let descriptor = archive.fileDescriptor
        // xip reads through a duplicate of the descriptor, which shares its offset.
        let monitor = Task {
            while !Task.isCancelled {
                progress(Double(lseek(descriptor, 0, SEEK_CUR)) / Double(max(size, 1)))
                try? await Task.sleep(nanoseconds: 200_000_000)
            }
        }
        defer { monitor.cancel() }
        _ = try await run(
            "/usr/bin/xip",
            arguments: ["--expand", "/dev/stdin"],
            as: user,
            workingDirectory: directory,
            standardInput: .fileDescriptor(descriptor)
        )
    }

    private static func expandedXcode(in staging: URL) throws -> (name: String, version: String) {
        let names = try FileManager.default.contentsOfDirectory(atPath: staging.path)
        guard names.count == 1,
              let info = try PropertyListSerialization.propertyList(
                  from: Data(contentsOf: staging.appendingPathComponent("\(names[0])/Contents/Info.plist")),
                  format: nil
              ) as? [String: Any],
              info["CFBundleIdentifier"] as? String == "com.apple.dt.Xcode",
              let version = info["CFBundleShortVersionString"] as? String
        else {
            throw CocoaError(.fileReadCorruptFile)
        }
        return (names[0], version)
    }

    private static func replace(_ target: URL, with source: URL) throws {
        var info = stat()
        let flags = lstat(target.path, &info) == 0 ? RENAME_SWAP : RENAME_EXCL
        guard renamex_np(source.path, target.path, UInt32(flags)) == 0 else {
            throw POSIXError(POSIXErrorCode(rawValue: errno)!)
        }
    }

    private static func removeIfPresent(_ url: URL) throws {
        do {
            try FileManager.default.removeItem(at: url)
        } catch CocoaError.fileNoSuchFile {}
    }
}
