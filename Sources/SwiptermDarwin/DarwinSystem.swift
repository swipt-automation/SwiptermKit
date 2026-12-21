import Foundation
import LibSwiptermDarwin
import SwiptermSupport

public enum DarwinSystem {
    public static let digest = String(cString: swipterm_darwin_system_digest())

    /// Call after cleaning up all previous runs and before starting any container. Removes older systems.
    public static func install(archive: URL, into directory: URL) async throws -> URL {
        let parentPath = directory.path
        let path = try await blocking {
            var path: UnsafeMutablePointer<CChar>?
            var message: UnsafeMutablePointer<CChar>?
            try checkDarwin(swipterm_darwin_system_install(archive.path, parentPath, &path, &message), message: message)
            defer { free(path) }
            return String(cString: path!)
        }
        var excluded = directory
        var values = URLResourceValues()
        values.isExcludedFromBackup = true
        try excluded.setResourceValues(values)
        return URL(fileURLWithPath: path, isDirectory: true)
    }
}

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

/// Paths are relative to the writable data volume. A final symbolic link is not followed.
public struct DarwinDataVolume: Sendable {
    public let url: URL

    public init(url: URL) {
        self.url = url
    }

    /// Creates the empty home directory `path`, owned by `userID` and `groupID`.
    public func createHome(_ path: String, userID: uid_t, groupID: gid_t) throws {
        var message: UnsafeMutablePointer<CChar>?
        try checkDarwin(swipterm_darwin_data_create_home(url.path, path, userID, groupID, &message), message: message)
    }

    /// Installs the system's data template before adding the user. A passwordless administrator can run sudo
    /// without authenticating.
    public func createUser(
        system: URL,
        name: String,
        realName: String,
        userID: uid_t,
        groupID: gid_t,
        home: String,
        shell: String,
        password: String?,
        administrator: Bool
    ) throws {
        var message: UnsafeMutablePointer<CChar>?
        let code = withOptionalCString(password) { password in
            swipterm_darwin_data_create_user(
                system.path, url.path, name, realName, userID, groupID, home, shell, password, administrator, &message
            )
        }
        try checkDarwin(code, message: message)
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
