// The standard output, standard input and command line of the Swift standard library. The host library prints to the
// host's standard output, reads the host's standard input, and keeps the arguments of the host; these use those of
// the process.

@_silgen_name("fwrite")
private func fwrite(_ bytes: UnsafeRawPointer, _ size: Int, _ count: Int, _ file: OpaquePointer?) -> Int

@_silgen_name("swipterm_stdout")
private func standardOutput() -> OpaquePointer?

@_silgen_name("swift_stdlib_readLine_stdin")
private func readLineStdin(_ line: UnsafeMutablePointer<UnsafeMutablePointer<UInt8>?>) -> Int

// malloc and free under names of their own, which those of the coroutine frame allocator do not clash with.
@_silgen_name("swipterm_free")
private func release(_ pointer: UnsafeMutableRawPointer?)

@_silgen_name("swipterm_malloc")
private func allocate(_ size: Int) -> UnsafeMutableRawPointer

@_silgen_name("strdup")
private func strdup(_ string: UnsafePointer<CChar>) -> UnsafeMutablePointer<CChar>

@_silgen_name("_NSGetArgc")
private func argcPointer() -> UnsafeMutablePointer<Int32>

@_silgen_name("_NSGetArgv")
private func argvPointer() -> UnsafeMutablePointer<UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>>

private struct StandardOutput: TextOutputStream {
    mutating func write(_ string: String) {
        var string = string
        string.withUTF8 { bytes in
            if let base = bytes.baseAddress, !bytes.isEmpty {
                _ = fwrite(base, 1, bytes.count, standardOutput())
            }
        }
    }
}

@_silgen_name("$ss5print_9separator10terminatoryypd_S2StF")
public func processPrint(_ items: [Any], separator: String, terminator: String) {
    var output = StandardOutput()
    var prefix = ""
    for item in items {
        output.write(prefix)
        print(item, terminator: "", to: &output)
        prefix = separator
    }
    output.write(terminator)
}

@_silgen_name("$ss10debugPrint_9separator10terminatoryypd_S2StF")
public func processDebugPrint(_ items: [Any], separator: String, terminator: String) {
    var output = StandardOutput()
    var prefix = ""
    for item in items {
        output.write(prefix)
        debugPrint(item, terminator: "", to: &output)
        prefix = separator
    }
    output.write(terminator)
}

@_silgen_name("$ss8readLine16strippingNewlineSSSgSb_tF")
public func processReadLine(strippingNewline: Bool) -> String? {
    var line: UnsafeMutablePointer<UInt8>?
    let count = readLineStdin(&line)
    defer { release(line) }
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

// The accessors of CommandLine, which the linker gives the names of the standard library's (see packages.go).
extension CommandLine {
    public static var processArgc: Int32 {
        get { argcPointer().pointee }
        set { argcPointer().pointee = newValue }
    }

    public static var processUnsafeArgv: UnsafeMutablePointer<UnsafeMutablePointer<CChar>?> {
        get { argvPointer().pointee }
        set { argvPointer().pointee = newValue }
    }

    public static var processArguments: [String] {
        get {
            let argv = argvPointer().pointee
            return (0..<Int(argcPointer().pointee)).map { String(cString: argv[$0]!) }
        }
        set {
            let argv = allocate((newValue.count + 1) * MemoryLayout<UnsafeMutablePointer<CChar>?>.stride)
                .bindMemory(to: UnsafeMutablePointer<CChar>?.self, capacity: newValue.count + 1)
            for (index, argument) in newValue.enumerated() {
                argv[index] = strdup(argument)
            }
            argv[newValue.count] = nil
            argvPointer().pointee = argv
            argcPointer().pointee = Int32(newValue.count)
        }
        _modify {
            var arguments = processArguments
            yield &arguments
            processArguments = arguments
        }
    }
}
