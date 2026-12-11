import CSwiptermKit
import Foundation

/// The terminal of a runtime as TerminalChannel drives it.
package protocol TerminalEndpoint: Sendable {
    /// Readable when `read` may return output.
    var notifyDescriptor: Int32 { get }
    /// Returns the output length, 0 once the terminal ended, or a negative value when no output is available.
    func read(_ buffer: UnsafeMutableRawBufferPointer) -> Int
    func write(_ buffer: UnsafeRawBufferPointer)
    func resize(_ size: LinuxTerminal.Size)
    func close()
    func release()
}

struct LinuxTerminalEndpoint: TerminalEndpoint, @unchecked Sendable {
    let pointer: OpaquePointer

    var notifyDescriptor: Int32 {
        swipterm_terminal_notify_fd(pointer)
    }

    func read(_ buffer: UnsafeMutableRawBufferPointer) -> Int {
        swipterm_terminal_read(pointer, buffer.baseAddress, buffer.count)
    }

    func write(_ buffer: UnsafeRawBufferPointer) {
        _ = swipterm_terminal_write(pointer, buffer.baseAddress, buffer.count)
    }

    func resize(_ size: LinuxTerminal.Size) {
        swipterm_terminal_resize(pointer, size.columns, size.rows)
    }

    func close() {
        swipterm_terminal_close(pointer)
    }

    func release() {
        swipterm_terminal_release(pointer)
    }
}

package final class TerminalChannel: @unchecked Sendable {
    private let handle: any TerminalEndpoint
    private let notifyDescriptor: Int32
    private let queue = DispatchQueue(label: "SwiptermKit.Terminal")
    private let inputQueue = DispatchQueue(label: "SwiptermKit.Terminal.Input")
    private let events: DispatchEventSource
    private var requests: [IORequest<Data?>] = []
    private var ended = false

    package init(_ handle: any TerminalEndpoint) {
        self.handle = handle
        notifyDescriptor = handle.notifyDescriptor
        let source = DispatchSource.makeReadSource(fileDescriptor: notifyDescriptor, queue: queue)
        events = DispatchEventSource(source)
        source.setEventHandler { [weak self] in
            self?.serve()
        }
        source.setCancelHandler {
            handle.release()
        }
    }

    deinit {
        handle.close()
        events.cancel()
    }

    package func read() async -> Data? {
        let request = IORequest<Data?>()
        return try? await request.submit(on: queue) {
            self.requests.append(request)
            self.serve()
        } withdraw: {
            self.requests.removeAll { $0 === request }
        }
    }

    package func write(_ data: Data) async {
        await withCheckedContinuation { continuation in
            inputQueue.async {
                data.withUnsafeBytes { self.handle.write($0) }
                continuation.resume()
            }
        }
    }

    package func resize(_ size: LinuxTerminal.Size) {
        handle.resize(size)
    }

    package func close() {
        handle.close()
    }

    private func complete(_ data: Data?) {
        requests.removeFirst().complete(.success(data))
    }

    private func serve() {
        var byte: UInt8 = 0
        while Darwin.read(notifyDescriptor, &byte, 1) > 0 {}
        while !requests.isEmpty {
            if ended {
                complete(nil)
                continue
            }
            var data = Data(count: 65536)
            let count = data.withUnsafeMutableBytes { handle.read($0) }
            if count > 0 {
                data.count = count
                complete(data)
            } else if count == 0 {
                ended = true
            } else {
                events.activate()
                return
            }
        }
        events.deactivate()
    }
}

public struct TerminalOutput: AsyncSequence, Sendable {
    public typealias Element = Data

    let channel: TerminalChannel

    package init(channel: TerminalChannel) {
        self.channel = channel
    }

    public struct AsyncIterator: AsyncIteratorProtocol {
        let channel: TerminalChannel

        public mutating func next() async -> Data? {
            await channel.read()
        }
    }

    public func makeAsyncIterator() -> AsyncIterator {
        AsyncIterator(channel: channel)
    }
}
