import CSwiptermKit
import Foundation

public typealias HostCommandHandler = @Sendable (HostCommandInvocation) async throws -> Int32

public protocol HostCommandRegistry: Sendable {
    func registerCommand(named name: String, handler: @escaping HostCommandHandler) async throws
}

public struct HostCommandInvocation: Sendable {
    public let arguments: [String]
    public let environment: [String: String]
    public let workingDirectory: String
    public let standardInput: LinuxPipeReader
    public let standardOutput: LinuxPipeWriter
    public let standardError: LinuxPipeWriter
    public let terminalResizes: AsyncStream<LinuxTerminal.Size>
    let endpoint: any InvocationEndpoint

    public func enableRawTerminal() async throws -> LinuxTerminal.Size? {
        let endpoint = endpoint
        return try await blocking {
            try endpoint.enableRawTerminal()
        }
    }
}

/// The invocation of a host command as the runtime that started it represents it.
package protocol InvocationEndpoint: Sendable {
    /// Puts the terminal of the invocation's input into raw mode until the process ends; nil when it is no terminal.
    func enableRawTerminal() throws -> LinuxTerminal.Size?
    /// Ends the process with `status` and releases the invocation.
    func finish(status: Int32)
}

struct LinuxInvocationEndpoint: InvocationEndpoint, @unchecked Sendable {
    let pointer: OpaquePointer

    func enableRawTerminal() throws -> LinuxTerminal.Size? {
        var columns: UInt16 = 0
        var rows: UInt16 = 0
        let status = swipterm_invocation_raw_tty(pointer, &columns, &rows)
        if status == -LinuxError.ENOTTY.rawValue {
            return nil
        }
        try check(status)
        return LinuxTerminal.Size(columns: columns, rows: rows)
    }

    func finish(status: Int32) {
        swipterm_invocation_finish(pointer, status)
        swipterm_invocation_release(pointer)
    }
}

extension HostCommandInvocation {
    var linuxInvocation: OpaquePointer {
        guard let endpoint = endpoint as? LinuxInvocationEndpoint else {
            preconditionFailure("invocation does not belong to a Linux runtime")
        }
        return endpoint.pointer
    }
}

package final class CommandBox: Sendable {
    let name: String
    let handler: HostCommandHandler

    package init(name: String, handler: @escaping HostCommandHandler) {
        self.name = name
        self.handler = handler
    }

    package static func start(
        _ context: UnsafeMutableRawPointer?,
        _ endpoint: any InvocationEndpoint,
        _ argc: Int,
        _ argv: UnsafePointer<UnsafePointer<CChar>?>?,
        _ envp: UnsafePointer<UnsafePointer<CChar>?>?,
        _ workingDirectory: UnsafePointer<CChar>?,
        _ descriptors: (Int32, Int32, Int32)
    ) -> UnsafeMutableRawPointer {
        let command = Unmanaged<CommandBox>.fromOpaque(context!).takeUnretainedValue()
        let arguments = (0 ..< argc).map { String(cString: argv![$0]!) }
        var environment: [String: String] = [:]
        var entry = envp!
        while let pointer = entry.pointee {
            let string = String(cString: pointer)
            if let separator = string.firstIndex(of: "="), environment[String(string[..<separator])] == nil {
                environment[String(string[..<separator])] = String(string[string.index(after: separator)...])
            }
            entry += 1
        }
        let box = command.start(
            endpoint,
            arguments: arguments,
            environment: environment,
            workingDirectory: String(cString: workingDirectory!),
            descriptors: descriptors
        )
        return Unmanaged.passRetained(box).toOpaque()
    }

    private func start(
        _ endpoint: any InvocationEndpoint,
        arguments: [String],
        environment: [String: String],
        workingDirectory: String,
        descriptors: (Int32, Int32, Int32)
    ) -> InvocationBox {
        let (resizes, resizeContinuation) = AsyncStream.makeStream(
            of: LinuxTerminal.Size.self,
            bufferingPolicy: .bufferingNewest(1)
        )
        let context = HostCommandInvocation(
            arguments: arguments,
            environment: environment,
            workingDirectory: workingDirectory,
            standardInput: LinuxPipeReader(fileDescriptor: descriptors.0),
            standardOutput: LinuxPipeWriter(fileDescriptor: descriptors.1),
            standardError: LinuxPipeWriter(fileDescriptor: descriptors.2),
            terminalResizes: resizes,
            endpoint: endpoint
        )
        let task = Task { [name, handler] in
            var status: Int32
            do {
                status = try await handler(context)
            } catch is CancellationError {
                status = 1
            } catch {
                status = 1
                try? await context.standardError.write(Data("\(name): \(error.localizedDescription)\n".utf8))
            }
            resizeContinuation.finish()
            context.standardInput.close()
            context.standardOutput.close()
            context.standardError.close()
            endpoint.finish(status: status)
        }
        return InvocationBox(task: task, resizes: resizeContinuation)
    }
}

package final class InvocationBox: Sendable {
    let task: Task<Void, Never>
    let resizes: AsyncStream<LinuxTerminal.Size>.Continuation

    init(task: Task<Void, Never>, resizes: AsyncStream<LinuxTerminal.Size>.Continuation) {
        self.task = task
        self.resizes = resizes
    }

    package static let abort: @convention(c) (UnsafeMutableRawPointer?) -> Void = { context in
        Unmanaged<InvocationBox>.fromOpaque(context!).takeUnretainedValue().task.cancel()
    }

    package static let resize: @convention(c) (UnsafeMutableRawPointer?, UInt16, UInt16) -> Void = { context, columns, rows in
        Unmanaged<InvocationBox>.fromOpaque(context!).takeUnretainedValue()
            .resizes.yield(LinuxTerminal.Size(columns: columns, rows: rows))
    }

    package static let release: @convention(c) (UnsafeMutableRawPointer?) -> Void = { context in
        Unmanaged<InvocationBox>.fromOpaque(context!).release()
    }
}
