import Foundation

/// Whether a device that is attached to a guest is still there, and who needs to know when it is not.
package final class USBAttachment: @unchecked Sendable {
    private enum State {
        case attached, detaching, released
    }

    private let lock = NSLock()
    private var state = State.attached
    private let disconnectHandler: @Sendable () -> Void

    package init(disconnectHandler: @escaping @Sendable () -> Void) {
        self.disconnectHandler = disconnectHandler
    }

    /// Calls `body` to detach the device, unless it is gone.
    package func detach(_ body: () async throws -> Void) async throws {
        let isAttached = try lock.withLock {
            guard state != .released else { return false }
            guard state == .attached else { throw POSIXError(.EBUSY) }
            state = .detaching
            return true
        }
        guard isAttached else { return }
        do {
            try await body()
        } catch {
            lock.withLock {
                if state == .released {
                    DispatchQueue.global().async(execute: disconnectHandler)
                } else {
                    state = .attached
                }
            }
            throw error
        }
        lock.withLock { state = .released }
    }

    package func released() {
        lock.withLock {
            if state == .attached {
                DispatchQueue.global().async(execute: disconnectHandler)
            }
            state = .released
        }
    }
}
