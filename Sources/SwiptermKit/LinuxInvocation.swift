import CSwiptermKit
import Foundation

struct LinuxInvocationEndpoint: InvocationEndpoint, @unchecked Sendable {
    let pointer: OpaquePointer

    func enableRawTerminal() throws -> TerminalSize? {
        var columns: UInt16 = 0
        var rows: UInt16 = 0
        let status = swipterm_invocation_raw_tty(pointer, &columns, &rows)
        if status == -LinuxError.ENOTTY.rawValue {
            return nil
        }
        try check(status)
        return TerminalSize(columns: columns, rows: rows)
    }

    func finish(status: Int32) {
        swipterm_invocation_finish(pointer, status)
        swipterm_invocation_release(pointer)
    }
}

extension HostCommandInvocation {
    var linuxInvocation: OpaquePointer {
        guard let endpoint = endpoint as? LinuxInvocationEndpoint else {
            preconditionFailure("invocation does not belong to a Linux runtime")
        }
        return endpoint.pointer
    }
}
