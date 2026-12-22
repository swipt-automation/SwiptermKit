import CSwiptermKit
import Foundation

public final class LinuxArchiveReader {
    public struct Entry: Hashable, Sendable {
        public let name: String
        public let type: LinuxFileType
        public let permissions: UInt32
        public let userID: UInt32
        public let groupID: UInt32
        public let size: Int64
        public let symbolicLinkTarget: String?
        public let hardLinkTarget: String?
        public let dataOffset: UInt64?
        public let modificationTime: Int64
    }

    private let handle: OpaquePointer

    public var progress: Double {
        swipterm_archive_progress(handle)
    }

    public convenience init(contentsOf url: URL) throws {
        try self.init(url, decompress: false)
    }

    public convenience init(decompressing url: URL) throws {
        try self.init(url, decompress: true)
    }

    private init(_ url: URL, decompress: Bool) throws {
        var message: UnsafeMutablePointer<CChar>?
        guard let handle = url.withUnsafeFileSystemRepresentation({ swipterm_archive_open($0, decompress, &message) }) else {
            throw MessageError(consuming: message)
        }
        self.handle = handle
    }

    deinit {
        swipterm_archive_close(handle)
    }

    public func next() throws -> Entry? {
        var entry = swipterm_archive_entry()
        var message: UnsafeMutablePointer<CChar>?
        switch swipterm_archive_next(handle, &entry, &message) {
        case 0:
            return nil
        case 1:
            return Entry(
                name: String(cString: entry.name),
                type: LinuxFileType(mode: entry.mode),
                permissions: entry.mode & 0o7777,
                userID: entry.uid,
                groupID: entry.gid,
                size: max(entry.size, 0),
                symbolicLinkTarget: entry.symlink.map { String(cString: $0) },
                hardLinkTarget: entry.hardlink.map { String(cString: $0) },
                dataOffset: entry.data_offset >= 0 ? UInt64(entry.data_offset) : nil,
                modificationTime: entry.mtime
            )
        default:
            throw MessageError(consuming: message)
        }
    }

    public func read(upToCount count: Int) throws -> Data {
        var data = Data(count: count)
        var message: UnsafeMutablePointer<CChar>?
        let read = data.withUnsafeMutableBytes { buffer in
            swipterm_archive_read(handle, buffer.baseAddress, count, &message)
        }
        guard read >= 0 else {
            throw MessageError(consuming: message)
        }
        data.count = read
        return data
    }

    public func readToEnd() throws -> Data {
        var contents = Data()
        while true {
            let chunk = try read(upToCount: 1 << 20)
            if chunk.isEmpty {
                return contents
            }
            contents.append(chunk)
        }
    }

    public func write(to destination: URL) throws {
        guard FileManager.default.createFile(atPath: destination.path, contents: nil) else {
            throw CocoaError(.fileWriteUnknown, userInfo: [NSFilePathErrorKey: destination.path])
        }
        let file = try FileHandle(forWritingTo: destination)
        defer { try? file.close() }
        while true {
            let chunk = try read(upToCount: 1 << 20)
            if chunk.isEmpty {
                return
            }
            try file.write(contentsOf: chunk)
        }
    }
}
