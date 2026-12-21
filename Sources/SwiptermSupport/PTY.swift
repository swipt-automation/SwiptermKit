import Foundation

public final class PTY: TerminalEndpoint {
    private let channel: TerminalChannel
    private let input: PipeWriter

    public static func open(size: TerminalSize) throws -> (terminal: PTY, slave: Int32) {
        let master = posix_openpt(O_RDWR | O_NOCTTY)
        guard master >= 0 else { throw posixError() }
        var slave: Int32 = -1
        do {
            var path = [CChar](repeating: 0, count: Int(MAXPATHLEN))
            guard fcntl(master, F_SETFD, FD_CLOEXEC) == 0,
                  grantpt(master) == 0,
                  unlockpt(master) == 0,
                  ptsname_r(master, &path, path.count) == 0,
                  fcntl(master, F_SETFL, O_NONBLOCK) == 0
            else { throw posixError() }
            slave = Darwin.open(path, O_RDWR | O_NOCTTY | O_CLOEXEC)
            guard slave >= 0 else { throw posixError() }
            var window = winsize(ws_row: size.rows, ws_col: size.columns, ws_xpixel: 0, ws_ypixel: 0)
            guard ioctl(slave, TIOCSWINSZ, &window) == 0 else { throw posixError() }
            let writer = fcntl(master, F_DUPFD_CLOEXEC, 0)
            guard writer >= 0 else { throw posixError() }
            return (PTY(master: master, writer: writer), slave)
        } catch {
            if slave >= 0 { Darwin.close(slave) }
            Darwin.close(master)
            throw error
        }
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
