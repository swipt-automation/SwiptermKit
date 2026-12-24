import Foundation
import LibSwiptermDarwin
@_exported import SwiptermDarwinSystem
@_exported import SwiptermSupport

public final class DarwinRuntime: HostCommandRegistry, @unchecked Sendable {
    public struct Configuration: Sendable {
        let data: URL
        let run: URL
        let hostname: String
        let workers: DarwinWorkers?
        let systemRoot: URL?
        let listenersHandler: @Sendable ([DarwinListener]) -> Void

        /// Runs processes in `workers`, or else with the runner in the app's bundle, which needs
        /// ``DarwinRuntime/isSupported``. Without a `systemRoot`, the app's bundle must contain the system.
        public init(
            data: URL, run: URL, hostname: String, workers: DarwinWorkers? = nil, systemRoot: URL? = nil,
            listenersHandler: @escaping @Sendable ([DarwinListener]) -> Void = { _ in }
        ) {
            self.data = data
            self.run = run
            self.hostname = hostname
            self.workers = workers
            self.systemRoot = systemRoot
            self.listenersHandler = listenersHandler
        }
    }

    let container = ContainerHandle()
    private let workers: WorkerPool?
    private let callbacks: ContainerCallbacks
    private let state = NSLock()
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
        callbacks = ContainerCallbacks(listenersHandler: configuration.listenersHandler)
        let callbacks = swipterm_darwin_callbacks(
            command_start: { context, invocation, argc, argv, envp, workingDirectory, input, output, error in
                CommandBox.start(context, DarwinInvocationEndpoint(pointer: invocation!), argc, argv, envp, workingDirectory, (input, output, error))
            },
            command_abort: InvocationBox.abort,
            command_resize: InvocationBox.resize,
            command_release: InvocationBox.release,
            listeners_changed: { context, listeners, count in
                Unmanaged<ContainerCallbacks>.fromOpaque(context!).takeUnretainedValue()
                    .listenersHandler(UnsafeBufferPointer(start: listeners, count: count).map(DarwinListener.init))
            },
            usb_released: { context in
                Unmanaged<USBAttachment>.fromOpaque(context!).takeRetainedValue().released()
            },
            context: Unmanaged.passUnretained(callbacks).toOpaque()
        )
        guard let runner = configuration.workers == nil ? Self.runner?.path : "" else {
            throw POSIXError(.ENOENT)
        }
        workers = configuration.workers.map { [container] in WorkerPool($0, container: container) }
        var handle: OpaquePointer?
        var message: UnsafeMutablePointer<CChar>?
        let code = runner.withCString { runner in
            (configuration.systemRoot ?? DarwinSystem.root).withUnsafeFileSystemRepresentation { system in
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
                            return workers?.create(&options, &handle, &message)
                                ?? swipterm_darwin_create(&options, &handle, &message)
                        }
                    }
                }
            }
        }
        if code != 0 {
            container.close()
            workers?.stop()
        }
        try checkDarwin(code, message: message)
        container.open(handle!)
    }

    public func shutdown() {
        guard let handle = container.close() else {
            return
        }
        swipterm_darwin_destroy(handle)
        workers?.stop()
        registeredCommands.removeAll()
    }

    func withContainer<Result: Sendable>(
        _ body: @escaping @Sendable (OpaquePointer) throws -> Result
    ) async throws -> Result {
        try await blocking { [container] in
            try container.use(body)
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
        try await withContainer { [workers, container] handle in
            let id = try DarwinProcess.spawn(configuration, in: handle)
            return workers?.process(id) ?? DarwinProcess(child: id, of: container)
        }
    }

    /// Returns what the processes of the container used since the last call, including those that ended. Returns nothing
    /// yet when all of them together used less than `minimumCPUNanoseconds`.
    public func collectProcessEnergy(minimumCPUNanoseconds: UInt64 = 0) async throws -> [ProcessEnergySample] {
        try await withContainer { container in
            var samples: [ProcessEnergySample] = []
            withUnsafeMutablePointer(to: &samples) { samples in
                swipterm_darwin_collect_usage(container, minimumCPUNanoseconds, samples) { context, name, cpu, energy in
                    context!.assumingMemoryBound(to: [ProcessEnergySample].self).pointee.append(ProcessEnergySample(
                        name: String(cString: name!),
                        energyNanojoules: energy,
                        cpuMicroseconds: cpu / 1000
                    ))
                }
            }
            return samples
        }
    }

    /// Opens a terminal for processes of this container. The caller closes the slave.
    public func openTerminal(size: TerminalSize) throws -> (terminal: any TerminalEndpoint, slave: Int32) {
        guard let workers else {
            return try PTY.open(size: size)
        }
        return try workers.openTerminal(size: size)
    }

    /// Starts the daemons and the agents of `user` that the property lists of launchd in the container ask for.
    public func startServices(for user: String) async throws {
        try await withContainer { container in
            swipterm_darwin_start_services(container, user)
        }
    }

    /// Shows `hostDirectory` at `guestPath` with its files owned by `owner` and `group`, as external storage: ownership
    /// changes are ignored and set-ID bits have no effect.
    public func mount(
        _ hostDirectory: URL, at guestPath: String, readOnly: Bool, owner: uid_t, group: gid_t
    ) async throws {
        let hostPath = hostDirectory.path
        try await withContainer { container in
            var message: UnsafeMutablePointer<CChar>?
            let code = swipterm_darwin_mount(container, hostPath, guestPath, readOnly, owner, group, &message)
            try checkDarwin(code, message: message)
        }
    }

    public func unmount(at guestPath: String) async throws {
        try await withContainer { container in
            try checkDarwin(swipterm_darwin_unmount(container, guestPath))
        }
    }

    public func registerCommand(named name: String, handler: @escaping HostCommandHandler) async throws {
        let command = CommandBox(name: name, handler: handler)
        try await withContainer { container in
            let context = Unmanaged.passUnretained(command).toOpaque()
            try checkDarwin(swipterm_darwin_register_command(container, name, context))
            self.state.withLock {
                self.registeredCommands.append(command)
            }
        }
    }
}

/// A socket of a container that receives connections or datagrams.
public struct DarwinListener: Sendable {
    public let isUDP: Bool
    public let address: String
    public let port: UInt16
    /// The port that reaches the listener on the device: over the loopback interface, or at `address` when that is specific.
    public let devicePort: UInt16
    public let processID: pid_t
    public let processName: String?
    /// Whether the process belongs to a session instead of a service of launchd.
    public let isSession: Bool

    init(_ listener: swipterm_darwin_listener) {
        isUDP = listener.udp
        address = withUnsafeBytes(of: listener.address) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
        port = listener.port
        devicePort = listener.device_port
        processID = listener.process
        processName = listener.name.map { String(cString: $0) }
        isSession = listener.session
    }
}

private final class ContainerCallbacks: Sendable {
    let listenersHandler: @Sendable ([DarwinListener]) -> Void

    init(listenersHandler: @escaping @Sendable ([DarwinListener]) -> Void) {
        self.listenersHandler = listenersHandler
    }
}

/// Keeps the container alive while it is in use.
final class ContainerHandle: @unchecked Sendable {
    private let state = NSCondition()
    private var pointer: OpaquePointer?
    private var isClosed = false
    private var uses = 0

    func open(_ pointer: OpaquePointer) {
        state.withLock {
            self.pointer = pointer
            state.broadcast()
        }
    }

    /// Waits until the container was created. Throws once it is being destroyed.
    func use<Result>(_ body: (OpaquePointer) throws -> Result) throws -> Result {
        let pointer = try state.withLock {
            while pointer == nil, !isClosed {
                state.wait()
            }
            guard let pointer, !isClosed else {
                throw POSIXError(.EIO)
            }
            uses += 1
            return pointer
        }
        defer {
            state.withLock {
                uses -= 1
                state.broadcast()
            }
        }
        return try body(pointer)
    }

    /// Returns the container to destroy, unless it was closed before.
    @discardableResult
    func close() -> OpaquePointer? {
        state.withLock {
            guard !isClosed else {
                return nil
            }
            isClosed = true
            state.broadcast()
            while uses > 0 {
                state.wait()
            }
            return pointer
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

/// Frees `message`, which describes the error to the user.
func checkDarwin(_ code: Int32, message: UnsafeMutablePointer<CChar>? = nil) throws(POSIXError) {
    defer {
        free(message)
    }
    guard code != 0 else {
        return
    }
    let description = message.map { [NSLocalizedDescriptionKey: String(cString: $0)] } ?? [:]
    throw POSIXError(POSIXErrorCode(rawValue: code)!, userInfo: description)
}
