import Dispatch

// The Swift side of libdispatch for guests (darwin_dispatch.c): the main executors of processes, and the entries of the
// Dispatch overlay that guests call to submit blocks, which the overlay would hand to libdispatch as they are.

@_silgen_name("darwin_main_executor_enqueue")
private func mainExecutorEnqueue(_ runner: UnsafeMutableRawPointer, _ job: UnownedJob)

@_silgen_name("darwin_main_executor_isolated")
private func mainExecutorIsolated(_ runner: UnsafeMutableRawPointer) -> Bool

@_silgen_name("darwin_dispatch_wrap")
private func wrap(_ block: @escaping @convention(block) () -> Void) -> @convention(block) () -> Void

@_silgen_name("darwin_dispatch_wrap_handler")
private func wrapHandler(_ block: @escaping @convention(block) () -> Void) -> @convention(block) () -> Void

@_silgen_name("darwin_dispatch_perform")
private func performItem(_ block: @convention(block) () -> Void)

@_silgen_name("darwin_dispatch_is_root")
private func isRoot(_ queue: DispatchQueue) -> Bool

@_silgen_name("darwin_dispatch_current_main_queue")
private func currentMainQueue() -> UnsafeMutableRawPointer?

@_silgen_name("shim_dispatch_assert_queue")
private func assertQueue(_ queue: DispatchQueue)

@_silgen_name("shim_dispatch_assert_queue_barrier")
private func assertQueueBarrier(_ queue: DispatchQueue)

@_silgen_name("shim_dispatch_assert_queue_not")
private func assertQueueNot(_ queue: DispatchQueue)

// Runs its jobs on the main queue of the process, as the main thread of the process.
private final class MainExecutor: SerialExecutor, @unchecked Sendable {
    let runner: UnsafeMutableRawPointer

    init(runner: UnsafeMutableRawPointer) {
        self.runner = runner
    }

    func enqueue(_ job: UnownedJob) {
        mainExecutorEnqueue(runner, job)
    }

    func asUnownedSerialExecutor() -> UnownedSerialExecutor {
        UnownedSerialExecutor(ordinary: self)
    }

    func checkIsolated() {
        precondition(mainExecutorIsolated(runner), "Incorrect actor executor assumption; expected the main actor executor")
    }
}

@_cdecl("darwin_main_executor_create")
func mainExecutorCreate(_ runner: UnsafeMutableRawPointer, _ reference: UnsafeMutablePointer<UInt>) -> UnsafeMutableRawPointer {
    let executor = MainExecutor(runner: runner)
    let unowned = unsafeBitCast(executor.asUnownedSerialExecutor(), to: (UInt, UInt).self)
    reference[0] = unowned.0
    reference[1] = unowned.1
    return Unmanaged.passRetained(executor).toOpaque()
}

@_cdecl("darwin_main_executor_release")
func mainExecutorRelease(_ executor: UnsafeMutableRawPointer) {
    Unmanaged<MainExecutor>.fromOpaque(executor).release()
}

// Runs `work` as the current work item would, which throws as `work` does.
private func performing<T>(_ work: () throws -> T) throws -> T {
    var outcome: Result<T, any Error>?
    performItem {
        outcome = Result { try work() }
    }
    guard let outcome else {
        return try work()
    }
    return try outcome.get()
}

// The overrides take the places of overlay entries of the same signatures, as their symbols; rethrowing entries throw
// in the same way.

extension DispatchQueue {
    // DispatchQueue.main: the main queue of the calling process, which the host interfaces guests hand it to submit to.
    public class var darwinMain: DispatchQueue {
        guard let queue = currentMainQueue() else {
            return .main
        }
        return Unmanaged<DispatchQueue>.fromOpaque(queue).takeUnretainedValue()
    }

    private func flags(_ flags: DispatchWorkItemFlags) -> DispatchWorkItemFlags {
        isRoot(self) ? flags.subtracting(.barrier) : flags
    }

    @_silgen_name("darwin_overlay_async")
    func darwinAsync(group: DispatchGroup?, qos: DispatchQoS, flags: DispatchWorkItemFlags, execute work: @escaping @convention(block) () -> Void) {
        async(group: group, qos: qos, flags: self.flags(flags), execute: wrap(work))
    }

    @_silgen_name("darwin_overlay_async_unsafe")
    func darwinAsyncUnsafe(group: DispatchGroup?, qos: DispatchQoS, flags: DispatchWorkItemFlags, execute work: @escaping @convention(block) () -> Void) {
        async(group: group, qos: qos, flags: self.flags(flags), execute: wrap(work))
    }

    @_silgen_name("darwin_overlay_async_after")
    func darwinAsyncAfter(deadline: DispatchTime, qos: DispatchQoS, flags: DispatchWorkItemFlags, execute work: @escaping @convention(block) () -> Void) {
        asyncAfter(deadline: deadline, qos: qos, flags: self.flags(flags), execute: wrap(work))
    }

    @_silgen_name("darwin_overlay_async_after_unsafe")
    func darwinAsyncAfterUnsafe(deadline: DispatchTime, qos: DispatchQoS, flags: DispatchWorkItemFlags, execute work: @escaping @convention(block) () -> Void) {
        asyncAfter(deadline: deadline, qos: qos, flags: self.flags(flags), execute: wrap(work))
    }

    @_silgen_name("darwin_overlay_async_after_wall")
    func darwinAsyncAfter(wallDeadline: DispatchWallTime, qos: DispatchQoS, flags: DispatchWorkItemFlags, execute work: @escaping @convention(block) () -> Void) {
        asyncAfter(wallDeadline: wallDeadline, qos: qos, flags: self.flags(flags), execute: wrap(work))
    }

    @_silgen_name("darwin_overlay_async_after_wall_unsafe")
    func darwinAsyncAfterUnsafe(wallDeadline: DispatchWallTime, qos: DispatchQoS, flags: DispatchWorkItemFlags, execute work: @escaping @convention(block) () -> Void) {
        asyncAfter(wallDeadline: wallDeadline, qos: qos, flags: self.flags(flags), execute: wrap(work))
    }

    @_silgen_name("darwin_overlay_async_item")
    func darwinAsync(execute workItem: DispatchWorkItem) {
        async(execute: wrap { workItem.perform() })
    }

    @_silgen_name("darwin_overlay_async_group_item")
    func darwinAsync(group: DispatchGroup, execute workItem: DispatchWorkItem) {
        async(group: group, execute: wrap { workItem.perform() })
    }

    @_silgen_name("darwin_overlay_async_after_item")
    func darwinAsyncAfter(deadline: DispatchTime, execute workItem: DispatchWorkItem) {
        asyncAfter(deadline: deadline, execute: wrap { workItem.perform() })
    }

    @_silgen_name("darwin_overlay_async_after_wall_item")
    func darwinAsyncAfter(wallDeadline: DispatchWallTime, execute workItem: DispatchWorkItem) {
        asyncAfter(wallDeadline: wallDeadline, execute: wrap { workItem.perform() })
    }

    @_silgen_name("darwin_overlay_sync_item")
    func darwinSync(execute workItem: DispatchWorkItem) {
        sync { performItem { workItem.perform() } }
    }

    @_silgen_name("darwin_overlay_async_and_wait_item")
    func darwinAsyncAndWait(execute workItem: DispatchWorkItem) {
        asyncAndWait { performItem { workItem.perform() } }
    }

    @_silgen_name("darwin_overlay_sync")
    func darwinSync<T>(execute work: () throws -> T) throws -> T {
        try sync { try performing(work) }
    }

    @_silgen_name("darwin_overlay_sync_flags")
    func darwinSync<T>(flags: DispatchWorkItemFlags, execute work: () throws -> T) throws -> T {
        try sync(flags: self.flags(flags)) { try performing(work) }
    }

    @_silgen_name("darwin_overlay_async_and_wait")
    func darwinAsyncAndWait<T>(execute work: () throws -> T) throws -> T {
        try asyncAndWait { try performing(work) }
    }

    @_silgen_name("darwin_overlay_async_and_wait_flags")
    func darwinAsyncAndWait<T>(flags: DispatchWorkItemFlags, execute work: () throws -> T) throws -> T {
        try asyncAndWait(flags: self.flags(flags)) { try performing(work) }
    }
}

extension DispatchGroup {
    @_silgen_name("darwin_overlay_group_notify")
    func darwinNotify(qos: DispatchQoS, flags: DispatchWorkItemFlags, queue: DispatchQueue, execute work: @escaping @convention(block) () -> Void) {
        notify(qos: qos, flags: flags, queue: queue, execute: wrap(work))
    }

    @_silgen_name("darwin_overlay_group_notify_item")
    func darwinNotify(queue: DispatchQueue, work: DispatchWorkItem) {
        notify(queue: queue, execute: wrap { work.perform() })
    }
}

extension DispatchSourceProtocol {
    @_silgen_name("darwin_overlay_source_event")
    func darwinSetEventHandler(qos: DispatchQoS, flags: DispatchWorkItemFlags, handler: DispatchSourceHandler?) {
        setEventHandler(qos: qos, flags: flags, handler: handler.map { wrapHandler($0) })
    }

    @_silgen_name("darwin_overlay_source_event_item")
    func darwinSetEventHandler(handler: DispatchWorkItem) {
        setEventHandler(handler: wrapHandler { handler.perform() })
    }

    @_silgen_name("darwin_overlay_source_cancel")
    func darwinSetCancelHandler(qos: DispatchQoS, flags: DispatchWorkItemFlags, handler: DispatchSourceHandler?) {
        setCancelHandler(qos: qos, flags: flags, handler: handler.map { wrapHandler($0) })
    }

    @_silgen_name("darwin_overlay_source_cancel_item")
    func darwinSetCancelHandler(handler: DispatchWorkItem) {
        setCancelHandler(handler: wrapHandler { handler.perform() })
    }

    @_silgen_name("darwin_overlay_source_registration")
    func darwinSetRegistrationHandler(qos: DispatchQoS, flags: DispatchWorkItemFlags, handler: DispatchSourceHandler?) {
        setRegistrationHandler(qos: qos, flags: flags, handler: handler.map { wrapHandler($0) })
    }

    @_silgen_name("darwin_overlay_source_registration_item")
    func darwinSetRegistrationHandler(handler: DispatchWorkItem) {
        setRegistrationHandler(handler: wrapHandler { handler.perform() })
    }
}

// dispatchPrecondition tests queues as the runtime sees them: the main thread of a process runs on its main queue.
@_silgen_name("darwin_overlay_precondition_test")
func darwinPreconditionTest(_ condition: DispatchPredicate) -> Bool {
    switch condition {
    case let .onQueue(queue):
        assertQueue(queue)
    case let .onQueueAsBarrier(queue):
        assertQueueBarrier(queue)
    case let .notOnQueue(queue):
        assertQueueNot(queue)
    @unknown default:
        break
    }
    return true
}

@_silgen_name("darwin_overlay_precondition")
func darwinPrecondition(condition: @autoclosure () -> DispatchPredicate) {
    _ = darwinPreconditionTest(condition())
}
