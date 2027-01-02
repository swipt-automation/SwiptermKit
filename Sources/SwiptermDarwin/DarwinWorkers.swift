import Foundation
import LibSwiptermDarwin
import Security
import SwiptermSupport

/// The app extensions that run the processes of a container.
public struct DarwinWorkers: Sendable {
    let launcher: any DarwinWorkerLauncher
    let jit: (any DarwinJITDebugger)?
    let jitHistory: URL?
    let idle: Int

    /// Keeps `idle` extensions ready for new processes. Without `jit`, programs cannot run code that they generate.
    /// Containers may share `jitHistory`, a file that remembers which programs do.
    public init(
        launcher: any DarwinWorkerLauncher,
        jit: (any DarwinJITDebugger)?,
        jitHistory: URL? = nil,
        idle: Int = min(max(ProcessInfo.processInfo.activeProcessorCount, 6), 8)
    ) {
        self.launcher = launcher
        self.jit = jit
        self.jitHistory = jitHistory
        self.idle = idle
    }
}

public protocol DarwinWorkerLauncher: Sendable {
    /// Starts an extension that calls `darwin_worker_run` with `bootstrap`, a send right that the callee owns. Must not
    /// wait for the extension. `ended` reports that it could not be started or that its process ended.
    func launch(bootstrap: mach_port_t, ended: @escaping @Sendable () -> Void) -> any DarwinWorker
}

/// An extension, which the runtime releases once it ended.
public protocol DarwinWorker: Sendable {
    /// Ends the process of the extension, even when it is still starting.
    func kill()
}

public enum DarwinDebugReason: Sendable {
    /// No program waits for it yet, so an attempt must neither ask nor tell the person anything.
    case ahead
    case required
}

/// Debugs the extensions whose programs generate code.
public protocol DarwinJITDebugger: Sendable {
    /// Whether `serveJIT` may succeed. Must not block.
    var isAvailable: Bool { get }

    /// Serves the JIT requests of `process` as its debugger, and returns once it no longer is. Throws after `attached`
    /// when the debugger was lost. The task is canceled when the process ends.
    func serveJIT(
        for process: pid_t, reason: DarwinDebugReason, attached: @escaping @Sendable () -> Void
    ) async throws

    /// Touches every page in `ranges` of `process` once via a debugger and detaches immediately.
    func preparePages(in process: pid_t, ranges: [Range<UInt64>]) async throws
}

public extension DarwinJITDebugger {
    func preparePages(in process: pid_t, ranges: [Range<UInt64>]) async throws {
        throw POSIXError(.ENOTSUP)
    }
}

/// Signs the code of containers. Containers may share it.
public final class DarwinSigner: @unchecked Sendable {
    private let signer: OpaquePointer?
    private let cache: OpaquePointer

    /// Signs copies ad-hoc, keeping at most about `capacity` bytes in `directory`, which no other signer may use at the
    /// same time.
    public init(identifier: String, directory: URL, capacity: UInt64) throws {
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        var cache: OpaquePointer?
        var message: UnsafeMutablePointer<CChar>?
        let code = darwin_signed_cache_create(directory.path, capacity, nil, identifier, &cache, &message)
        guard let cache else {
            try checkDarwin(code, message: message)
            throw POSIXError(.EIO)
        }
        signer = nil
        self.cache = cache
    }

    public convenience init(
        identity: SecIdentity, certificateChain: [SecCertificate] = [], identifier: String, directory: URL,
        capacity: UInt64
    ) throws {
        try self.init(identifier: identifier, directory: directory, capacity: capacity) { signer, message in
            darwin_signer_create(identity, certificateChain as CFArray, &signer, &message)
        }
    }

    /// Imports the certificate of the team and its private key, and keeps at most about `capacity` bytes of signed
    /// copies in `directory`, which no other signer may use at the same time.
    public convenience init(
        pkcs12: Data, password: String, teamIdentifier: String, identifier: String, directory: URL, capacity: UInt64
    ) throws {
        try self.init(identifier: identifier, directory: directory, capacity: capacity) { signer, message in
            pkcs12.withUnsafeBytes {
                darwin_signer_import($0.baseAddress, $0.count, password, teamIdentifier, &signer, &message)
            }
        }
    }

    private init(
        identifier: String, directory: URL, capacity: UInt64,
        create: (inout OpaquePointer?, inout UnsafeMutablePointer<CChar>?) -> Int32
    ) throws {
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        var signer: OpaquePointer?
        var message: UnsafeMutablePointer<CChar>?
        try checkDarwin(create(&signer, &message), message: message)
        var cache: OpaquePointer?
        let code = darwin_signed_cache_create(directory.path, capacity, signer, identifier, &cache, &message)
        guard let signer, let cache else {
            darwin_signer_free(signer)
            try checkDarwin(code, message: message)
            throw POSIXError(.EIO)
        }
        self.signer = signer
        self.cache = cache
    }

    deinit {
        darwin_signed_cache_destroy(cache)
        if let signer {
            darwin_signer_free(signer)
        }
    }

    public func validate() throws {
        var message: UnsafeMutablePointer<CChar>?
        try checkDarwin(darwin_signed_cache_validate(cache, &message), message: message)
    }

    func sign(
        _ source: UnsafePointer<darwin_code_source>?,
        offset: off_t,
        size: Int,
        signed: UnsafeMutablePointer<Int32>?,
        digest: UnsafeMutablePointer<UInt8>?,
        message: UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>?
    ) -> Int32 {
        darwin_signed_cache_open(cache, source, offset, size, signed, digest, message)
    }
}

/// What the container's callbacks need.
final class WorkerPool: @unchecked Sendable {
    private struct WeakTerminal {
        weak var value: DarwinTerminal?
    }

    private let options: DarwinWorkers
    private let container: ContainerHandle
    private let lock = NSLock()
    private var workers: [UInt64: any DarwinWorker] = [:]
    private var debuggers: [UInt64: Task<Void, Never>] = [:]
    private var processes: [pid_t: TerminationState] = [:]
    private var terminals: [UInt32: WeakTerminal] = [:]
    private var memoryPressure: (any DispatchSourceMemoryPressure)?

    init(_ options: DarwinWorkers, container: ContainerHandle) {
        self.options = options
        self.container = container
    }

    /// The callbacks keep the pool alive until `stop`.
    func create(
        _ options: UnsafePointer<swipterm_darwin_options>,
        _ handle: UnsafeMutablePointer<OpaquePointer?>,
        _ message: UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>
    ) -> Int32 {
        let history = self.options.jitHistory.map { strdup($0.path) }
        defer { free(history ?? nil) }
        var callbacks = swipterm_darwin_workers(
            idle_workers: self.options.idle,
            worker_launch: { context, id, bootstrap in
                WorkerPool.from(context).launch(id, bootstrap: bootstrap)
            },
            worker_kill: { context, id in
                let pool = WorkerPool.from(context)
                pool.lock.withLock { pool.workers[id] }?.kill()
            },
            worker_ended: { context, id in
                let pool = WorkerPool.from(context)
                let debugger = pool.lock.withLock {
                    pool.workers.removeValue(forKey: id)
                    return pool.debuggers.removeValue(forKey: id)
                }
                debugger?.cancel()
            },
            process_exited: { context, id, status in
                WorkerPool.from(context).termination(of: id).exit(ProcessTermination(status: status))
            },
            terminal_changed: { context, id, _ in
                let pool = WorkerPool.from(context)
                pool.lock.withLock { pool.terminals[id]?.value }?.changed()
            },
            jit_available: self.options.jit == nil ? nil : { context in
                WorkerPool.from(context).options.jit!.isAvailable
            },
            worker_debug: self.options.jit == nil ? nil : { context, id, process, reason in
                let debugReason: DarwinDebugReason = reason == SWIPTERM_DARWIN_DEBUG_REQUIRED ? .required : .ahead
                WorkerPool.from(context).debug(id, process: process, reason: debugReason)
            },
            worker_prepare_pages: self.options.jit == nil ? nil : { context, id, process, pages, count in
                let ranges: [Range<UInt64>] = if let pages, count > 0 {
                    UnsafeBufferPointer(start: pages, count: count).map { $0..<($0 + 0x4000) }
                } else {
                    []
                }
                WorkerPool.from(context).preparePages(id, process: process, ranges: ranges)
            },
            jit_history: history.map { UnsafePointer($0!) },
            context: Unmanaged.passRetained(self).toOpaque()
        )
        let code = swipterm_darwin_create_with_workers(options, &callbacks, handle, message)
        if code == 0 {
            let source = DispatchSource.makeMemoryPressureSource(
                eventMask: [.warning, .critical],
                queue: DispatchQueue.global(qos: .utility)
            )
            source.setEventHandler { [weak self] in
                guard let self, let event = self.lock.withLock({ self.memoryPressure?.data }) else {
                    return
                }
                let keep: Int
                if event.contains(.critical) {
                    keep = 0
                } else if event.contains(.warning) {
                    keep = min(self.options.idle / 2, 2)
                } else {
                    return
                }
                try? self.container.use {
                    swipterm_darwin_trim_idle_workers($0, keep)
                }
            }
            lock.withLock { memoryPressure = source }
            source.activate()
        }
        return code
    }

    /// Releases what still waits for the container, which must have been destroyed.
    func stop() {
        let (terminals, memoryPressure) = lock.withLock {
            workers.removeAll()
            for debugger in debuggers.values {
                debugger.cancel()
            }
            debuggers.removeAll()
            let source = self.memoryPressure
            self.memoryPressure = nil
            return (self.terminals.values.compactMap(\.value), source)
        }
        memoryPressure?.cancel()
        for terminal in terminals {
            terminal.changed()
        }
        Unmanaged.passUnretained(self).release()
    }

    deinit {
        memoryPressure?.cancel()
    }

    private static func from(_ context: UnsafeMutableRawPointer?) -> WorkerPool {
        Unmanaged.fromOpaque(context!).takeUnretainedValue()
    }

    private func launch(_ id: UInt64, bootstrap: mach_port_t) {
        let worker = options.launcher.launch(bootstrap: bootstrap) { [container] in
            try? container.use { swipterm_darwin_worker_ended($0, id, nil) }
        }
        lock.withLock { workers[id] = worker }
    }

    private func debug(_ id: UInt64, process: pid_t, reason: DarwinDebugReason) {
        let debugger = options.jit!
        let task = Task { [container] in
            var message: String?
            do {
                try await debugger.serveJIT(for: process, reason: reason) {
                    try? container.use { swipterm_darwin_worker_debugged($0, id, true, nil) }
                }
            } catch {
                message = error.localizedDescription
            }
            try? container.use { swipterm_darwin_worker_debugged($0, id, false, message) }
        }
        lock.withLock { debuggers[id] = task }
    }

    private func preparePages(_ id: UInt64, process: pid_t, ranges: [Range<UInt64>]) {
        let debugger = options.jit!
        let task = Task { [container] in
            var code: Int32 = 0
            var message: String?
            do {
                try await debugger.preparePages(in: process, ranges: ranges)
            } catch let error as POSIXError {
                code = error.code.rawValue
                message = error.localizedDescription
            } catch {
                code = EIO
                message = error.localizedDescription
            }
            try? container.use { swipterm_darwin_worker_pages_prepared($0, id, code, message) }
        }
        lock.withLock { debuggers[id] = task }
    }

    /// The process may exit before the one that started it asks for this, so whoever comes second takes the state.
    private func termination(of id: pid_t) -> TerminationState {
        lock.withLock {
            if let state = processes.removeValue(forKey: id) {
                return state
            }
            let state = TerminationState()
            processes[id] = state
            return state
        }
    }

    func process(_ id: pid_t) -> DarwinProcess {
        let state = termination(of: id)
        return DarwinProcess(id: id, state: state) { [container] signal in
            // The identifier may belong to another process afterwards.
            if state.hasExited { return ESRCH }
            return (try? container.use { swipterm_darwin_kill($0, id, signal) }) ?? ESRCH
        }
    }

    func openTerminal(size: TerminalSize) throws -> (terminal: DarwinTerminal, slave: Int32) {
        var id: UInt32 = 0
        var slave: Int32 = -1
        try container.use {
            try checkDarwin(swipterm_darwin_terminal_create($0, size.columns, size.rows, &id, &slave))
        }
        let terminal = DarwinTerminal(id: id, container: container) { [weak self] id in
            self?.removeTerminal(id)
        }
        lock.withLock { terminals[id] = WeakTerminal(value: terminal) }
        return (terminal, slave)
    }

    private func removeTerminal(_ id: UInt32) {
        _ = lock.withLock { terminals.removeValue(forKey: id) }
    }
}
