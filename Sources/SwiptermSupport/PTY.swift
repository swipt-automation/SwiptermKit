import Foundation

public final class PTY: TerminalEndpoint {
    private let channel: TerminalChannel
    private let input: PipeWriter

    public static func open(size: TerminalSize) throws -> (terminal: PTY, slave: Int32) {
        var master: Int32 = -1
        var slave: Int32 = -1
        var window = winsize(ws_row: size.rows, ws_col: size.columns, ws_xpixel: 0, ws_ypixel: 0)
        guard openpty(&master, &slave, nil, nil, &window) == 0 else { throw posixError() }
        guard fcntl(master, F_SETFD, FD_CLOEXEC) == 0,
              fcntl(slave, F_SETFD, FD_CLOEXEC) == 0,
              fcntl(master, F_SETFL, O_NONBLOCK) == 0
        else {
            let error = posixError()
            Darwin.close(slave)
            Darwin.close(master)
            throw error
        }
        let writer = fcntl(master, F_DUPFD_CLOEXEC, 0)
        guard writer >= 0 else {
            let error = posixError()
            Darwin.close(slave)
            Darwin.close(master)
            throw error
        }
        return (PTY(master: master, writer: writer), slave)
    }

    private init(master: Int32, writer: Int32) {
        input = PipeWriter(fileDescriptor: writer)
        channel = TerminalChannel(descriptor: master) { buffer in
            while true {
                let count = Darwin.read(master, buffer.baseAddress, buffer.count)
                if count >= 0 { return count }
                if errno != EINTR { return errno == EAGAIN ? -1 : 0 }
            }
        } release: {
            Darwin.close(master)
        }
    }

    public func read() async -> Data? {
        await channel.read()
    }

    public func write(_ data: Data) async {
        try? await input.write(data)
    }

    public func resize(_ size: TerminalSize) {
        channel.withDescriptor { master in
            var window = winsize(ws_row: size.rows, ws_col: size.columns, ws_xpixel: 0, ws_ypixel: 0)
            _ = ioctl(master, TIOCSWINSZ, &window)
        }
    }

    public func close() {
        input.close()
        channel.close()
    }
}
