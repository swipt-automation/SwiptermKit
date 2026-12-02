import SwiptermKernel

public struct LinuxNativeKernel: Hashable, @unchecked Sendable {
    let pointer: UnsafePointer<swipterm_kernel>

    /// `pointer` points to a `swipterm_kernel` that must stay valid until every runtime booted with it has shut down.
    public init(_ pointer: UnsafeRawPointer) {
        self.pointer = pointer.assumingMemoryBound(to: swipterm_kernel.self)
    }
}
