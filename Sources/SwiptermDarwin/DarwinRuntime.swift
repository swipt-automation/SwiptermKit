import Foundation
import LibSwiptermDarwin
@_exported import SwiptermSupport

public final class DarwinRuntime: HostCommandRegistry, @unchecked Sendable {
    public struct Configuration: Sendable {
        let system: URL
        let data: URL
        let run: URL
        let hostname: String

        public init(system: URL, data: URL, run: URL, hostname: String) {
            self.system = system
            self.data = data
            self.run = run
            self.hostname = hostname
        }
    }

    private let handle: OpaquePointer
    private let state = NSCondition()
    private var isShutDown = false
    private var activeOperations = 0
    private var registeredCommands: [CommandBox] = []
    private var isInstallingXcode = false

    public var fileSystem: DarwinFileSystem {
        DarwinFileSystem(runtime: self)
    }

    private static let runner = Bundle.main.privateFrameworksURL
        .flatMap { Bundle(url: $0.appendingPathComponent("LibSwiptermDarwin.framework")) }?
        .url(forResource: "swipterm-darwin-runner", withExtension: nil)

    public static var isSupported: Bool {
        runner.map { swipterm_darwin_supported($0.path) } ?? false
    }

    public static func cleanup(run: URL) throws {
        var message: UnsafeMutablePointer<CChar>?
        let code = swipterm_darwin_cleanup(run.path, &message)
        try checkDarwin(code, message: message)
    }

    public init(_ configuration: Configuration) throws {
        let callbacks = swipterm_darwin_callbacks(
            command_start: { context, invocation, argc, argv, envp, workingDirectory, input, output, error in
                CommandBox.start(context, DarwinInvocationEndpoint(pointer: invocation!), argc, argv, envp, workingDirectory, (input, output, error))
            },
            command_abort: InvocationBox.abort,
            command_resize: InvocationBox.resize,
            command_release: InvocationBox.release
        )
        guard let runner = Self.runner else {
            throw POSIXError(.ENOENT)
        }
        var handle: OpaquePointer?
        var message: UnsafeMutablePointer<CChar>?
        let code = runner.withUnsafeFileSystemRepresentation { runner in
            configuration.system.withUnsafeFileSystemRepresentation { system in
                configuration.data.withUnsafeFileSystemRepresentation { data in
                    configuration.run.withUnsafeFileSystemRepresentation { run in
                        configuration.hostname.withCString { hostname in
                            var options = swipterm_darwin_options(
                                runner_path: runner,
                                system_path: system,
                                data_path: data,
                                run_path: run,
                                hostname: hostname,
                                callbacks: callbacks
                            )
                            return swipterm_darwin_create(&options, &handle, &message)
                        }
                    }
                }
            }
        }
        try checkDarwin(code, message: message)
        self.handle = handle!
    }

    public func shutdown() {
        state.lock()
        guard !isShutDown else {
            state.unlock()
            return
        }
        isShutDown = true
        while activeOperations > 0 {
            state.wait()
        }
        state.unlock()
        swipterm_darwin_destroy(handle)
        registeredCommands.removeAll()
    }

    func withActiveContainer<Result: Sendable>(
        _ body: @escaping @Sendable (OpaquePointer) throws -> Result
    ) async throws -> Result {
        try state.withLock {
            guard !isShutDown else {
                throw POSIXError(.EIO)
            }
            activeOperations += 1
        }
        defer {
            state.withLock {
                activeOperations -= 1
                state.broadcast()
            }
        }
        let container = UnsafeSendable(value: handle)
        return try await blocking {
            try body(container.value)
        }
    }

    func withXcodeInstallation<Result>(_ body: () async throws -> Result) async throws -> Result {
        try state.withLock {
            guard !isInstallingXcode else {
                throw POSIXError(.EBUSY)
            }
            isInstallingXcode = true
        }
        defer {
            state.withLock { isInstallingXcode = false }
        }
        return try await body()
    }

    public func spawn(_ configuration: DarwinProcess.Configuration) async throws -> DarwinProcess {
        try await withActiveContainer { container in
            try DarwinProcess(container: container, configuration)
        }
    }

    /// Shows `hostDirectory` at `guestPath` with its files owned by `owner` and `group`, as external storage: ownership
    /// changes are ignored and set-ID bits have no effect.
    public func mount(
        _ hostDirectory: URL, at guestPath: String, readOnly: Bool, owner: uid_t, group: gid_t
    ) async throws {
        let hostPath = hostDirectory.path
        try await withActiveContainer { container in
            try checkDarwin(swipterm_darwin_mount(container, hostPath, guestPath, readOnly, owner, group))
        }
    }

    public func unmount(at guestPath: String) async throws {
        try await withActiveContainer { container in
            try checkDarwin(swipterm_darwin_unmount(container, guestPath))
        }
    }

    public func registerCommand(named name: String, handler: @escaping HostCommandHandler) async throws {
        let command = CommandBox(name: name, handler: handler)
        try await withActiveContainer { container in
            let context = Unmanaged.passUnretained(command).toOpaque()
            try checkDarwin(swipterm_darwin_register_command(container, name, context))
            self.state.withLock {
                self.registeredCommands.append(command)
            }
        }
    }
}

struct DarwinInvocationEndpoint: InvocationEndpoint, @unchecked Sendable {
    let pointer: OpaquePointer

    func enableRawTerminal() throws -> TerminalSize? {
        var columns: UInt16 = 0
        var rows: UInt16 = 0
        let status = swipterm_darwin_invocation_raw_tty(pointer, &columns, &rows)
        if status == -ENOTTY {
            return nil
        }
        try checkDarwin(-status)
        return TerminalSize(columns: columns, rows: rows)
    }

    func finish(status: Int32) {
        swipterm_darwin_invocation_finish(pointer, status)
        swipterm_darwin_invocation_release(pointer)
    }
}

func checkDarwin(_ code: Int32) throws(POSIXError) {
    if code != 0 {
        throw POSIXError(POSIXErrorCode(rawValue: code)!)
    }
}

func checkDarwin(_ code: Int32, message: UnsafeMutablePointer<CChar>?) throws {
    guard code != 0 else {
        return
    }
    if let message {
        throw MessageError(consuming: message)
    }
    try checkDarwin(code)
}
