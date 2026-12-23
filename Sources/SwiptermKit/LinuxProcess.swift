import CSwiptermKit
import Foundation

public final class LinuxProcess: @unchecked Sendable {
    public struct Configuration: Sendable {
        let executablePath: String
        let arguments: [String]
        let environment: [String: String]
        let workingDirectory: String?
        let standardInput: StandardIO
        let standardOutput: StandardIO
        let standardError: StandardIO

        public init(
            executablePath: String,
            arguments: [String] = [],
            environment: [String: String],
            workingDirectory: String? = nil,
            standardInput: StandardIO = .null,
            standardOutput: StandardIO = .null,
            standardError: StandardIO = .null
        ) {
            self.executablePath = executablePath
            self.arguments = arguments
            self.environment = environment
            self.workingDirectory = workingDirectory
            self.standardInput = standardInput
            self.standardOutput = standardOutput
            self.standardError = standardError
        }
    }

    public enum StandardIO: Sendable {
        case null
        case terminal(LinuxTerminal)
    }

    enum LoginIO {
        case terminal(LinuxTerminal)
        case pipes(input: PipeReader, outputs: [PipeWriter])
    }

    private let runtime: LinuxRuntime
    private let handle: OpaquePointer
    private let state: TerminationState
    private let terminals: [LinuxTerminal]
    private let outputs: [Task<Void, Never>]

    private struct Launch: Sendable {
        let handle: UnsafeSendable<OpaquePointer>
        let input: Int32
        var outputs: [Int32] = []
    }

    convenience init(
        runtime: LinuxRuntime,
        disk: UInt32,
        _ configuration: Configuration,
        hostname: String,
        shell: Bool,
        invocation: HostCommandInvocation?
    ) async throws {
        let terminals = invocation != nil ? [] : [
            configuration.standardInput, configuration.standardOutput, configuration.standardError,
        ].compactMap { io -> LinuxTerminal? in
            if case let .terminal(terminal) = io {
                terminal
            } else {
                nil
            }
        }
        let invocationHandle = invocation.map { UnsafeSendable(value: $0.linuxInvocation) }
        try await self.init(runtime: runtime, terminals: terminals, forwarding: invocation?.standardInput) { runtimeHandle, context in
            func stdio(_ io: StandardIO) -> swipterm_stdio {
                switch io {
                case .null:
                    swipterm_stdio(kind: SWIPTERM_STDIO_NULL, terminal: nil)
                case let .terminal(terminal):
                    swipterm_stdio(kind: SWIPTERM_STDIO_TERMINAL, terminal: terminal.handle)
                }
            }
            let arguments = [configuration.executablePath] + configuration.arguments
            let environment = configuration.environment.sorted { $0.key < $1.key }.map { "\($0.key)=\($0.value)" }
            var handle: OpaquePointer?
            var input: Int32 = -1
            let code = withCStringArray(arguments) { argv in
                withCStringArray(environment) { envp in
                    configuration.executablePath.withCString { path in
                        withOptionalCString(configuration.workingDirectory) { workingDirectory in
                            hostname.withCString { hostname in
                                var options = swipterm_spawn_options(
                                    path: path,
                                    argc: arguments.count,
                                    argv: argv,
                                    envp: envp,
                                    working_directory: workingDirectory,
                                    stdio: (
                                        stdio(configuration.standardInput),
                                        stdio(configuration.standardOutput),
                                        stdio(configuration.standardError)
                                    ),
                                    context: context.value,
                                    disk: disk,
                                    hostname: hostname,
                                    shell: shell,
                                    stdio_invocation: invocationHandle?.value
                                )
                                return swipterm_spawn(runtimeHandle, &options, &handle, &input)
                            }
                        }
                    }
                }
            }
            try check(code)
            return Launch(handle: UnsafeSendable(value: handle!), input: input)
        }
    }

    convenience init(
        runtime: LinuxRuntime,
        loginAs user: String,
        on standardIO: LoginIO,
        workingDirectory: String?,
        command: String?,
        environment: [String: String]
    ) async throws {
        let environment = environment.sorted { $0.key < $1.key }.map { "\($0.key)=\($0.value)" }
        let terminal: LinuxTerminal?
        let input: PipeReader?
        let outputs: [PipeWriter]
        switch standardIO {
        case let .terminal(value):
            (terminal, input, outputs) = (value, nil, [])
        case let .pipes(source, destinations):
            (terminal, input, outputs) = (nil, source, destinations)
        }
        try await self.init(
            runtime: runtime,
            terminals: terminal.map { [$0] } ?? [],
            forwarding: input,
            to: outputs
        ) { runtimeHandle, context in
            var handle: OpaquePointer?
            var descriptors: (Int32, Int32, Int32) = (-1, -1, -1)
            let code = withCStringArray(environment) { envp in
                user.withCString { user in
                    withOptionalCString(workingDirectory) { workingDirectory in
                        withOptionalCString(command) { command in
                            var options = swipterm_login_options(
                                terminal: terminal?.handle,
                                user: user,
                                working_directory: workingDirectory,
                                command: command,
                                envp: envp,
                                context: context.value
                            )
                            return withUnsafeMutableBytes(of: &descriptors) {
                                swipterm_login(runtimeHandle, &options, &handle, $0.baseAddress!.assumingMemoryBound(to: Int32.self))
                            }
                        }
                    }
                }
            }
            try check(code)
            return Launch(
                handle: UnsafeSendable(value: handle!),
                input: descriptors.0,
                outputs: terminal == nil ? [descriptors.1, descriptors.2] : []
            )
        }
    }

    private init(
        runtime: LinuxRuntime,
        terminals: [LinuxTerminal],
        forwarding source: PipeReader?,
        to destinations: [PipeWriter] = [],
        launch: @escaping @Sendable (OpaquePointer, UnsafeSendable<UnsafeMutableRawPointer>) throws -> Launch
    ) async throws {
        let state = TerminationState()
        let context = Unmanaged.passRetained(state)
        let spawned: Launch
        do {
            let contextPointer = UnsafeSendable(value: context.toOpaque())
            spawned = try await runtime.withActiveHandleBlocking { runtimeHandle in
                try launch(runtimeHandle, contextPointer)
            }
        } catch {
            context.release()
            throw error
        }
        self.runtime = runtime
        self.state = state
        self.terminals = terminals
        handle = spawned.handle.value
        outputs = zip(spawned.outputs, destinations).map { descriptor, destination in
            let output = PipeReader(fileDescriptor: descriptor)
            return Task {
                while let chunk = try? await output.read() {
                    guard (try? await destination.write(chunk)) != nil else { break }
                }
                output.close()
            }
        }
        if let source, spawned.input >= 0 {
            let input = PipeWriter(fileDescriptor: spawned.input)
            Task {
                while let chunk = try? await source.read() {
                    guard (try? await input.write(chunk)) != nil else { break }
                }
                input.close()
            }
        }
    }

    deinit {
        swipterm_process_release(handle)
    }

    public var termination: ProcessTermination {
        get async {
            let termination = await state.wait()
            for output in outputs {
                await output.value
            }
            return termination
        }
    }

    public func send(_ signal: ProcessSignal) throws(LinuxError) {
        try check(swipterm_process_signal(handle, signal.rawValue))
    }
}
