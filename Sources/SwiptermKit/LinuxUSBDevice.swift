import CSwiptermKit
import Foundation
import SwiptermSupport

public final class LinuxUSBDevice: Sendable {
    public struct MissingDriversError: LocalizedError, Sendable {
        public let drivers: [String]

        public var errorDescription: String? {
            "The kernel is missing USB drivers: \(drivers.joined(separator: ", "))."
        }
    }

    private let runtime: LinuxRuntime
    private let attachment: USBAttachment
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
        let attachment = USBAttachment(disconnectHandler: disconnectHandler)
        let context = UnsafeSendable(value: Unmanaged.passRetained(attachment))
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
        self.attachment = attachment
    }

    public func detach() async throws {
        let id = id
        try await attachment.detach {
            try await runtime.withActiveHandleBlocking { runtimeHandle in
                let code = swipterm_usb_detach(runtimeHandle, id)
                if code != -LinuxError.ENOENT.rawValue {
                    try check(code)
                }
            }
        }
    }
}
