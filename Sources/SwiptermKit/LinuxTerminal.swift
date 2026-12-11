import CSwiptermKit
import Foundation

public final class LinuxTerminal: Sendable {
    public typealias Output = TerminalOutput

    public struct Size: Hashable, Sendable {
        public var columns: UInt16
        public var rows: UInt16

        public init(columns: UInt16, rows: UInt16) {
            self.columns = columns
            self.rows = rows
        }
    }

    private let runtime: LinuxRuntime
    private let channel: TerminalChannel
    nonisolated(unsafe) let handle: OpaquePointer

    init(runtime: LinuxRuntime, size: Size) throws(LinuxError) {
        let handle = try runtime.withActiveHandle { runtimeHandle throws(LinuxError) -> OpaquePointer in
            var error: Int32 = 0
            guard let handle = swipterm_terminal_create(runtimeHandle, size.columns, size.rows, &error) else {
                throw LinuxError(code: error)
            }
            return handle
        }
        self.runtime = runtime
        self.handle = handle
        channel = TerminalChannel(LinuxTerminalEndpoint(pointer: handle))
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
