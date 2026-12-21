import Foundation

public struct TerminalSize: Hashable, Sendable {
    public var columns: UInt16
    public var rows: UInt16

    public init(columns: UInt16, rows: UInt16) {
        self.columns = columns
        self.rows = rows
    }
}

public protocol TerminalEndpoint: AnyObject, Sendable {
    func read() async -> Data?
    func write(_ data: Data) async
    func resize(_ size: TerminalSize)
    func close()
}

public extension TerminalEndpoint {
    var output: TerminalOutput {
        TerminalOutput(terminal: self)
    }
}

public struct TerminalOutput: AsyncSequence, Sendable {
    public typealias Element = Data

    let terminal: any TerminalEndpoint

    public struct AsyncIterator: AsyncIteratorProtocol {
        let terminal: any TerminalEndpoint

        public mutating func next() async -> Data? {
            await terminal.read()
        }
    }

    public func makeAsyncIterator() -> AsyncIterator {
        AsyncIterator(terminal: terminal)
    }
}

package final class TerminalChannel: @unchecked Sendable {
    private let descriptor: Int32
    private let receive: @Sendable (UnsafeMutableRawBufferPointer) -> Int
    private let queue = DispatchQueue(label: "SwiptermSupport.Terminal")
    private let events: DispatchEventSource
    private var requests: [IORequest<Data?>] = []
    private var ended = false
    private var closed = false
    private var remaining: Data?

    package init(
        descriptor: Int32,
        receive: @escaping @Sendable (UnsafeMutableRawBufferPointer) -> Int,
        release: @escaping @Sendable () -> Void
    ) {
        self.descriptor = descriptor
        self.receive = receive
        let source = DispatchSource.makeReadSource(fileDescriptor: descriptor, queue: queue)
        events = DispatchEventSource(source)
        source.setEventHandler { [weak self] in
            self?.serve()
        }
        source.setCancelHandler(handler: release)
    }

    deinit {
        if !closed {
            events.cancel()
        }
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

    func withDescriptor(_ body: (Int32) -> Void) {
        queue.sync {
            if !closed { body(descriptor) }
        }
    }

    func close() {
        queue.async {
            guard !self.closed else { return }
            if !self.ended {
                self.remaining = self.receiveChunk()
            }
            self.closed = true
            self.ended = true
            self.events.cancel()
            self.serve()
        }
    }

    private func receiveChunk() -> Data? {
        var data = Data(count: 65536)
        let count = data.withUnsafeMutableBytes(receive)
        if count == 0 {
            ended = true
        }
        guard count > 0 else { return nil }
        data.count = count
        return data
    }

    private func serve() {
        while !requests.isEmpty {
            let data = ended ? remaining : receiveChunk()
            if data == nil && !ended {
                events.activate()
                return
            }
            remaining = nil
            requests.removeFirst().complete(.success(data))
        }
        if !closed {
            events.deactivate()
        }
    }
}
