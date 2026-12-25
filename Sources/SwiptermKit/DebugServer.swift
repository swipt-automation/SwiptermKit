import Foundation
import LibSwipterm
import System

public enum DebugServer {
    /// Attaches to another process of this device, writes to every page of the memory and detaches. Takes ownership of
    /// `connection`, a new one to `com.apple.internal.dt.remote.debugproxy`.
    public static func enableJIT(
        for process: pid_t, in memory: [Range<UInt64>], connection: FileDescriptor
    ) async throws {
        try await blocking {
            defer { try? connection.close() }
            try LibSwipterm.enableJIT(
                connection.rawValue, process, memory.map { MemoryRange(start: $0.lowerBound, end: $0.upperBound) }
            )
        }
    }
}
