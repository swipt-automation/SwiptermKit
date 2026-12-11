// The standard streams of Swift for guests (darwin_stdio.c): libswiftCore, a host library, prints to the standard
// output and reads lines from the standard input of the host, so guest calls of print, debugPrint and readLine use the
// standard streams of the guest process instead.

@_silgen_name("darwin_stdout_write")
private func stdoutWrite(_ bytes: UnsafeRawPointer, _ count: Int)

@_silgen_name("darwin_stdin_read_line")
private func stdinReadLine(_ line: UnsafeMutablePointer<UnsafeMutablePointer<UInt8>?>) -> Int

@_silgen_name("free")
private func free(_ pointer: UnsafeMutableRawPointer?)

private struct GuestOutput: TextOutputStream {
    mutating func write(_ string: String) {
        var string = string
        string.withUTF8 { bytes in
            if let base = bytes.baseAddress, !bytes.isEmpty {
                stdoutWrite(base, bytes.count)
            }
        }
    }
}

@_silgen_name("darwin_swift_print")
func guestPrint(_ items: [Any], separator: String, terminator: String) {
    var output = GuestOutput()
    var prefix = ""
    for item in items {
        output.write(prefix)
        print(item, terminator: "", to: &output)
        prefix = separator
    }
    output.write(terminator)
}

@_silgen_name("darwin_swift_debug_print")
func guestDebugPrint(_ items: [Any], separator: String, terminator: String) {
    var output = GuestOutput()
    var prefix = ""
    for item in items {
        output.write(prefix)
        debugPrint(item, terminator: "", to: &output)
        prefix = separator
    }
    output.write(terminator)
}

@_silgen_name("darwin_swift_read_line")
func guestReadLine(strippingNewline: Bool) -> String? {
    var line: UnsafeMutablePointer<UInt8>?
    let count = stdinReadLine(&line)
    defer { free(line) }
    guard let line, count > 0 else {
        return nil
    }
    var length = count
    if strippingNewline, line[length - 1] == UInt8(ascii: "\n") {
        length -= 1
        if length > 0, line[length - 1] == UInt8(ascii: "\r") {
            length -= 1
        }
    }
    return String(decoding: UnsafeBufferPointer(start: line, count: length), as: UTF8.self)
}
