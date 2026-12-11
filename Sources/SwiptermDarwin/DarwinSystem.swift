import Foundation
import LibSwiptermDarwin
import SwiptermKit

/// The read-only system every container runs on, embedded in the app and updated with it. Containers hold only their
/// data; the system is installed once per version in a directory they share.
public enum DarwinSystem {
    /// The SHA-256 of the embedded system image, which names its installation.
    public static let digest = String(cString: swipterm_darwin_system_digest())

    /// Installs the embedded system in `directory` unless it is already there and removes everything else in
    /// `directory`, such as systems of earlier versions, which no container of this build uses. Returns the system
    /// directory.
    public static func install(into directory: URL) async throws -> URL {
        let parentPath = directory.path
        let path = try await blocking {
            var path: UnsafeMutablePointer<CChar>?
            var message: UnsafeMutablePointer<CChar>?
            try checkDarwin(swipterm_darwin_system_install(parentPath, &path, &message), message: message)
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

/// The writable layer of a container: the directories behind the system's firmlinks, such as /private, /Users and
/// /usr/local. Working on it needs no runtime and no executable memory. Paths are relative to the volume (/private/etc
/// is "private/etc"), and a final symbolic link is not followed.
public struct DarwinDataVolume: Sendable {
    public let url: URL

    public init(url: URL) {
        self.url = url
    }

    /// Brings the volume up to the data template of `system`, creating it if needed: installs what is missing,
    /// replaces files that still hold an earlier template version, and keeps files that were changed or removed.
    /// Starting a runtime on the volume does the same.
    public func prepare(system: URL) throws {
        var message: UnsafeMutablePointer<CChar>?
        try checkDarwin(swipterm_darwin_data_prepare(system.path, url.path, &message), message: message)
    }

    /// Creates the empty home directory `path`, owned by `userID` and `groupID`.
    public func createHome(_ path: String, userID: uid_t, groupID: gid_t) throws {
        var message: UnsafeMutablePointer<CChar>?
        try checkDarwin(swipterm_darwin_data_create_home(url.path, path, userID, groupID, &message), message: message)
    }

    /// Adds a user to the directory of the prepared volume. The user authenticates with `password`; without one it
    /// cannot, and an administrator then runs sudo without a password. Administrators are members of the admin group,
    /// which sudo lets run any command.
    public func createUser(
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
                url.path, name, realName, userID, groupID, home, shell, password, administrator, &message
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
