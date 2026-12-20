import Foundation
import LibSwipterm

public struct USBDevice: Hashable, Identifiable, Sendable {
    public enum Source: Hashable, Sendable {
        case local
        case server(String)

        public var address: String? {
            if case let .server(address) = self {
                return address
            }
            return nil
        }
    }

    public struct ID: Hashable, Sendable {
        public let source: Source
        public let busID: String
    }

    public let source: Source
    public let busID: String
    public let vendorID: UInt16
    public let productID: UInt16
    public let serial: String?
    public let name: String?
    public let isBusy: Bool

    public var id: ID {
        ID(source: source, busID: busID)
    }
}

public struct USBServer: Equatable, Sendable {
    public let address: String
    public let isConnected: Bool
    public let failure: String?
}

public enum USBError: LocalizedError, Sendable {
    case deviceInUse
    case localNetworkDenied
    case missingDrivers([String])
    case failed(String)

    public var errorDescription: String? {
        switch self {
        case .deviceInUse: "device is in use"
        case .localNetworkDenied: "local network access denied"
        case let .missingDrivers(drivers): "kernel is missing drivers: \(drivers.joined(separator: ", "))"
        case let .failed(message): message
        }
    }

    fileprivate init(_ failure: LibswiptermUSBFailure) {
        self = if failure.deviceInUse {
            .deviceInUse
        } else if failure.localNetworkDenied {
            .localNetworkDenied
        } else {
            .failed(failure.message)
        }
    }
}

public struct USBConnection: Sendable {
    let fileDescriptor: Int32
    let devid: UInt32
    let speed: UInt32
}

public final class USBHost: @unchecked Sendable {
    public static let defaultPort = UInt16(LibswiptermUSBDefaultPort)

    private let usb = LibswiptermNewUSB()!

    public init() {}

    deinit {
        usb.close()
    }

    public var status: (devices: [USBDevice], servers: [USBServer]) {
        let status = usb.status()!
        let devices = (0 ..< status.deviceCount()).map { index in
            let device = status.device(index)!
            return USBDevice(
                source: device.source.isEmpty ? .local : .server(device.source),
                busID: device.busID,
                vendorID: UInt16(device.vendorID),
                productID: UInt16(device.productID),
                serial: device.serial.isEmpty ? nil : device.serial,
                name: device.product.isEmpty ? nil : device.product,
                isBusy: device.busy
            )
        }
        let servers = (0 ..< status.serverCount()).map { index in
            let server = status.server(index)!
            return USBServer(address: server.address, isConnected: server.connected, failure: server.error.isEmpty ? nil : server.error)
        }
        return (devices, servers)
    }

    public func observe(_ handler: @escaping @Sendable () -> Void) {
        usb.setHandler(USBStatusHandler(handler: handler))
    }

    public func setLocalSocket(_ path: String) {
        try! usb.setLocalSocket(path)
    }

    #if os(iOS)
        public static func runHelper(listenerFD: Int32, commandFD: Int32) throws {
            var error: NSError?
            LibswiptermRunUSBHelper(listenerFD, commandFD, &error)
            if let error {
                throw USBError.failed(error.localizedDescription)
            }
        }
    #endif

    public static func normalizedAddress(_ address: String, port: UInt16? = nil) throws -> String {
        var error: NSError?
        let normalized = LibswiptermNormalizeUSBHostPort(address.trimmingCharacters(in: .whitespacesAndNewlines), Int32(port ?? 0), &error)
        if let error {
            throw USBError.failed(error.localizedDescription)
        }
        return normalized
    }

    public func probe(_ address: String) async throws {
        try await blocking {
            if let failure = LibswiptermProbeUSBServer(address) {
                throw USBError(failure)
            }
        }
    }

    public func addServer(_ address: String) {
        try! usb.addServer(address)
    }

    public func removeServer(_ address: String) {
        usb.removeServer(address)
    }

    public func reconnectServer(_ address: String) {
        try! usb.reconnectServer(address)
    }

    public func open(_ device: USBDevice) async throws -> USBConnection {
        let usb = UnsafeSendable(value: usb)
        return try await blocking {
            let connection = usb.value.open(device.source.address ?? "", busID: device.busID)!
            if let failure = connection.failure {
                throw USBError(failure)
            }
            return USBConnection(
                fileDescriptor: connection.fd,
                devid: UInt32(bitPattern: connection.deviceID),
                speed: UInt32(connection.speed)
            )
        }
    }
}

private final class USBStatusHandler: NSObject, LibswiptermUSBHandlerProtocol, Sendable {
    private let handler: @Sendable () -> Void

    init(handler: @escaping @Sendable () -> Void) {
        self.handler = handler
    }

    func statusChanged() {
        handler()
    }
}

public extension LinuxRuntime {
    func attach(
        _ connection: USBConnection,
        disconnectHandler: @escaping @Sendable () -> Void
    ) async throws -> LinuxUSBDevice {
        do {
            return try await attachUSBDevice(
                fileDescriptor: connection.fileDescriptor,
                devid: connection.devid,
                speed: connection.speed,
                disconnectHandler: disconnectHandler
            )
        } catch let error as LinuxUSBDevice.MissingDriversError {
            throw USBError.missingDrivers(error.drivers)
        }
    }
}
