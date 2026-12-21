import Foundation
import LibSwiptermDarwin
@_exported import SwiptermSupport

public final class DarwinRuntime: HostCommandRegistry, @unchecked Sendable {
    public struct Configuration: Sendable {
        let runner: URL
        let system: URL
        let data: URL
        let run: URL
        let hostname: String

        public init(runner: URL, system: URL, data: URL, run: URL, hostname: String) {
            self.runner = runner
            self.system = system
            self.data = data
            self.run = run
            self.hostname = hostname
        }
    }

    private let handle: OpaquePointer
    private let lock = NSLock()
    private var registeredCommands: [CommandBox] = []

    public static func isSupported(runner: URL) -> Bool {
        swipterm_darwin_supported(runner.path)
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
        var handle: OpaquePointer?
        var message: UnsafeMutablePointer<CChar>?
        let code = configuration.runner.withUnsafeFileSystemRepresentation { runner in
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
        swipterm_darwin_destroy(handle)
        lock.withLock {
            registeredCommands.removeAll()
        }
    }

    public func spawn(_ configuration: DarwinProcess.Configuration) async throws -> DarwinProcess {
        let container = UnsafeSendable(value: handle)
        return try await blocking {
            try DarwinProcess(container: container.value, configuration)
        }
    }

    /// Shows `hostDirectory` at `guestPath` with its files owned by `owner` and `group`, as external storage: ownership
    /// changes are ignored and set-ID bits have no effect.
    public func mount(
        _ hostDirectory: URL, at guestPath: String, readOnly: Bool, owner: uid_t, group: gid_t
    ) async throws {
        let container = UnsafeSendable(value: handle)
        let hostPath = hostDirectory.path
        try await blocking {
            try checkDarwin(swipterm_darwin_mount(container.value, hostPath, guestPath, readOnly, owner, group))
        }
    }

    public func unmount(at guestPath: String) async throws {
        let container = UnsafeSendable(value: handle)
        try await blocking {
            try checkDarwin(swipterm_darwin_unmount(container.value, guestPath))
        }
    }

    public func registerCommand(named name: String, handler: @escaping HostCommandHandler) async throws {
        let command = CommandBox(name: name, handler: handler)
        let container = UnsafeSendable(value: handle)
        try await blocking {
            let context = Unmanaged.passUnretained(command).toOpaque()
            try checkDarwin(swipterm_darwin_register_command(container.value, name, context))
            self.lock.withLock {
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
