import Foundation

// Send path arguments through the same guest Objective-C methods as native
// callers. Host Swift overlays can perform I/O without crossing those methods.
extension StringProtocol {
    public func write<T: StringProtocol>(
        toFile path: T, atomically useAuxiliaryFile: Bool, encoding enc: String.Encoding
    ) throws {
        do {
            try (String(self) as NSString).write(
                toFile: String(path), atomically: useAuxiliaryFile, encoding: enc.rawValue
            )
        } catch CocoaError.fileWriteInapplicableStringEncoding {
            throw CocoaError(.fileWriteInapplicableStringEncoding)
        }
    }
}

extension String {
    public init(contentsOfFile path: __shared String, encoding enc: String.Encoding) throws {
        var bytes = try NSData(contentsOfFile: path, options: []) as Data
        // The macOS Swift overlay rejects non-ASCII bytes, skips the UTF-8
        // signature and decodes only complete UTF-16/32 code units.
        switch enc {
        case .ascii where bytes.contains(where: { $0 > 127 }):
            throw CocoaError(.fileReadCorruptFile)
        case .utf8 where bytes.starts(with: [0xef, 0xbb, 0xbf]):
            bytes.removeFirst(3)
        case .utf16, .utf16BigEndian, .utf16LittleEndian:
            bytes.removeLast(bytes.count % 2)
        case .utf32, .utf32BigEndian, .utf32LittleEndian:
            bytes.removeLast(bytes.count % 4)
        default:
            break
        }
        guard let string = String(data: bytes, encoding: enc) else {
            throw CocoaError(.fileReadCorruptFile)
        }
        self = string
    }

    public init(contentsOfFile path: __shared String, usedEncoding enc: inout String.Encoding) throws {
        var value: UInt = 0
        do {
            self = try NSString(contentsOfFile: path, usedEncoding: &value) as String
        } catch CocoaError.fileReadUnknownStringEncoding {
            throw CocoaError(.fileReadCorruptFile)
        }
        enc = String.Encoding(rawValue: value)
    }

    public init(contentsOfFile path: __shared String) throws {
        self = try NSString(contentsOfFile: path, usedEncoding: nil) as String
    }
}

extension CharacterSet {
    // CharacterSet belongs to Foundation itself. Its initializer has no
    // extension context in the exported name, unlike the stdlib extensions.
    @_silgen_name("$s10Foundation12CharacterSetV14contentsOfFileACSgSSh_tcfC")
    public init?(contentsOfFile path: __shared String) {
        guard let contents = NSCharacterSet(contentsOfFile: path) else { return nil }
        self = contents as CharacterSet
    }
}
