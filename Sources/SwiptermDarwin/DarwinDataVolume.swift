import Foundation
import LibSwiptermDarwin
import SwiptermDarwinSystem
import SwiptermSupport

/// The guest owner and permissions of a file of a data volume, which the host file system cannot keep.
public struct DarwinFileAttributes: Hashable, Sendable {
    public var userID: uid_t
    public var groupID: gid_t
    /// The permission bits, including set-ID and sticky bits.
    public var mode: mode_t

    public init(userID: uid_t, groupID: gid_t, mode: mode_t) {
        self.userID = userID
        self.groupID = groupID
        self.mode = mode & 0o7777
    }
}

/// The writable volume of a container while no runtime uses it. Paths are relative to the volume, and a final symbolic
/// link is not followed.
public struct DarwinDataVolume: Sendable {
    public let url: URL

    public init(url: URL) {
        self.url = url
    }

    /// Creates an empty volume at `url`.
    public static func create(at url: URL) throws(POSIXError) -> DarwinDataVolume {
        var message: UnsafeMutablePointer<CChar>?
        let code = swipterm_darwin_data_create(url.path, &message)
        try checkDarwin(code, message: message)
        return DarwinDataVolume(url: url)
    }

    /// Creates a volume at `url` from an archive that ``export(to:adding:progress:)`` wrote. Nothing remains at `url` when
    /// it fails.
    public static func create(
        at url: URL,
        importing archive: URL,
        progress: @escaping @Sendable (Double) -> Void
    ) async throws -> DarwinDataVolume {
        try await withProgress(progress) { context, report, message in
            swipterm_darwin_data_import(archive.path, url.path, report, context, message) == 0
        }
        return DarwinDataVolume(url: url)
    }

    /// Writes the volume to a gzip-compressed tar archive that starts with `files`.
    public func export(
        to archive: URL,
        adding files: [String: Data] = [:],
        progress: @escaping @Sendable (Double) -> Void
    ) async throws {
        try await withProgress(progress) { context, report, message in
            let contents = files.values.map { $0 as NSData }
            return withCStringArray(Array(files.keys)) { paths in
                let exported = contents.enumerated().map { index, content in
                    swipterm_darwin_export_file(path: paths[index], content: content.bytes, size: content.length)
                }
                return withExtendedLifetime(contents) {
                    swipterm_darwin_data_export(url.path, archive.path, exported, exported.count, report, context, message) == 0
                }
            }
        }
    }

    /// The size of all files of the volume.
    public var size: Int64 {
        get throws(POSIXError) {
            var size: Int64 = 0
            var message: UnsafeMutablePointer<CChar>?
            let code = swipterm_darwin_data_size(url.path, &size, &message)
            try checkDarwin(code, message: message)
            return size
        }
    }

    /// Adds a local user with a home directory in /Users unless the volume has it already. The first user of a volume
    /// also installs the system's data template. A passwordless administrator can run sudo without authenticating. Without
    /// a `systemRoot`, the app's bundle must contain the system.
    public func createUser(
        name: String,
        realName: String,
        userID: uid_t,
        groupID: gid_t,
        shell: String,
        password: String?,
        administrator: Bool,
        systemRoot: URL? = nil
    ) throws {
        var message: UnsafeMutablePointer<CChar>?
        let home = "Users/\(name)"
        let system = systemRoot ?? DarwinSystem.root
        let code = withOptionalCString(password) { password in
            swipterm_darwin_data_create_user(
                system.path, url.path, name, realName, userID, groupID, "/" + home, shell, password, administrator, &message
            )
        }
        try checkDarwin(code, message: message)
        try checkDarwin(swipterm_darwin_data_create_home(url.path, home, userID, groupID, &message), message: message)
    }

    public func attributes(at path: String) throws(POSIXError) -> DarwinFileAttributes {
        var userID: uid_t = 0
        var groupID: gid_t = 0
        var mode: mode_t = 0
        try checkDarwin(swipterm_darwin_data_get_attributes(url.path, path, &userID, &groupID, &mode))
        return DarwinFileAttributes(userID: userID, groupID: groupID, mode: mode)
    }

    public func setAttributes(_ attributes: DarwinFileAttributes, at path: String) throws(POSIXError) {
        try checkDarwin(
            swipterm_darwin_data_set_attributes(url.path, path, attributes.userID, attributes.groupID, attributes.mode)
        )
    }
}
