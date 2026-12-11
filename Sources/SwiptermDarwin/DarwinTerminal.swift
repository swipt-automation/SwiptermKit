import Foundation
import LibSwiptermDarwin
import SwiptermKit

public final class DarwinTerminal: Sendable {
    public typealias Output = TerminalOutput
    public typealias Size = LinuxTerminal.Size

    private let runtime: DarwinRuntime
    private let channel: TerminalChannel
    nonisolated(unsafe) let handle: OpaquePointer

    init(runtime: DarwinRuntime, size: Size) throws(POSIXError) {
        let handle = try runtime.withActiveHandle { container throws(POSIXError) -> OpaquePointer in
            var error: Int32 = 0
            guard let handle = swipterm_darwin_terminal_create(container, size.columns, size.rows, &error) else {
                throw POSIXError(POSIXErrorCode(rawValue: error)!)
            }
            return handle
        }
        self.runtime = runtime
        self.handle = handle
        channel = TerminalChannel(DarwinTerminalEndpoint(pointer: handle))
    }

    public func read() async -> Data? {
        await channel.read()
    }

    public var output: Output {
        Output(channel: channel)
    }

    public func write(_ data: Data) async {
        await channel.write(data)
    }

    public func resize(_ size: Size) {
        channel.resize(size)
    }

    public func close() {
        channel.close()
    }
}

struct DarwinTerminalEndpoint: TerminalEndpoint, @unchecked Sendable {
    let pointer: OpaquePointer

    var notifyDescriptor: Int32 {
        swipterm_darwin_terminal_notify_fd(pointer)
    }

    func read(_ buffer: UnsafeMutableRawBufferPointer) -> Int {
        swipterm_darwin_terminal_read(pointer, buffer.baseAddress, buffer.count)
    }

    func write(_ buffer: UnsafeRawBufferPointer) {
        _ = swipterm_darwin_terminal_write(pointer, buffer.baseAddress, buffer.count)
    }

    func resize(_ size: LinuxTerminal.Size) {
        swipterm_darwin_terminal_resize(pointer, size.columns, size.rows)
    }

    func close() {
        swipterm_darwin_terminal_close(pointer)
    }

    func release() {
        swipterm_darwin_terminal_release(pointer)
    }
}
