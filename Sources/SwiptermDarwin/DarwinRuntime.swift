import Foundation
import LibSwiptermDarwin
import SwiptermKit

public final class DarwinRuntime: @unchecked Sendable {
    public enum ExecutionMode: Sendable {
        /// JIT where this process can make executable memory, the interpreter otherwise.
        case automatic
        /// Guest code runs natively from executable memory.
        case jit
        /// Guest code runs in an interpreter and needs no executable memory.
        case interpreter
    }

    public struct Configuration: Sendable {
        let system: URL
        let data: URL
        let hostname: String
        let executionMode: ExecutionMode
        let blocksDevicePairing: Bool

        /// Runs on the read-only `system` that `DarwinSystem.install(into:)` returned, with the data volume at `data`
        /// as the writable layer, which starting the runtime brings up to the system's template. The first runtime of
        /// the process decides `executionMode` for every later one. `blocksDevicePairing` refuses connections of guests
        /// to lockdownd and remotepairingd on hosts of the network.
        public init(
            system: URL,
            data: URL,
            hostname: String,
            executionMode: ExecutionMode = .automatic,
            blocksDevicePairing: Bool = false
        ) {
            self.system = system
            self.data = data
            self.hostname = hostname
            self.executionMode = executionMode
            self.blocksDevicePairing = blocksDevicePairing
        }
    }

    public struct Statistics: Hashable, Sendable {
        public let processes: UInt32
        public let threads: UInt32
        public let domains: UInt32
        public let zombies: UInt32
        public let codeBytes: Int
    }

    let handle: OpaquePointer
    private let stateCondition = NSCondition()
    private var registeredCommands: [Unmanaged<CommandBox>] = []
    private var activeOperations = 0
    private var isShutDown = false
    private var isShutdownComplete = false

    /// For JIT on iOS, `LinuxRuntime.prepareJIT()` must succeed before the first runtime is created; on iOS 26 and later
    /// guest code runs only in executable memory that `requestJITMemory()` asks it to prepare.
    public init(_ configuration: Configuration) throws {
        let callbacks = swipterm_darwin_callbacks(
            context: nil,
            process_exit: { _, context, status in
                Unmanaged<TerminationState<DarwinProcess.Termination>>.fromOpaque(context!).takeRetainedValue()
                    .exit(DarwinProcess.Termination(status: status))
            },
            command_start: { context, invocation, argc, argv, envp, workingDirectory, input, output, error in
                CommandBox.start(context, DarwinInvocationEndpoint(pointer: invocation!), argc, argv, envp, workingDirectory, (input, output, error))
            },
            command_abort: InvocationBox.abort,
            command_resize: InvocationBox.resize,
            command_release: InvocationBox.release
        )
        var handle: OpaquePointer?
        var message: UnsafeMutablePointer<CChar>?
        let code = configuration.system.withUnsafeFileSystemRepresentation { system in
            configuration.data.withUnsafeFileSystemRepresentation { data in
                configuration.hostname.withCString { hostname in
                    var options = swipterm_darwin_options(
                        system_path: system,
                        data_path: data,
                        hostname: hostname,
                        callbacks: callbacks,
                        execution_mode: configuration.executionMode.mode,
                        blocks_device_pairing: configuration.blocksDevicePairing
                    )
                    return swipterm_darwin_create(&options, &handle, &message)
                }
            }
        }
        try checkDarwin(code, message: message)
        self.handle = handle!
    }

    /// Asks `LinuxRuntime.prepareJIT()` to also prepare the executable memory guest code needs where only a debugger can
    /// make it (iOS 26 and later). Call it before `prepareJIT()`; later calls do nothing.
    public static func requestJITMemory() throws {
        let code = swipterm_darwin_request_jit_memory()
        if code != 0 {
            throw POSIXError(POSIXErrorCode(rawValue: -code)!)
        }
    }

    /// Links the Xcode tools that render through private host frameworks (actool) into the app; an app that never
    /// calls this leaves them out.
    @_alwaysEmitIntoClient
    public static func linkXcodeTools() {
        swipterm_darwin_link_xcode_tools()
    }

    deinit {
        guard !isShutDown else {
            return
        }
        let teardown = UnsafeSendable(value: (handle: handle, commands: registeredCommands))
        DispatchQueue.global(qos: .utility).async {
            swipterm_darwin_destroy(teardown.value.handle)
            for command in teardown.value.commands {
                command.release()
            }
        }
    }

    public func shutdown() {
        let commands: [Unmanaged<CommandBox>]? = stateCondition.withLock {
            if isShutDown {
                while !isShutdownComplete {
                    stateCondition.wait()
                }
                return nil
            }
            isShutDown = true
            while activeOperations > 0 {
                stateCondition.wait()
            }
            defer { registeredCommands.removeAll() }
            return registeredCommands
        }
        guard let commands else {
            return
        }
        swipterm_darwin_destroy(handle)
        for command in commands {
            command.release()
        }
        stateCondition.withLock {
            isShutdownComplete = true
            stateCondition.broadcast()
        }
    }

    public func spawn(_ configuration: DarwinProcess.Configuration) async throws -> DarwinProcess {
        try await DarwinProcess(runtime: self, configuration)
    }

    public func makeTerminal(size: DarwinTerminal.Size) throws(POSIXError) -> DarwinTerminal {
        try DarwinTerminal(runtime: self, size: size)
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
        let registered = Unmanaged.passRetained(CommandBox(name: name, handler: handler))
        let context = UnsafeSendable(value: registered.toOpaque())
        do {
            try await withActiveHandleBlocking { container in
                try checkDarwin(swipterm_darwin_register_command(container, name, context.value))
            }
        } catch {
            registered.release()
            throw error
        }
        stateCondition.withLock {
            registeredCommands.append(registered)
        }
    }

    /// Whether guest code runs natively from executable memory rather than in the interpreter.
    public var isUsingJIT: Bool {
        swipterm_darwin_is_using_jit(handle)
    }

    public var statistics: Statistics {
        get throws(POSIXError) {
            var stats = swipterm_darwin_stats()
            try withActiveHandle { swipterm_darwin_get_stats($0, &stats) }
            return Statistics(
                processes: stats.processes,
                threads: stats.threads,
                domains: stats.domains,
                zombies: stats.zombies,
                codeBytes: stats.code_bytes
            )
        }
    }

    private func beginOperation() throws(POSIXError) {
        stateCondition.lock()
        defer { stateCondition.unlock() }
        if isShutDown {
            throw POSIXError(.ESHUTDOWN)
        }
        activeOperations += 1
    }

    private func endOperation() {
        stateCondition.withLock {
            activeOperations -= 1
            if activeOperations == 0 {
                stateCondition.broadcast()
            }
        }
    }

    func withActiveHandle<Result>(_ body: (OpaquePointer) throws(POSIXError) -> Result) throws(POSIXError) -> Result {
        try beginOperation()
        defer { endOperation() }
        return try body(handle)
    }

    func withActiveHandleBlocking<Result: Sendable>(
        _ body: @escaping @Sendable (OpaquePointer) throws -> Result
    ) async throws -> Result {
        try beginOperation()
        defer { endOperation() }
        let container = UnsafeSendable(value: handle)
        return try await blocking {
            try body(container.value)
        }
    }
}

extension DarwinRuntime: HostCommandRegistry {}

struct DarwinInvocationEndpoint: InvocationEndpoint, @unchecked Sendable {
    let pointer: OpaquePointer

    func enableRawTerminal() throws -> LinuxTerminal.Size? {
        var columns: UInt16 = 0
        var rows: UInt16 = 0
        let status = swipterm_darwin_invocation_raw_tty(pointer, &columns, &rows)
        if status == -ENOTTY {
            return nil
        }
        try checkDarwin(-status)
        return LinuxTerminal.Size(columns: columns, rows: rows)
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

extension DarwinRuntime.ExecutionMode {
    var mode: swipterm_darwin_execution_mode {
        switch self {
        case .automatic: SWIPTERM_DARWIN_EXECUTION_AUTOMATIC
        case .jit: SWIPTERM_DARWIN_EXECUTION_JIT
        case .interpreter: SWIPTERM_DARWIN_EXECUTION_INTERPRETER
        }
    }
}
