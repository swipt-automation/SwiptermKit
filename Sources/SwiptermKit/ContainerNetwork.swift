import Foundation
import LibSwipterm

public struct ContainerPort: Hashable, Codable, Sendable {
    public enum TransportProtocol: String, Codable, Sendable {
        case tcp
        case udp
    }

    public let transportProtocol: TransportProtocol
    public let number: UInt16

    public init(_ transportProtocol: TransportProtocol, _ number: UInt16) {
        self.transportProtocol = transportProtocol
        self.number = number
    }
}

public struct ContainerNetworkStatus: Sendable, Equatable {
    public struct Port: Sendable, Equatable, Identifiable {
        public let id: ContainerPort
        public let isForwarded: Bool
        public let processes: [Process]
        public let bindings: [Binding]
    }

    public struct Process: Sendable, Equatable {
        public let address: String
        public let pid: Int32?
        public let name: String?
        public let isSession: Bool
    }

    public struct Binding: Sendable, Equatable {
        public enum State: Sendable, Equatable {
            case bound
            case pending
            case addressInUse
            case failed(String)
        }

        public let address: String
        public let state: State
    }

    public let ports: [Port]
}

/// A port that a program of a macOS container listens on. The device's kernel knows it as `devicePort`.
public struct DevicePortListener: Sendable {
    let listener: DeviceListener

    public init(
        port: ContainerPort, address: String, devicePort: UInt16, pid: Int32, name: String, isSession: Bool
    ) {
        listener = DeviceListener(
            udp: port.transportProtocol == .udp,
            address: address,
            port: port.number,
            devicePort: devicePort,
            pid: pid,
            name: name,
            session: isSession
        )
    }
}

/// Makes the ports of a container available on the device.
public final class ContainerNetwork: @unchecked Sendable {
    private let mirror: PortMirror

    init(mirror: PortMirror) {
        self.mirror = mirror
    }

    /// For a macOS container, whose ports ``setListeners(_:)`` reports.
    public init() {
        mirror = newDevicePortMirror()!
    }

    public func setListeners(_ listeners: [DevicePortListener]) {
        mirror.setListeners(listeners.map(\.listener))
    }

    public func close() {
        mirror.close()
    }

    public var status: ContainerNetworkStatus {
        ContainerNetworkStatus(
            ports: mirror.status().map { port in
                ContainerNetworkStatus.Port(
                    id: ContainerPort(port.udp ? .udp : .tcp, port.port),
                    isForwarded: port.forwarded,
                    processes: port.processes.map { process in
                        ContainerNetworkStatus.Process(
                            address: process.address,
                            pid: process.pid == 0 ? nil : process.pid,
                            name: process.name.isEmpty ? nil : process.name,
                            isSession: process.session
                        )
                    },
                    bindings: port.bindings.map { binding in
                        let state: ContainerNetworkStatus.Binding.State = if binding.bound {
                            .bound
                        } else if binding.addressInUse {
                            .addressInUse
                        } else if !binding.error.isEmpty {
                            .failed(binding.error)
                        } else {
                            .pending
                        }
                        return ContainerNetworkStatus.Binding(address: binding.address, state: state)
                    }
                )
            }
        )
    }

    public func setForwarding(_ port: ContainerPort, enabled: Bool) {
        mirror.setForwarding(port.transportProtocol == .udp, port.number, enabled)
    }

    public func observe(_ handler: @escaping @Sendable () -> Void) {
        mirror.setStatusHandler(StatusHandler(handler: handler))
    }
}

private struct StatusHandler: NetworkStatusHandler {
    let handler: @Sendable () -> Void

    func statusChanged() {
        handler()
    }
}
