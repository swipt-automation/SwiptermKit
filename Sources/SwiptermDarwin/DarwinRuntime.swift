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
    private let stateCondition = NSCondition()
    private var registeredCommands: [CommandBox] = []
    private var activeOperations = 0
    private var isShutDown = false
    private var isShutdownComplete = false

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

    deinit {
        guard !isShutDown else { return }
        let container = UnsafeSendable(value: handle)
        DispatchQueue.global(qos: .utility).async { [registeredCommands] in
            withExtendedLifetime(registeredCommands) {
                swipterm_darwin_destroy(container.value)
            }
        }
    }

    public func shutdown() {
        stateCondition.lock()
        if isShutDown {
            while !isShutdownComplete {
                stateCondition.wait()
            }
            stateCondition.unlock()
            return
        }
        isShutDown = true
        while activeOperations > 0 {
            stateCondition.wait()
        }
        stateCondition.unlock()
        swipterm_darwin_destroy(handle)
        registeredCommands.removeAll()
        stateCondition.withLock {
            isShutdownComplete = true
            stateCondition.broadcast()
        }
    }

    public func spawn(_ configuration: DarwinProcess.Configuration) async throws -> DarwinProcess {
        try await withActiveHandleBlocking { container in
            try DarwinProcess(runtime: self, container: container, configuration)
        }
    }

    /// Shows `hostDirectory` at `guestPath` with its files owned by `owner` and `group`, as external storage: ownership
    /// changes are ignored and set-ID bits have no effect.
    public func mount(
        _ hostDirectory: URL, at guestPath: String, readOnly: Bool, owner: uid_t, group: gid_t
    ) async throws {
        let hostPath = hostDirectory.path
        try await withActiveHandleBlocking { container in
            try checkDarwin(swipterm_darwin_mount(container, hostPath, guestPath, readOnly, owner, group))
        }
    }

    public func unmount(at guestPath: String) async throws {
        try await withActiveHandleBlocking { container in
            try checkDarwin(swipterm_darwin_unmount(container, guestPath))
        }
    }

    public func registerCommand(named name: String, handler: @escaping HostCommandHandler) async throws {
        let command = CommandBox(name: name, handler: handler)
        try await withActiveHandleBlocking { container in
            let context = Unmanaged.passUnretained(command).toOpaque()
            try checkDarwin(swipterm_darwin_register_command(container, name, context))
            self.stateCondition.withLock {
                self.registeredCommands.append(command)
            }
        }
    }

    private func withActiveHandleBlocking<Result: Sendable>(
        _ body: @escaping @Sendable (OpaquePointer) throws -> Result
    ) async throws -> Result {
        try stateCondition.withLock {
            if isShutDown { throw POSIXError(.ESHUTDOWN) }
            activeOperations += 1
        }
        defer {
            stateCondition.withLock {
                activeOperations -= 1
                if activeOperations == 0 {
                    stateCondition.broadcast()
                }
            }
        }
        return try await blocking {
            try body(self.handle)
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
