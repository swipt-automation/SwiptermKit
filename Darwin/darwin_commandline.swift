// CommandLine for guest imports: libswiftCore keeps the argc and argv of the host, and the arguments it reads from them
// once per host, so these accessors, bound in their place, read and write the argc and argv of the calling process.

@_silgen_name("shim__NSGetArgc")
private func processArgc() -> UnsafeMutablePointer<Int32>

@_silgen_name("shim__NSGetArgv")
private func processArgv() -> UnsafeMutablePointer<UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>>

@_silgen_name("darwin_malloc")
private func processAllocate(_ size: Int) -> UnsafeMutableRawPointer

@_silgen_name("darwin_strdup")
private func processCopy(_ string: UnsafePointer<CChar>) -> UnsafeMutablePointer<CChar>

extension CommandLine {
    public static var darwinArgc: Int32 {
        processArgc().pointee
    }

    public static var darwinUnsafeArgv: UnsafeMutablePointer<UnsafeMutablePointer<CChar>?> {
        processArgv().pointee
    }

    public static var darwinArguments: [String] {
        get {
            let argv = processArgv().pointee
            return (0..<Int(processArgc().pointee)).map { String(cString: argv[$0]!) }
        }
        set {
            let argv = processAllocate((newValue.count + 1) * MemoryLayout<UnsafeMutablePointer<CChar>?>.stride)
                .bindMemory(to: UnsafeMutablePointer<CChar>?.self, capacity: newValue.count + 1)
            for (index, argument) in newValue.enumerated() {
                argv[index] = processCopy(argument)
            }
            argv[newValue.count] = nil
            processArgv().pointee = argv
            processArgc().pointee = Int32(newValue.count)
        }
        _modify {
            var arguments = darwinArguments
            yield &arguments
            darwinArguments = arguments
        }
    }
}
