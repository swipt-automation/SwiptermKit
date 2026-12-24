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

    fileprivate init(_ failure: USBFailure) {
        self = if failure.deviceInUse {
            .deviceInUse
        } else if failure.localNetworkDenied {
            .localNetworkDenied
        } else {
            .failed(failure.message)
        }
    }
}

/// An imported USB/IP device. Whoever attaches it to a container owns `fileDescriptor`.
public struct USBConnection: Sendable {
    public let fileDescriptor: Int32
    public let deviceID: UInt32
    public let speed: UInt32
}

public final class USBHost: @unchecked Sendable {
    public static let defaultPort = USBDefaultPort

    private let usb = newUSB()!

    public init() {}

    deinit {
        usb.close()
    }

    public var status: (devices: [USBDevice], servers: [USBServer]) {
        let status = usb.status()
        let devices = status.devices.map { device in
            USBDevice(
                source: device.source.isEmpty ? .local : .server(device.source),
                busID: device.busID,
                vendorID: device.vendorID,
                productID: device.productID,
                serial: device.serial.isEmpty ? nil : device.serial,
                name: device.product.isEmpty ? nil : device.product,
                isBusy: device.busy
            )
        }
        let servers = status.servers.map { server in
            USBServer(address: server.address, isConnected: server.connected, failure: server.error.isEmpty ? nil : server.error)
        }
        return (devices, servers)
    }

    public func observe(_ handler: @escaping @Sendable () -> Void) {
        usb.setHandler(StatusHandler(handler: handler))
    }

    public func setLocalSocket(_ path: String) {
        try! usb.setLocalSocket(path)
    }

    #if os(iOS)
        public static func runHelper(listenerFD: Int32, commandFD: Int32) throws {
            try runUSBHelper(listenerFD, commandFD)
        }
    #endif

    public static func normalizedAddress(_ address: String, port: UInt16? = nil) throws -> String {
        try normalizeUSBHostPort(address.trimmingCharacters(in: .whitespacesAndNewlines), port ?? 0)
    }

    public func probe(_ address: String) async throws {
        if let failure = try await probeUSBServer(address) {
            throw USBError(failure)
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
        let connection = try await usb.open(device.source.address ?? "", device.busID, device.vendorID, device.productID)!
        if let failure = connection.failure {
            throw USBError(failure)
        }
        return USBConnection(fileDescriptor: connection.fd, deviceID: connection.deviceID, speed: connection.speed)
    }
}

private struct StatusHandler: USBHandler {
    let handler: @Sendable () -> Void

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
                devid: connection.deviceID,
                speed: connection.speed,
                disconnectHandler: disconnectHandler
            )
        } catch let error as LinuxUSBDevice.MissingDriversError {
            throw USBError.missingDrivers(error.drivers)
        }
    }
}
