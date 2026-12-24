import Foundation

public struct ProcessSignal: RawRepresentable, Hashable, Sendable {
    public let rawValue: Int32

    public init(rawValue: Int32) {
        self.rawValue = rawValue
    }

    public static let kill = ProcessSignal(rawValue: SIGKILL)
}

public enum ProcessTermination: Hashable, Sendable {
    case exited(Int32)
    case signaled(ProcessSignal)

    package init(status: Int32) {
        let signal = status & 0x7F
        self = signal != 0 ? .signaled(ProcessSignal(rawValue: signal)) : .exited((status >> 8) & 0xFF)
    }
}

public struct ProcessEnergySample: Sendable, Equatable {
    public let name: String
    public let energyNanojoules: UInt64
    public let cpuMicroseconds: UInt64

    public init(name: String, energyNanojoules: UInt64, cpuMicroseconds: UInt64) {
        self.name = name
        self.energyNanojoules = energyNanojoules
        self.cpuMicroseconds = cpuMicroseconds
    }
}

package final class TerminationState: @unchecked Sendable {
    private let lock = NSLock()
    private var termination: ProcessTermination?
    private var waiters: [CheckedContinuation<ProcessTermination, Never>] = []

    package init() {}

    package var hasExited: Bool {
        lock.withLock { termination != nil }
    }

    package func exit(_ termination: ProcessTermination) {
        let waiters = lock.withLock {
            self.termination = termination
            defer { self.waiters.removeAll() }
            return self.waiters
        }
        for waiter in waiters {
            waiter.resume(returning: termination)
        }
    }

    package func wait() async -> ProcessTermination {
        await withCheckedContinuation { continuation in
            let termination = lock.withLock {
                if self.termination == nil {
                    waiters.append(continuation)
                }
                return self.termination
            }
            if let termination {
                continuation.resume(returning: termination)
            }
        }
    }
}
