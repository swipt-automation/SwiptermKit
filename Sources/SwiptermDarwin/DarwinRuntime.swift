import Foundation
import LibSwiptermDarwin
@_exported import SwiptermDarwinSystem
@_exported import SwiptermSupport

public final class DarwinRuntime: HostCommandRegistry, @unchecked Sendable {
    public struct Configuration: Sendable {
        let data: URL
        let run: URL
        let cache: URL
        let hostname: String
        let signer: DarwinSigner
        let workers: DarwinWorkers?
        let systemImage: URL?
        let prepareXcodeDependencies: DarwinXcodeDependencyHandler
        let listenersHandler: @Sendable ([DarwinListener]) -> Void
        let failureHandler: @Sendable (any Error) -> Void

        public init(
            data: URL, run: URL, cache: URL, hostname: String, signer: DarwinSigner, workers: DarwinWorkers? = nil,
            systemImage: URL? = nil,
            prepareXcodeDependencies: @escaping DarwinXcodeDependencyHandler,
            listenersHandler: @escaping @Sendable ([DarwinListener]) -> Void = { _ in },
            failureHandler: @escaping @Sendable (any Error) -> Void
        ) {
            self.data = data
            self.run = run
            self.cache = cache
            self.hostname = hostname
            self.signer = signer
            self.workers = workers
            self.systemImage = systemImage
            self.prepareXcodeDependencies = prepareXcodeDependencies
            self.listenersHandler = listenersHandler
            self.failureHandler = failureHandler
        }
    }

    let container = ContainerHandle()
    let prepareXcodeDependencies: DarwinXcodeDependencyHandler
    private let workers: WorkerPool?
    private let callbacks: ContainerCallbacks
    private let state = NSLock()
    private var registeredCommands: [CommandBox] = []
    private var isInstallingXcode = false
    private var memoryPressure: (any DispatchSourceMemoryPressure)?

    public var fileSystem: DarwinFileSystem {
        DarwinFileSystem(runtime: self)
    }

    private static let runner = Bundle.main.privateFrameworksURL
        .flatMap { Bundle(url: $0.appendingPathComponent("LibSwiptermDarwin.framework")) }?
        .url(forResource: "swipterm-darwin-runner", withExtension: nil)

    public static var isSupported: Bool {
        runner.map { swipterm_darwin_supported($0.path) } ?? false
    }

    public static func cleanup(run: URL) async throws {
        try await withVolumeAccess {
            var message: UnsafeMutablePointer<CChar>?
            let code = swipterm_darwin_cleanup(run.path, &message)
            try checkDarwin(code, message: message)
        }
    }

    public init(_ configuration: Configuration) async throws {
        guard let systemImage = configuration.systemImage ?? DarwinSystem.imageURL else {
            throw POSIXError(.ENOENT)
        }
        try await DarwinDataVolume(url: configuration.data).prepare(systemImage: systemImage)
        await VolumeAccess.shared.begin()
        defer { VolumeAccess.shared.end() }
        prepareXcodeDependencies = configuration.prepareXcodeDependencies
        callbacks = ContainerCallbacks(configuration)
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
            data_failed: { context, code, message in
                Unmanaged<ContainerCallbacks>.fromOpaque(context!).takeUnretainedValue()
                    .fail(darwinError(code, message: message))
            },
            sign: { context, source, offset, size, signed, digest, message in
                Unmanaged<ContainerCallbacks>.fromOpaque(context!).takeUnretainedValue().signer
                    .sign(source, offset: offset, size: size, signed: signed, digest: digest, message: message)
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
            systemImage.withUnsafeFileSystemRepresentation { system in
                configuration.data.withUnsafeFileSystemRepresentation { data in
                    configuration.run.withUnsafeFileSystemRepresentation { run in
                        configuration.cache.withUnsafeFileSystemRepresentation { cache in
                            configuration.hostname.withCString { hostname in
                                var options = swipterm_darwin_options(
                                    runner_path: runner,
                                    system_path: system,
                                    data_path: data,
                                    run_path: run,
                                    cache_path: cache,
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
        }
        if code != 0 {
            container.close()
            workers?.stop()
        }
        try checkDarwin(code, message: message)
        container.open(handle!)
        let source = DispatchSource.makeMemoryPressureSource(
            eventMask: [.warning, .critical],
            queue: DispatchQueue.global(qos: .utility)
        )
        source.setEventHandler { [weak self] in
            guard let self, let event = self.state.withLock({ self.memoryPressure?.data }) else {
                return
            }
            self.handleMemoryPressure(critical: event.contains(.critical))
        }
        state.withLock { memoryPressure = source }
        source.activate()
        VolumeAccess.shared.add(self)
    }

    deinit {
        memoryPressure?.cancel()
    }

    func suspend() async throws {
        try await withContainer { handle in
            var message: UnsafeMutablePointer<CChar>?
            let code = swipterm_darwin_suspend(handle, &message)
            try checkDarwin(code, message: message)
        }
    }

    func resume() async throws {
        try await withContainer { handle in
            var message: UnsafeMutablePointer<CChar>?
            let code = swipterm_darwin_resume(handle, &message)
            try checkDarwin(code, message: message)
        }
    }

    func fail(_ error: any Error) {
        callbacks.fail(error)
    }

    public func handleMemoryPressure(critical: Bool) {
        try? container.use { handle in
            swipterm_darwin_memory_pressure(handle, critical)
        }
    }

    /// Throws when the container couldn't store all of its changes, though it is shut down nevertheless.
    public func shutdown() async throws {
        await VolumeAccess.shared.begin()
        defer { VolumeAccess.shared.end() }
        VolumeAccess.shared.remove(self)
        let source = state.withLock {
            let existing = memoryPressure
            memoryPressure = nil
            return existing
        }
        source?.cancel()
        await withCheckedContinuation { continuation in
            DispatchQueue.global().async { [container] in
                if let handle = container.close() {
                    swipterm_darwin_destroy(handle)
                }
                continuation.resume()
            }
        }
        workers?.stop()
        registeredCommands.removeAll()
        if let error = callbacks.failure {
            throw error
        }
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

    public func setPortBindings(_ ports: [(udp: Bool, guestPort: UInt16, hostPort: UInt16)]) {
        let bindings = ports.map {
            swipterm_darwin_binding(udp: $0.udp, guest_port: $0.guestPort, host_port: $0.hostPort)
        }
        try? container.use { handle in
            swipterm_darwin_set_bindings(handle, bindings, bindings.count)
        }
    }

    public func handoffTCP(devicePort: UInt16, fileDescriptor: Int32) throws {
        try container.use { handle in
            try checkDarwin(swipterm_darwin_handoff_tcp(handle, devicePort, fileDescriptor))
        }
    }

    public func addUDPRoute(
        devicePort: UInt16, guestPort: UInt16, relayAddress: String, relayPort: UInt16,
        peerAddress: String, peerPort: UInt16, localAddress: String, avoidCollision: Bool
    ) -> UInt32 {
        (try? container.use { handle in
            relayAddress.withCString { relay in
                peerAddress.withCString { peer in
                    localAddress.withCString { local in
                        swipterm_darwin_udp_route_add(
                            handle, devicePort, guestPort, relay, relayPort, peer, peerPort, local, avoidCollision
                        )
                    }
                }
            }
        }) ?? 0
    }

    public func removeUDPRoute(handle routeHandle: UInt32, release: Bool) {
        _ = try? container.use { handle in
            swipterm_darwin_udp_route_remove(handle, routeHandle, release)
        }
    }
}

/// A socket of a container that receives connections or datagrams.
public struct DarwinListener: Sendable {
    public let isUDP: Bool
    public let isV6Only: Bool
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
        isV6Only = listener.v6only
        address = withUnsafeBytes(of: listener.address) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
        port = listener.port
        devicePort = listener.device_port
        processID = listener.process
        processName = listener.name.map { String(cString: $0) }
        isSession = listener.session
    }
}

private final class ContainerCallbacks: @unchecked Sendable {
    let listenersHandler: @Sendable ([DarwinListener]) -> Void
    let signer: DarwinSigner
    private let lock = NSLock()
    private let failureHandler: @Sendable (any Error) -> Void
    private var reportedFailure: (any Error)?

    var failure: (any Error)? {
        lock.withLock { reportedFailure }
    }

    init(_ configuration: DarwinRuntime.Configuration) {
        listenersHandler = configuration.listenersHandler
        signer = configuration.signer
        failureHandler = configuration.failureHandler
    }

    func fail(_ error: any Error) {
        let isFirst = lock.withLock {
            guard reportedFailure == nil else { return false }
            reportedFailure = error
            return true
        }
        if isFirst {
            failureHandler(error)
        }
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
    if code != 0 {
        throw darwinError(code, message: message)
    }
}

func darwinError(_ code: Int32, message: UnsafePointer<CChar>?) -> POSIXError {
    let description = message.map { [NSLocalizedDescriptionKey: String(cString: $0)] } ?? [:]
    return POSIXError(POSIXErrorCode(rawValue: code)!, userInfo: description)
}
