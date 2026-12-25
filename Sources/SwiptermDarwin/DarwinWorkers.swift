import Foundation
import LibSwiptermDarwin
import SwiptermSupport

/// The app extensions that run the processes of a container.
public struct DarwinWorkers: Sendable {
    let launcher: any DarwinWorkerLauncher
    let signer: DarwinSigner?
    let jit: (any DarwinJITDebugger)?
    let idle: Int

    /// Keeps `idle` extensions ready for new processes. Without a `signer`, the kernel must accept the files of the
    /// container as they are. Without `jit`, programs cannot run code that they generate.
    public init(
        launcher: any DarwinWorkerLauncher,
        signer: DarwinSigner?,
        jit: (any DarwinJITDebugger)?,
        idle: Int = min(max(ProcessInfo.processInfo.activeProcessorCount, 6), 8)
    ) {
        self.launcher = launcher
        self.signer = signer
        self.jit = jit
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

/// Debugs the extensions whose programs generate code.
public protocol DarwinJITDebugger: Sendable {
    /// Whether `enableJIT` may succeed. Must not block.
    var isAvailable: Bool { get }

    /// Attaches to the process, writes to every page of the memory and detaches.
    func enableJIT(for process: pid_t, in memory: [Range<UInt64>]) async throws
}

/// Signs the code of containers with a development certificate. Containers may share it.
public final class DarwinSigner: @unchecked Sendable {
    private let signer: OpaquePointer
    private let cache: OpaquePointer

    /// Imports the certificate of the team and its private key, and keeps at most about `capacity` bytes of signed
    /// copies in `directory`, which no other signer may use at the same time.
    public init(
        pkcs12: Data, password: String, teamIdentifier: String, directory: URL, capacity: UInt64
    ) throws {
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        var signer: OpaquePointer?
        var message: UnsafeMutablePointer<CChar>?
        try checkDarwin(pkcs12.withUnsafeBytes {
            darwin_signer_import($0.baseAddress, $0.count, password, teamIdentifier, &signer, &message)
        }, message: message)
        var cache: OpaquePointer?
        let code = darwin_signed_cache_create(directory.path, capacity, signer, &cache, &message)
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
        darwin_signer_free(signer)
    }

    fileprivate func sign(
        _ source: Int32,
        offset: off_t,
        size: Int,
        signed: UnsafeMutablePointer<Int32>?,
        digest: UnsafeMutablePointer<UInt8>?,
        message: UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>?
    ) -> Int32 {
        darwin_signed_cache_open(cache, source, offset, size, signed, digest, message)
    }
}

private extension DarwinJITDebugger {
    func enableJIT(
        for process: pid_t, in memory: [Range<UInt64>], message: UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>?
    ) -> Int32 {
        nonisolated(unsafe) var failure: (any Error)?
        let finished = DispatchSemaphore(value: 0)
        Task {
            do {
                try await enableJIT(for: process, in: memory)
            } catch {
                failure = error
            }
            finished.signal()
        }
        finished.wait()
        guard let failure else {
            return 0
        }
        message?.pointee = strdup(failure.localizedDescription)
        return EPERM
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
                _ = pool.lock.withLock { pool.workers.removeValue(forKey: id) }
            },
            process_exited: { context, id, status in
                WorkerPool.from(context).termination(of: id).exit(ProcessTermination(status: status))
            },
            terminal_changed: { context, id, _ in
                let pool = WorkerPool.from(context)
                pool.lock.withLock { pool.terminals[id]?.value }?.changed()
            },
            sign: self.options.signer == nil ? nil : { context, source, offset, size, signed, digest, message in
                WorkerPool.from(context).options.signer!
                    .sign(source, offset: offset, size: size, signed: signed, digest: digest, message: message)
            },
            jit_available: self.options.jit == nil ? nil : { context in
                WorkerPool.from(context).options.jit!.isAvailable
            },
            enable_jit: self.options.jit == nil ? nil : { context, process, memory, count, message in
                let memory = UnsafeBufferPointer(start: memory, count: count).map { $0.min_address ..< $0.max_address }
                return WorkerPool.from(context).options.jit!.enableJIT(for: process, in: memory, message: message)
            },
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
