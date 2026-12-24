import Foundation
import LibSwiptermDarwin
import SwiptermSupport

/// A terminal that the container implements, since extensions cannot open those of the kernel.
final class DarwinTerminal: TerminalEndpoint, @unchecked Sendable {
    private let id: UInt32
    private let container: ContainerHandle
    private let release: @Sendable (UInt32) -> Void
    private let queue = DispatchQueue(label: "SwiptermDarwin.Terminal")
    private var reads: [IORequest<Data?>] = []
    private var writes: [(data: Data, request: IORequest<Void>)] = []
    private var written = 0
    private var closed = false
    private var remaining: Data?

    init(id: UInt32, container: ContainerHandle, release: @escaping @Sendable (UInt32) -> Void) {
        self.id = id
        self.container = container
        self.release = release
    }

    deinit {
        if !closed {
            closeTerminal()
        }
    }

    func read() async -> Data? {
        let request = IORequest<Data?>()
        return try? await request.submit(on: queue) {
            self.reads.append(request)
            self.serve()
        } withdraw: {
            self.reads.removeAll { $0 === request }
        }
    }

    func write(_ data: Data) async {
        let request = IORequest<Void>()
        try? await request.submit(on: queue) {
            self.writes.append((data, request))
            self.serve()
        } withdraw: {
            if self.writes.first?.request === request {
                self.written = 0
            }
            self.writes.removeAll { $0.request === request }
        }
    }

    func resize(_ size: TerminalSize) {
        _ = try? container.use { swipterm_darwin_terminal_resize($0, id, size.columns, size.rows) }
    }

    func close() {
        queue.async {
            guard !self.closed else { return }
            self.remaining = self.receive() ?? nil
            self.closed = true
            self.closeTerminal()
            self.serve()
        }
    }

    /// More can be read or written, or the terminal ended.
    func changed() {
        queue.async {
            self.serve()
        }
    }

    private func closeTerminal() {
        try? container.use { swipterm_darwin_terminal_close($0, id) }
        release(id)
    }

    /// Returns nil when there is nothing to read yet, and no data at the end.
    private func receive() -> Data?? {
        var data = Data(count: 65536)
        let count = data.withUnsafeMutableBytes { buffer in
            (try? container.use { swipterm_darwin_terminal_read($0, id, buffer.baseAddress, buffer.count) }) ?? 0
        }
        if count == -Int(EAGAIN) {
            return nil
        }
        data.count = max(count, 0)
        return .some(data.isEmpty ? nil : data)
    }

    private func serve() {
        while !reads.isEmpty {
            if closed {
                reads.removeFirst().complete(.success(remaining))
                remaining = nil
            } else if let data = receive() {
                reads.removeFirst().complete(.success(data))
            } else {
                break
            }
        }
        while let (data, request) = writes.first {
            if !closed, written < data.count {
                let count = data.withUnsafeBytes { buffer in
                    (try? container.use {
                        swipterm_darwin_terminal_write($0, id, buffer.baseAddress! + written, buffer.count - written)
                    }) ?? -Int(EIO)
                }
                if count == -Int(EAGAIN) {
                    break
                }
                if count >= 0 {
                    written += count
                    continue
                }
            }
            written = 0
            writes.removeFirst()
            request.complete(.success(()))
        }
    }
}
