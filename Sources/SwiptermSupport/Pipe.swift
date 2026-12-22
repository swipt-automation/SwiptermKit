import Foundation

func posixError() -> POSIXError {
    POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO)
}

private func isReady(_ descriptor: Int32, for event: Int32) -> Bool {
    var entry = pollfd(fd: descriptor, events: Int16(event), revents: 0)
    var result: Int32
    repeat {
        result = poll(&entry, 1, 0)
    } while result < 0 && errno == EINTR
    return result != 0
}

public final class PipeReader: @unchecked Sendable {
    private let fileDescriptor: Int32
    private let queue = DispatchQueue(label: "SwiptermSupport.PipeReader")
    private let events: DispatchEventSource
    private var requests: [IORequest<Data?>] = []
    private var ended = false
    private var closed = false

    public init(fileDescriptor: Int32) {
        self.fileDescriptor = fileDescriptor
        let source = DispatchSource.makeReadSource(fileDescriptor: fileDescriptor, queue: queue)
        events = DispatchEventSource(source)
        source.setEventHandler { [weak self] in
            self?.serve()
        }
        source.setCancelHandler {
            Darwin.close(fileDescriptor)
        }
    }

    deinit {
        if !closed {
            events.cancel()
        }
    }

    public func read() async throws -> Data? {
        let request = IORequest<Data?>()
        return try await request.submit(on: queue) {
            self.requests.append(request)
            self.serve()
        } withdraw: {
            self.requests.removeAll { $0 === request }
        }
    }

    public func close() {
        queue.async {
            guard !self.closed else { return }
            self.closed = true
            self.events.cancel()
            self.serve()
        }
    }

    private func complete(_ result: Result<Data?, any Error>) {
        requests.removeFirst().complete(result)
    }

    private func serve() {
        while !requests.isEmpty {
            if ended || closed {
                complete(.success(nil))
                continue
            }
            guard isReady(fileDescriptor, for: POLLIN) else {
                events.activate()
                return
            }
            var data = Data(count: 65536)
            let count = data.withUnsafeMutableBytes { Darwin.read(fileDescriptor, $0.baseAddress, $0.count) }
            if count > 0 {
                data.count = count
                complete(.success(data))
            } else if count == 0 {
                ended = true
            } else if errno == EAGAIN {
                events.activate()
                return
            } else if errno != EINTR {
                complete(.failure(posixError()))
            }
        }
        if !closed {
            events.deactivate()
        }
    }
}

public final class PipeWriter: @unchecked Sendable {
    private let fileDescriptor: Int32
    private let queue = DispatchQueue(label: "SwiptermSupport.PipeWriter")
    private let events: DispatchEventSource
    private var requests: [(data: Data, request: IORequest<Void>)] = []
    private let nonBlocking: Bool
    private var written = 0
    private var closed = false

    public init(fileDescriptor: Int32) {
        self.fileDescriptor = fileDescriptor
        nonBlocking = fcntl(fileDescriptor, F_GETFL) & O_NONBLOCK != 0
        let suppressSignal = fcntl(fileDescriptor, F_GETNOSIGPIPE) == 0
        if suppressSignal {
            _ = fcntl(fileDescriptor, F_SETNOSIGPIPE, 1)
        }
        let source = DispatchSource.makeWriteSource(fileDescriptor: fileDescriptor, queue: queue)
        events = DispatchEventSource(source)
        source.setEventHandler { [weak self] in
            self?.serve()
        }
        source.setCancelHandler {
            if suppressSignal {
                _ = fcntl(fileDescriptor, F_SETNOSIGPIPE, 0)
            }
            Darwin.close(fileDescriptor)
        }
    }

    deinit {
        if !closed {
            events.cancel()
        }
    }

    public func write(_ data: Data) async throws {
        let request = IORequest<Void>()
        try await request.submit(on: queue) {
            self.requests.append((data, request))
            self.serve()
        } withdraw: {
            if self.requests.first?.request === request {
                self.written = 0
            }
            self.requests.removeAll { $0.request === request }
        }
    }

    public func close() {
        queue.async {
            guard !self.closed else { return }
            self.closed = true
            self.events.cancel()
            self.serve()
        }
    }

    private func complete(_ result: Result<Void, any Error>) {
        written = 0
        requests.removeFirst().request.complete(result)
    }

    private func serve() {
        while let data = requests.first?.data {
            if closed {
                complete(.failure(POSIXError(.EBADF)))
                continue
            }
            if written == data.count {
                complete(.success(()))
                continue
            }
            guard nonBlocking || isReady(fileDescriptor, for: POLLOUT) else {
                events.activate()
                return
            }
            let length = nonBlocking ? data.count - written : min(data.count - written, Int(PIPE_BUF))
            let count = data.withUnsafeBytes {
                Darwin.write(fileDescriptor, $0.baseAddress! + written, length)
            }
            if count >= 0 {
                written += count
            } else if errno == EAGAIN {
                events.activate()
                return
            } else if errno != EINTR {
                complete(.failure(posixError()))
            }
        }
        if !closed {
            events.deactivate()
        }
    }
}
