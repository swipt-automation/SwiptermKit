import Foundation
import LibSwiptermDarwin
import SwiptermSupport

public final class DarwinUSBDevice: Sendable {
    private let runtime: DarwinRuntime
    private let attachment: USBAttachment
    private let id: UInt32

    fileprivate init(runtime: DarwinRuntime, attachment: USBAttachment, id: UInt32) {
        self.runtime = runtime
        self.attachment = attachment
        self.id = id
    }

    public func detach() async throws {
        let id = id
        try await attachment.detach {
            try await runtime.withContainer { container in
                let code = swipterm_darwin_usb_detach(container, id)
                if code != ENOENT {
                    try checkDarwin(code)
                }
            }
        }
    }
}

public extension DarwinRuntime {
    /// Attaches the device of a USB/IP connection that finished its import handshake, and takes ownership of
    /// `fileDescriptor`. Calls `disconnectHandler` when the device is gone without ``DarwinUSBDevice/detach()``.
    func attachUSBDevice(
        fileDescriptor: Int32,
        deviceID: UInt32,
        speed: UInt32,
        disconnectHandler: @escaping @Sendable () -> Void
    ) async throws -> DarwinUSBDevice {
        let attachment = USBAttachment(disconnectHandler: disconnectHandler)
        let id = try await blocking { [container] in
            let context = Unmanaged.passRetained(attachment)
            var isTaken = false
            do {
                return try container.use { container in
                    var id: UInt32 = 0
                    isTaken = true
                    try checkDarwin(
                        swipterm_darwin_usb_attach(container, fileDescriptor, deviceID, speed, context.toOpaque(), &id)
                    )
                    return id
                }
            } catch {
                context.release()
                if !isTaken {
                    close(fileDescriptor)
                }
                throw error
            }
        }
        return DarwinUSBDevice(runtime: self, attachment: attachment, id: id)
    }
}
