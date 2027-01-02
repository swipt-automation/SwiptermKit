import Foundation
import LibSwipterm
import System

/// The debug server of this device, which can debug every process but the one that uses it.
public final class DebugServer: Sendable {
    private let connection: DebugServerConnection

    /// Takes ownership of the descriptor returned by `SwipDebug.openDevice()`.
    public init(device: FileDescriptor) async throws {
        connection = try await connectDebugServer(device.rawValue)!
    }

    deinit {
        try? connection.close()
    }

    public var isClosed: Bool {
        connection.closed()
    }

    /// Attaches a debugger to `process` that serves its JIT requests.
    public func attachJIT(to process: pid_t) async throws -> JITSession {
        try await JITSession(session: connection.attachJIT(process)!, server: self)
    }

    /// Touches every page in `ranges` of `process` once via the debug server and detaches immediately.
    public func preparePages(in process: pid_t, ranges: [Range<UInt64>]) async throws {
        let memory = ranges.map { DebugMemoryRange(start: $0.lowerBound, end: $0.upperBound) }
        try await connection.preparePages(process, memory)
    }
}

public final class JITSession: Sendable {
    private let session: DebugSession
    // The connection closes with it.
    private let server: DebugServer

    fileprivate init(session: DebugSession, server: DebugServer) {
        self.session = session
        self.server = server
    }

    /// Returns once the debugger detached or the process exited. Throws if the connection was lost.
    public func wait() async throws {
        try await session.wait()
    }
}
