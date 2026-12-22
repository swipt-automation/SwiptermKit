import Foundation
import LibSwiptermDarwin
import SwiptermSupport

public struct DarwinAccount: Hashable, Sendable {
    public let name: String
    public let home: String
    public let shell: String
}

/// The files that the programs of a running container see.
public struct DarwinFileSystem: Sendable {
    private let runtime: DarwinRuntime

    init(runtime: DarwinRuntime) {
        self.runtime = runtime
    }

    /// The host file that `path` names, which need not exist as long as its directory does. Throws `EROFS` for a
    /// `writable` file where the container cannot write.
    public func hostURL(for path: String, writable: Bool = false, followingLast: Bool = true) async throws -> URL {
        try await runtime.withActiveContainer { container in
            var host = [CChar](repeating: 0, count: Int(PATH_MAX))
            try checkDarwin(swipterm_darwin_host_path(container, path, followingLast, writable, &host))
            return URL(fileURLWithPath: string(host), isDirectory: false)
        }
    }

    public func contents(of path: String) async throws -> Data {
        let url = try await hostURL(for: path)
        return try await blocking {
            do {
                return try Data(contentsOf: url)
            } catch CocoaError.fileReadNoSuchFile {
                throw POSIXError(.ENOENT)
            }
        }
    }

    /// Replaces the file at `path` with one that belongs to the owner of its directory.
    public func writeFile(_ path: String, contents: Data, permissions: mode_t = 0o644) async throws {
        try await runtime.withActiveContainer { container in
            try checkDarwin(contents.withUnsafeBytes {
                swipterm_darwin_write_file(container, path, $0.baseAddress, $0.count, permissions)
            })
        }
    }

    /// Makes a directory that belongs to the owner of the directory that contains it.
    public func createDirectory(
        _ path: String,
        permissions: mode_t = 0o755,
        withIntermediateDirectories: Bool
    ) async throws {
        try await runtime.withActiveContainer { container in
            try checkDarwin(swipterm_darwin_make_directory(container, path, permissions, withIntermediateDirectories))
        }
    }

    public func account(named name: String) async throws -> DarwinAccount? {
        try await runtime.withActiveContainer { container in
            var home = [CChar](repeating: 0, count: Int(PATH_MAX))
            var shell = [CChar](repeating: 0, count: Int(PATH_MAX))
            let code = swipterm_darwin_find_user(container, name, &home, &shell)
            if code == ENOENT {
                return nil
            }
            try checkDarwin(code)
            return DarwinAccount(name: name, home: string(home), shell: string(shell))
        }
    }
}

private func string(_ buffer: [CChar]) -> String {
    buffer.withUnsafeBufferPointer { String(cString: $0.baseAddress!) }
}
