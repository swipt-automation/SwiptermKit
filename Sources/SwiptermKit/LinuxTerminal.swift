import CSwiptermKit
import Foundation

public final class LinuxTerminal: TerminalEndpoint {
    private let runtime: LinuxRuntime
    private let channel: TerminalChannel
    private let inputQueue = DispatchQueue(label: "SwiptermKit.Terminal.Input")
    nonisolated(unsafe) let handle: OpaquePointer

    init(runtime: LinuxRuntime, size: TerminalSize) throws(LinuxError) {
        let handle = try runtime.withActiveHandle { runtimeHandle throws(LinuxError) -> OpaquePointer in
            var error: Int32 = 0
            guard let handle = swipterm_terminal_create(runtimeHandle, size.columns, size.rows, &error) else {
                throw LinuxError(code: error)
            }
            return handle
        }
        self.runtime = runtime
        self.handle = handle
        let pointer = UnsafeSendable(value: handle)
        let descriptor = swipterm_terminal_notify_fd(handle)
        channel = TerminalChannel(descriptor: descriptor) { buffer in
            var byte: UInt8 = 0
            while Darwin.read(descriptor, &byte, 1) > 0 {}
            return swipterm_terminal_read(pointer.value, buffer.baseAddress, buffer.count)
        } release: {
            swipterm_terminal_release(pointer.value)
        }
    }

    deinit {
        swipterm_terminal_close(handle)
    }

    public func read() async -> Data? {
        await channel.read()
    }

    public func write(_ data: Data) async {
        await withCheckedContinuation { continuation in
            inputQueue.async {
                _ = data.withUnsafeBytes { swipterm_terminal_write(self.handle, $0.baseAddress, $0.count) }
                continuation.resume()
            }
        }
    }

    public func resize(_ size: TerminalSize) {
        swipterm_terminal_resize(handle, size.columns, size.rows)
    }

    public func close() {
        swipterm_terminal_close(handle)
    }
}
