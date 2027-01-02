import Foundation
import SwiptermSupport

public typealias DarwinXcodeDependencyHandler = @Sendable (DarwinRuntime, (any DarwinXcodeDependencyProgress)?) async throws -> Void

@MainActor
public protocol DarwinXcodeDependencyProgress: Sendable {
    associatedtype Console: DarwinCommandConsole
    var console: Console { get }
    func step(_ title: String)
}

@MainActor
public protocol DarwinCommandConsole {
    func appendStep(_ title: String)
    func run(_ command: String, in runtime: DarwinRuntime, spawn: @MainActor (Int32) async throws -> DarwinProcess) async throws
}

public enum DarwinXcodeInstallationProgress: Sendable {
    case extracting(Double)
    case installingPackages
}

public extension DarwinRuntime {
    /// Installs the Xcode of an archive from Apple in /Applications next to those that are there, along with the
    /// components it needs, and returns its path. Replaces an Xcode of the same build. The app belongs to `user`. The
    /// container keeps nothing of an installation that fails or is cancelled.
    func installXcode(
        from archive: FileHandle,
        as user: String,
        dependencyProgress: (any DarwinXcodeDependencyProgress)? = nil,
        progress: @escaping @Sendable (DarwinXcodeInstallationProgress) -> Void
    ) async throws -> String {
        try await installXcode(as: user, dependencyProgress: dependencyProgress, progress: progress) { directory in
            try await self.expandXcode(archive, in: directory, as: user) { progress(.extracting($0)) }
        }
    }

    func installXcode(
        fromGuestPath archivePath: String,
        as user: String,
        dependencyProgress: (any DarwinXcodeDependencyProgress)? = nil,
        progress: @escaping @Sendable (DarwinXcodeInstallationProgress) -> Void
    ) async throws -> String {
        try await installXcode(as: user, dependencyProgress: dependencyProgress, progress: progress) { directory in
            _ = try await self.run(
                "/usr/bin/xip",
                arguments: ["--expand", archivePath],
                as: user,
                workingDirectory: directory
            )
            progress(.extracting(1))
        }
    }

    private func installXcode(
        as user: String,
        dependencyProgress: (any DarwinXcodeDependencyProgress)?,
        progress: @escaping @Sendable (DarwinXcodeInstallationProgress) -> Void,
        expand: (String) async throws -> Void
    ) async throws -> String {
        try await withXcodeInstallation {
            let directory = "/Applications/.Xcode.installing"
            try await fileSystem.removeIfPresent(directory, recursive: true)
            _ = try await run("/usr/bin/install", arguments: ["-d", "-o", user, directory], as: "root")
            let result: Result<String, any Error>
            do {
                try await expand(directory)
                let names = try await fileSystem.contentsOfDirectory(at: directory)
                guard names.count == 1,
                      let xcode = await DarwinXcode.load(
                          at: "\(directory)/\(names[0].name)",
                          fileSystem: fileSystem
                      )
                else { throw CocoaError(.fileReadCorruptFile) }
                progress(.installingPackages)
                let installed = try await installedXcodes()
                let isNewest = !installed.contains { $0.build != xcode.build && DarwinXcode.newer($0, xcode) }
                try await configureXcode(at: xcode.developerDirectory)
                if isNewest {
                    try await installXcodePackages(at: xcode.developerDirectory, dependencyProgress: dependencyProgress)
                }
                result = try .success(await updateXcodes(
                    .install(xcode),
                    configured: xcode.build,
                    installedPackagesFor: isNewest ? xcode.build : nil,
                    dependencyProgress: dependencyProgress
                ))
            } catch {
                result = .failure(error)
            }
            try? await fileSystem.removeIfPresent(directory, recursive: true)
            return try result.get()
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

    /// Xcode 16 and earlier build for a device only with a simulator runtime of its platform, unless told to ignore that,
    /// and compile asset catalogs in a simulator. With the default of later versions they do so without one, but need the
    /// directory of its replacement libraries. An empty one makes them use those of the system.
    private static let simulatorReplacements = #"""
    set -e
    defaults write /Library/Preferences/com.apple.dt.Xcode IDEPlatformCoordinatorIgnoreSimulatorStatus -bool YES
    defaults write /Library/Preferences/com.apple.ibtool IBICLightweightAssetRuntimeMode ENABLED
    for platform in "$DEVELOPER_DIR"/Platforms/*.platform; do
        library="$platform/Developer/Library"
        case "$platform" in *Simulator.platform) continue ;; esac
        if [ -d "$library" ] && [ ! -e "$platform/System/AssetRuntime" ] && [ ! -e "$library/AssetRuntime" ]; then
            install -d -o "$(stat -f %u "$library")" -g "$(stat -f %g "$library")" "$library/AssetRuntime"
        fi
    done
    """#

    private static let packageVersionsScript = #"""
    tmp=$(/usr/bin/mktemp -d) || exit 1
    trap 'rm -rf "$tmp"' EXIT
    tab=$(printf '\t')
    for pkg in "$DEVELOPER_DIR"/../Resources/Packages/*.pkg; do
        [ -f "$pkg" ] || continue
        rm -f "$tmp/PackageInfo"
        /usr/bin/xar -x -C "$tmp" -f "$pkg" PackageInfo 2>/dev/null || continue
        [ -f "$tmp/PackageInfo" ] || continue
        line=$(/usr/bin/xmllint --xpath "concat(string(/pkg-info/@identifier), '$tab', string(/pkg-info/@version))" "$tmp/PackageInfo" 2>/dev/null) || continue
        case "$line" in
            ""|*"$tab"|"$tab"*) continue ;;
            *"$tab"*) printf '%s\n' "$line" ;;
        esac
    done
    """#

    internal enum XcodePackageReceiptState {
        case current
        case missing
        case outdated
        case newerInstalled
    }

    internal enum DeveloperDiskImageUpdateState {
        case current
        case update
        case cleanUpdate
    }

    private struct DDIVersionInfo {
        let coreDeviceVersion: String?
        let buildVersion: String?
    }

    private static func xcodeEnvironment(for developer: String) -> [String: String] {
        ["DEVELOPER_DIR": developer, "HOME": "/var/root", "PATH": "/usr/bin:/bin:/usr/sbin:/sbin"]
    }

    internal func configureXcode(at developer: String) async throws {
        let xcodebuild = "\(developer)/usr/bin/xcodebuild"
        let environment = Self.xcodeEnvironment(for: developer)
        _ = try await run(xcodebuild, arguments: ["-license", "accept"], as: "root", environment: environment)
        _ = try await run("/bin/sh", arguments: ["-c", Self.simulatorReplacements], as: "root", environment: environment)
    }

    internal func packageReceiptState(for developer: String) async -> XcodePackageReceiptState {
        let packages = await packageVersions(at: developer)
        guard !packages.isEmpty else { return .missing }
        var hasNewer = false
        var hasMissing = false
        for package in packages {
            guard let installed = await installedPackageVersion(for: package.identifier) else {
                hasMissing = true
                continue
            }
            switch installed.compare(package.version, options: .numeric) {
            case .orderedAscending:
                return .outdated
            case .orderedDescending:
                hasNewer = true
            case .orderedSame:
                break
            }
        }
        if hasMissing { return .missing }
        return hasNewer ? .newerInstalled : .current
    }

    internal func hasIncompatibleCandidateDDIs(for developer: String) async -> Bool {
        let packagePath = "\(developer)/../Resources/Packages/XcodeSystemResources.pkg"
        guard (try? await fileSystem.fileType(at: packagePath, followingLast: true)) == .regular else {
            return false
        }
        guard let hostVersion = await coreDeviceFrameworkVersion(),
              let candidate = await ddiVersionInfo(at: "/Library/Developer/CoreDevice/CandidateDDIs/iOS/version.plist"),
              let candidateVersion = candidate.coreDeviceVersion
        else { return true }
        return candidateVersion.compare(hostVersion, options: .numeric) == .orderedAscending
    }

    internal func developerDiskImageUpdateState() async -> DeveloperDiskImageUpdateState {
        let devicectl = "/Library/Developer/PrivateFrameworks/CoreDevice.framework/Resources/bin/devicectl"
        guard (try? await fileSystem.fileType(at: devicectl, followingLast: true)) == .regular,
              let hostVersion = await coreDeviceFrameworkVersion(),
              let entries = try? await fileSystem.contentsOfDirectory(at: "/Library/Developer/CoreDevice/CandidateDDIs")
        else { return .current }

        var needsUpdate = false
        for entry in entries where entry.type == .directory {
            let platform = entry.name
            let dmgPath = "/Library/Developer/CoreDevice/CandidateDDIs/\(platform)_DDI.dmg"
            guard (try? await fileSystem.fileType(at: dmgPath, followingLast: true)) == .regular,
                  let candidate = await ddiVersionInfo(at: "/Library/Developer/CoreDevice/CandidateDDIs/\(platform)/version.plist"),
                  let candidateCoreDevice = candidate.coreDeviceVersion,
                  candidateCoreDevice.compare(hostVersion, options: .numeric) != .orderedAscending
            else { continue }

            let installedDir = "/Library/Developer/DeveloperDiskImages/\(platform)_DDI"
            let hasManifest = (try? await fileSystem.fileType(
                at: "\(installedDir)/Restore/BuildManifest.plist",
                followingLast: true
            )) == .regular
            let installed = await ddiVersionInfo(at: "\(installedDir)/version.plist")
            if !hasManifest {
                if installed != nil {
                    return .cleanUpdate
                }
                needsUpdate = true
                continue
            }
            guard let installed, let installedCoreDevice = installed.coreDeviceVersion else {
                needsUpdate = true
                continue
            }
            switch installedCoreDevice.compare(candidateCoreDevice, options: .numeric) {
            case .orderedAscending:
                needsUpdate = true
            case .orderedSame:
                if let candidateBuild = candidate.buildVersion,
                   let installedBuild = installed.buildVersion,
                   installedBuild.compare(candidateBuild, options: .numeric) == .orderedAscending
                {
                    needsUpdate = true
                }
            case .orderedDescending:
                break
            }
        }
        return needsUpdate ? .update : .current
    }

    internal func updateDeveloperDiskImages(developer: String, clean: Bool = false) async throws {
        var arguments = ["manage", "ddis", "update"]
        if clean {
            arguments.append("--clean")
        }
        _ = try await run(
            "/Library/Developer/PrivateFrameworks/CoreDevice.framework/Resources/bin/devicectl",
            arguments: arguments,
            as: "root",
            environment: Self.xcodeEnvironment(for: developer)
        )
    }

    internal func installXcodePackages(
        at developer: String,
        state: XcodePackageReceiptState? = nil,
        force: Bool = false,
        dependencyProgress: (any DarwinXcodeDependencyProgress)? = nil
    ) async throws {
        let receiptState: XcodePackageReceiptState
        if let state {
            receiptState = state
        } else {
            receiptState = await packageReceiptState(for: developer)
        }
        let incompatibleCandidates = await hasIncompatibleCandidateDDIs(for: developer)
        guard force || incompatibleCandidates || receiptState != .newerInstalled else { return }

        let xcodebuild = "\(developer)/usr/bin/xcodebuild"
        var environment = Self.xcodeEnvironment(for: developer)
        // xcodebuild only logs why the first launch fails. This makes the logging system copy its messages to standard
        // error.
        environment["OS_ACTIVITY_DT_MODE"] = "1"
        var arguments = ["-runFirstLaunch"]
        var forceAll = force || receiptState == .outdated || incompatibleCandidates
        if !forceAll, receiptState == .missing {
            forceAll = await coreDeviceFrameworkVersion() != nil
        }
        if forceAll {
            // DVTSystemPrerequisites skips packages whose on-disk bundles are already newer even when receipts or
            // non-bundle files were downgraded, unless DVTAlwaysShowAllPackagesToInstall is enabled.
            arguments += ["-DVTAlwaysShowAllPackagesToInstall", "YES"]
        }
        try await prepareXcodeDependencies(self, dependencyProgress)
        do {
            _ = try await run(xcodebuild, arguments: arguments, as: "root", environment: environment)
        } catch let error as DarwinCommandError {
            throw DarwinCommandError(
                termination: error.termination,
                diagnostics: Self.lastFirstLaunchMessage(in: error.diagnostics),
                executablePath: error.executablePath
            )
        }
        // XcodeSystemResources_postinstall.sh runs `devicectl manage ddis update` under `set +e; exit 0`.
        let ddiState = await developerDiskImageUpdateState()
        if ddiState != .current {
            try await updateDeveloperDiskImages(developer: developer, clean: ddiState == .cleanUpdate)
        }
    }

    private func coreDeviceFrameworkVersion() async -> String? {
        guard let data = try? await fileSystem.contents(
                  of: "/Library/Developer/PrivateFrameworks/CoreDevice.framework/Versions/A/Resources/Info.plist"
              ),
              let plist = try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any],
              let version = plist["CFBundleVersion"] as? String,
              !version.isEmpty
        else { return nil }
        return version
    }

    private func ddiVersionInfo(at path: String) async -> DDIVersionInfo? {
        guard let data = try? await fileSystem.contents(of: path),
              let plist = try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any]
        else { return nil }
        let buildVersion = (plist["BuildVersion"] as? String).flatMap { $0.isEmpty ? nil : $0 }
        let metadata = plist["ProjectMetadata"] as? [[String: Any]] ?? []
        let coreDeviceVersion = metadata.first { ($0["Project"] as? String) == "CoreDevice" }
            .flatMap { $0["Version"] as? String }
            .flatMap { $0.isEmpty ? nil : $0 }
        return DDIVersionInfo(coreDeviceVersion: coreDeviceVersion, buildVersion: buildVersion)
    }

    private func packageVersions(at developer: String) async -> [(identifier: String, version: String)] {
        guard let output = try? await run(
            "/bin/sh",
            arguments: ["-c", Self.packageVersionsScript],
            as: "root",
            environment: Self.xcodeEnvironment(for: developer)
        ) else { return [] }
        return output.split(whereSeparator: \.isNewline).compactMap { line in
            let parts = line.split(separator: "\t", maxSplits: 1)
            guard parts.count == 2, !parts[0].isEmpty, !parts[1].isEmpty else { return nil }
            return (String(parts[0]), String(parts[1]))
        }
    }

    private func installedPackageVersion(for identifier: String) async -> String? {
        var latest: (version: String, date: Date)?
        for directory in ["/Library/Apple/System/Library/Receipts", "/private/var/db/receipts"] {
            guard let data = try? await fileSystem.contents(of: "\(directory)/\(identifier).plist"),
                  let plist = try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any],
                  let version = plist["PackageVersion"] as? String,
                  !version.isEmpty
            else { continue }
            let date = plist["InstallDate"] as? Date ?? .distantPast
            if let current = latest {
                if date < current.date {
                    continue
                }
                if date == current.date, current.version.compare(version, options: .numeric) != .orderedAscending {
                    continue
                }
            }
            latest = (version, date)
        }
        return latest?.version
    }

    /// xcodebuild gives up right after it logged the reason, in a line like
    /// `2025-05-13 18:36:09.123456+0000 xcodebuild[42:1234] [XcodebuildPreIDEHandler] Packages failed to install: …`.
    private static func lastFirstLaunchMessage(in log: String) -> String {
        guard let start = log.range(of: "XcodebuildPreIDEHandler] ", options: .backwards)?.upperBound else {
            return log
        }
        let nextLine = log.range(
            of: #"\n\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\."#, options: .regularExpression, range: start ..< log.endIndex
        )
        return String(log[start ..< (nextLine?.lowerBound ?? log.endIndex)])
    }

    private static let downloadSession = (service: "io.nekohasekai.swipterm.xcode-download", account: "developer.apple.com")

    func xcodeDownloadSession(as user: String) async throws -> Data? {
        try await readKeychainItems([Self.downloadSession], accessGroup: nil, for: requireAccount(named: user))[0]
    }

    func setXcodeDownloadSession(_ data: Data?, as user: String) async throws {
        let account = try await requireAccount(named: user)
        let key = Self.downloadSession
        if let data {
            try await writeKeychainItems([(key.service, key.account, data)], accessGroup: nil, for: account)
        } else {
            try await deleteKeychainItems([key], accessGroup: nil, for: account)
        }
    }

    func xcodeAccounts(as user: String) async throws -> [String] {
        let account = try await requireAccount(named: user)
        let (_, entries) = try await loadXcodeAccountEntries(for: account)
        guard !entries.isEmpty else {
            return []
        }
        let identifiers = entries.compactMap { $0["identifier"] as? String }
        guard !identifiers.isEmpty else {
            return []
        }
        let values = try await readKeychainItems(
            identifiers.map { (service: XcodeAccountStore.usernameService, account: $0) },
            for: account
        )
        var usernames: [String] = []
        for data in values {
            guard let data, let username = String(data: data, encoding: .utf8), !username.isEmpty else {
                continue
            }
            if !usernames.contains(where: { $0.caseInsensitiveCompare(username) == .orderedSame }) {
                usernames.append(username)
            }
        }
        return usernames
    }

    func saveXcodeAccount(
        username: String,
        alternateDSID: String,
        token: String,
        as user: String
    ) async throws {
        let account = try await requireAccount(named: user)
        let (preferences, entries) = try await loadXcodeAccountEntries(for: account)
        let resolved = try await resolveXcodeAccountEntries(entries, for: account)

        var existingIdentifier: String?
        var staleIdentifiers: [String] = []
        var staleUsernames: [String] = []
        var keptEntries: [[String: Any]] = []

        for entry in resolved {
            let matches = entry.username?.caseInsensitiveCompare(username) == .orderedSame
            if matches {
                if existingIdentifier == nil {
                    existingIdentifier = entry.identifier
                } else {
                    staleIdentifiers.append(entry.identifier)
                }
                if let previous = entry.username, previous != username {
                    staleUsernames.append(previous)
                }
            } else {
                keptEntries.append(entry.raw)
            }
        }

        let identifier = existingIdentifier ?? UUID().uuidString
        try await writeKeychainItems([
            (service: XcodeAccountStore.usernameService, account: identifier, data: Data(username.utf8)),
            (service: XcodeAccountStore.tokenService, account: username, data: Data(token.utf8)),
            (service: XcodeAccountStore.alternateDSIDService, account: username, data: Data(alternateDSID.utf8)),
        ], for: account)

        var staleDeletes: [(service: String, account: String)] = staleIdentifiers.map {
            (service: XcodeAccountStore.usernameService, account: $0)
        }
        for staleUsername in staleUsernames {
            staleDeletes.append((service: XcodeAccountStore.tokenService, account: staleUsername))
            staleDeletes.append((service: XcodeAccountStore.alternateDSIDService, account: staleUsername))
        }
        if !staleDeletes.isEmpty {
            try await deleteKeychainItems(staleDeletes, for: account)
        }

        keptEntries.append([
            "identifier": identifier,
            "userDescription": username,
        ])
        try await saveXcodeAccountEntries(keptEntries, into: preferences, for: account)
    }

    @discardableResult
    func removeXcodeAccount(username: String, as user: String) async throws -> String? {
        let account = try await requireAccount(named: user)
        let (preferences, entries) = try await loadXcodeAccountEntries(for: account)
        guard !entries.isEmpty else {
            return nil
        }
        let resolved = try await resolveXcodeAccountEntries(entries, for: account)

        var removedIdentifiers: [String] = []
        var removedUsernames: [String] = []
        var keptEntries: [[String: Any]] = []

        for entry in resolved {
            let candidate = entry.username ?? (entry.raw["userDescription"] as? String)
            if candidate?.caseInsensitiveCompare(username) == .orderedSame {
                removedIdentifiers.append(entry.identifier)
                if let stored = entry.username {
                    removedUsernames.append(stored)
                }
            } else {
                keptEntries.append(entry.raw)
            }
        }
        guard !removedIdentifiers.isEmpty else {
            return nil
        }

        try await saveXcodeAccountEntries(keptEntries, into: preferences, for: account)

        var deletes: [(service: String, account: String)] = removedIdentifiers.map {
            (service: XcodeAccountStore.usernameService, account: $0)
        }
        var seenUsernames: Set<String> = []
        for name in removedUsernames + [username] where seenUsernames.insert(name).inserted {
            deletes.append((service: XcodeAccountStore.tokenService, account: name))
            deletes.append((service: XcodeAccountStore.alternateDSIDService, account: name))
        }
        try await deleteKeychainItems(deletes, for: account)
        return removedUsernames.first ?? username
    }

    func virtualMac(of user: String) async throws -> DarwinVirtualMac {
        let output = try await runHelper("swipterm-anisette", arguments: ["status"], for: requireAccount(named: user))
        return try PropertyListDecoder().decode(DarwinVirtualMac.self, from: Data(output.utf8))
    }

    /// The server registers the virtual Mac of `user` again when it doesn’t know it.
    func setAnisetteServer(_ server: String, for user: String) async throws {
        _ = try await runHelper("swipterm-anisette", arguments: ["server", server], for: requireAccount(named: user))
    }

    /// The headers that identify the virtual Mac of `user` in a request to Apple. Registers it with Apple when it isn’t
    /// yet, and again when `renewing`.
    func virtualMacHeaders(of user: String, renewing: Bool = false) async throws -> [String: String] {
        let output = try await runHelper(
            "swipterm-anisette",
            arguments: [renewing ? "renew" : "headers"],
            for: requireAccount(named: user)
        )
        return try PropertyListDecoder().decode([String: String].self, from: Data(output.utf8))
    }

    private func requireAccount(named user: String) async throws -> DarwinAccount {
        guard let account = try await fileSystem.account(named: user) else {
            throw POSIXError(.ENOENT)
        }
        return account
    }

    private func loadXcodeAccountEntries(for account: DarwinAccount) async throws -> ([String: Any], [[String: Any]]) {
        let path = "\(account.home)/Library/Preferences/\(XcodeAccountStore.preferencesDomain).plist"
        let data: Data
        do {
            data = try await fileSystem.contents(of: path)
        } catch let error as POSIXError where error.code == .ENOENT {
            return ([:], [])
        }
        guard let preferences = try PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any] else {
            return ([:], [])
        }
        let lists = preferences[XcodeAccountStore.appleIDListsKey] as? [String: Any]
        let entries = lists?[XcodeAccountStore.productionListKey] as? [[String: Any]] ?? []
        return (preferences, entries)
    }

    private func saveXcodeAccountEntries(
        _ entries: [[String: Any]],
        into preferences: [String: Any],
        for account: DarwinAccount
    ) async throws {
        var updated = preferences
        var lists = updated[XcodeAccountStore.appleIDListsKey] as? [String: Any] ?? [:]
        lists[XcodeAccountStore.productionListKey] = entries
        updated[XcodeAccountStore.appleIDListsKey] = lists
        let data = try PropertyListSerialization.data(fromPropertyList: updated, format: .binary, options: 0)
        let directory = "\(account.home)/Library/Preferences"
        try await fileSystem.createDirectory(directory, permissions: 0o700, withIntermediateDirectories: true)
        try await fileSystem.writeFile(
            "\(directory)/\(XcodeAccountStore.preferencesDomain).plist",
            contents: data,
            permissions: 0o600
        )
    }

    private func resolveXcodeAccountEntries(
        _ entries: [[String: Any]],
        for account: DarwinAccount
    ) async throws -> [(identifier: String, username: String?, raw: [String: Any])] {
        let valid = entries.compactMap { entry -> (identifier: String, raw: [String: Any])? in
            guard let identifier = entry["identifier"] as? String, !identifier.isEmpty else {
                return nil
            }
            return (identifier, entry)
        }
        guard !valid.isEmpty else {
            return []
        }
        let values = try await readKeychainItems(
            valid.map { (service: XcodeAccountStore.usernameService, account: $0.identifier) },
            for: account
        )
        return zip(valid, values).map { item, data in
            let username = data.flatMap { String(data: $0, encoding: .utf8) }.flatMap { $0.isEmpty ? nil : $0 }
            return (item.identifier, username, item.raw)
        }
    }

    private func readKeychainItems(
        _ items: [(service: String, account: String)],
        accessGroup: String? = XcodeAccountStore.keychainAccessGroup,
        for account: DarwinAccount
    ) async throws -> [Data?] {
        let request: [String: Any] = [
            "action": "get",
            "items": items.map { [
                "service": $0.service,
                "account": $0.account,
                "accessGroup": accessGroup,
            ].compactMapValues { $0 } },
        ]
        let output = try await runKeychainHelper(request, for: account)
        guard let list = try PropertyListSerialization.propertyList(from: Data(output.utf8), format: nil) as? [[String: Any]],
              list.count == items.count
        else {
            throw CocoaError(.fileReadCorruptFile)
        }
        return list.map { $0["data"] as? Data }
    }

    private func writeKeychainItems(
        _ items: [(service: String, account: String, data: Data)],
        accessGroup: String? = XcodeAccountStore.keychainAccessGroup,
        for account: DarwinAccount
    ) async throws {
        let request: [String: Any] = [
            "action": "set",
            "items": items.map { item in
                var attributes: [String: Any] = ["service": item.service, "account": item.account, "data": item.data]
                attributes["accessGroup"] = accessGroup
                return attributes
            },
        ]
        _ = try await runKeychainHelper(request, for: account)
    }

    private func deleteKeychainItems(
        _ items: [(service: String, account: String)],
        accessGroup: String? = XcodeAccountStore.keychainAccessGroup,
        for account: DarwinAccount
    ) async throws {
        let request: [String: Any] = [
            "action": "delete",
            "items": items.map { [
                "service": $0.service,
                "account": $0.account,
                "accessGroup": accessGroup,
            ].compactMapValues { $0 } },
        ]
        _ = try await runKeychainHelper(request, for: account)
    }

    private func runKeychainHelper(_ request: [String: Any], for account: DarwinAccount) async throws -> String {
        let payload = try PropertyListSerialization.data(fromPropertyList: request, format: .binary, options: 0)
        var template = Array(FileManager.default.temporaryDirectory.appendingPathComponent("keychain.XXXXXX").path.utf8CString)
        let descriptor = mkostemp(&template, O_CLOEXEC)
        guard descriptor >= 0 else {
            throw POSIXError(POSIXErrorCode(rawValue: errno)!)
        }
        unlink(template)
        let input = FileHandle(fileDescriptor: descriptor, closeOnDealloc: true)
        defer { try? input.close() }
        try input.write(contentsOf: payload)
        try input.seek(toOffset: 0)
        return try await runHelper("swipterm-keychain", for: account, standardInput: .fileDescriptor(input.fileDescriptor))
    }

    private func runHelper(
        _ name: String,
        arguments: [String] = [],
        for account: DarwinAccount,
        standardInput: DarwinProcess.StandardIO = .null
    ) async throws -> String {
        try await run(
            "/usr/libexec/\(name)",
            arguments: arguments,
            as: account.name,
            environment: [
                "HOME": account.home,
                "USER": account.name,
                "LOGNAME": account.name,
                "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
            ],
            standardInput: standardInput
        )
    }
}

/// The Mac that Xcode signs in to Apple as when the device doesn’t let apps use its own identity.
public struct DarwinVirtualMac: Decodable, Sendable {
    /// The URL of the anisette server, which creates the one-time passwords of the Mac.
    public let server: String
    /// Whether Apple knows the Mac. The Xcode of the container uses it from then on.
    public let isRegistered: Bool

    private enum CodingKeys: String, CodingKey {
        case server = "Server"
        case isRegistered = "Registered"
    }
}

/// DVTDeveloperAccountManager and com.apple.dt.Xcode.KeychainService credential layout in Xcode.
private enum XcodeAccountStore {
    static let preferencesDomain = "com.apple.dt.Xcode"
    static let appleIDListsKey = "DVTDeveloperAccountManagerAppleIDLists"
    static let productionListKey = "IDE.Identifiers.Prod"
    static let keychainAccessGroup = "59GAB85EFG.com.apple.dt.Xcode"
    static let usernameService = "Xcode-Username"
    static let tokenService = "Xcode-Token"
    static let alternateDSIDService = "Xcode-AlternateDSID"
}
