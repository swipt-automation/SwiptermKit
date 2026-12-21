import CSwiptermKit
import Foundation

public final class LinuxUSBDevice: Sendable {
    public struct MissingDriversError: LocalizedError, Sendable {
        public let drivers: [String]

        public var errorDescription: String? {
            "The kernel is missing USB drivers: \(drivers.joined(separator: ", "))."
        }
    }

    final class Connection: @unchecked Sendable {
        private enum State {
            case attached, detaching, released
        }

        private let lock = NSLock()
        private var state = State.attached
        private let disconnectHandler: @Sendable () -> Void

        init(disconnectHandler: @escaping @Sendable () -> Void) {
            self.disconnectHandler = disconnectHandler
        }

        func beginDetach() throws -> Bool {
            try lock.withLock {
                guard state != .released else { return false }
                guard state == .attached else { throw LinuxError.EBUSY }
                state = .detaching
                return true
            }
        }

        func endDetach(success: Bool) {
            lock.withLock {
                if success {
                    state = .released
                } else if state == .released {
                    DispatchQueue.global().async(execute: disconnectHandler)
                } else {
                    state = .attached
                }
            }
        }

        func released() {
            lock.withLock {
                if state == .attached {
                    DispatchQueue.global().async(execute: disconnectHandler)
                }
                state = .released
            }
        }
    }

    private let runtime: LinuxRuntime
    private let connection: Connection
    private let id: UInt32

    init(
        runtime: LinuxRuntime,
        fileDescriptor: Int32,
        devid: UInt32,
        speed: UInt32,
        disconnectHandler: @escaping @Sendable () -> Void
    ) async throws {
        do {
            try runtime.beginOperation()
        } catch {
            close(fileDescriptor)
            throw error
        }
        defer { runtime.endOperation() }
        let runtimeHandle = UnsafeSendable(value: runtime.handle)
        let connection = Connection(disconnectHandler: disconnectHandler)
        let context = UnsafeSendable(value: Unmanaged.passRetained(connection))
        id = try await blocking {
            var id: UInt32 = 0
            var drivers: UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>?
            var driverCount = 0
            let code = swipterm_usb_attach(
                runtimeHandle.value, fileDescriptor, devid, speed, context.value.toOpaque(), &id, &drivers, &driverCount
            )
            if code != 0 {
                context.value.release()
            }
            if let drivers {
                defer { swipterm_free_strings(drivers, driverCount) }
                throw MissingDriversError(drivers: (0 ..< driverCount).compactMap { drivers[$0].map { String(cString: $0) } })
            }
            try check(code)
            return id
        }
        self.runtime = runtime
        self.connection = connection
    }

    public func detach() async throws {
        let id = id
        guard try connection.beginDetach() else { return }
        do {
            try await runtime.withActiveHandleBlocking { runtimeHandle in
                let code = swipterm_usb_detach(runtimeHandle, id)
                if code != -LinuxError.ENOENT.rawValue {
                    try check(code)
                }
            }
            connection.endDetach(success: true)
        } catch {
            connection.endDetach(success: false)
            throw error
        }
    }
}
