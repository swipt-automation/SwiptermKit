import Foundation
import LibSwiptermDarwin
import SwiptermKit

public struct DarwinSignal: RawRepresentable, Hashable, Sendable {
    public let rawValue: Int32

    public init(rawValue: Int32) {
        self.rawValue = rawValue
    }

    public static let kill = DarwinSignal(rawValue: SIGKILL)
}

public final class DarwinProcess: Sendable {
    public struct Configuration: Sendable {
        let user: String
        let executablePath: String
        let arguments: [String]
        let environment: [String: String]
        let workingDirectory: String?
        let standardInput: StandardIO
        let standardOutput: StandardIO
        let standardError: StandardIO
        let startsSession: Bool

        /// Runs `executablePath` as `user` of the data volume's directory, with the groups it lists the user in.
        public init(
            user: String,
            executablePath: String,
            arguments: [String] = [],
            environment: [String: String],
            workingDirectory: String? = nil,
            standardInput: StandardIO = .null,
            standardOutput: StandardIO = .null,
            standardError: StandardIO = .null,
            startsSession: Bool = false
        ) {
            self.user = user
            self.executablePath = executablePath
            self.arguments = arguments
            self.environment = environment
            self.workingDirectory = workingDirectory
            self.standardInput = standardInput
            self.standardOutput = standardOutput
            self.standardError = standardError
            self.startsSession = startsSession
        }
    }

    public enum StandardIO: Sendable {
        case null
        case terminal(DarwinTerminal)
        /// The process receives a duplicate of the descriptor.
        case fileDescriptor(Int32)
    }

    public enum Termination: Hashable, Sendable {
        case exited(Int32)
        case signaled(DarwinSignal)

        init(status: Int32) {
            let signal = status & 0x7F
            self = signal != 0 ? .signaled(DarwinSignal(rawValue: signal)) : .exited((status >> 8) & 0xFF)
        }
    }

    public let id: pid_t
    private let runtime: DarwinRuntime
    private let state: TerminationState<Termination>
    private let terminals: [DarwinTerminal]

    init(runtime: DarwinRuntime, _ configuration: Configuration) async throws {
        let streams = [configuration.standardInput, configuration.standardOutput, configuration.standardError]
        let terminals = streams.compactMap { io -> DarwinTerminal? in
            if case let .terminal(terminal) = io {
                terminal
            } else {
                nil
            }
        }
        let stdio = UnsafeSendable(value: streams.map { io in
            switch io {
            case .null:
                swipterm_darwin_stdio(kind: SWIPTERM_DARWIN_STDIO_NULL, terminal: nil, fd: -1)
            case let .terminal(terminal):
                swipterm_darwin_stdio(kind: SWIPTERM_DARWIN_STDIO_TERMINAL, terminal: terminal.handle, fd: -1)
            case let .fileDescriptor(descriptor):
                swipterm_darwin_stdio(kind: SWIPTERM_DARWIN_STDIO_FD, terminal: nil, fd: descriptor)
            }
        })
        let state = TerminationState<Termination>()
        let context = Unmanaged.passRetained(state)
        let contextPointer = UnsafeSendable(value: context.toOpaque())
        let arguments = [configuration.executablePath] + configuration.arguments
        let environment = configuration.environment.sorted { $0.key < $1.key }.map { "\($0.key)=\($0.value)" }
        do {
            id = try await runtime.withActiveHandleBlocking { container in
                var pid: pid_t = 0
                var message: UnsafeMutablePointer<CChar>?
                let code = withCStringArray(arguments) { argv in
                    withCStringArray(environment) { envp in
                        withOptionalCString(configuration.workingDirectory) { workingDirectory in
                            configuration.user.withCString { user in
                                var options = swipterm_darwin_spawn_options(
                                    user: user,
                                    path: argv[0],
                                    argv: argv,
                                    envp: envp,
                                    working_directory: workingDirectory,
                                    stdio: (stdio.value[0], stdio.value[1], stdio.value[2]),
                                    session: configuration.startsSession,
                                    context: contextPointer.value
                                )
                                return swipterm_darwin_spawn(container, &options, &pid, &message)
                            }
                        }
                    }
                }
                try checkDarwin(code, message: message)
                return pid
            }
        } catch {
            context.release()
            throw error
        }
        self.runtime = runtime
        self.state = state
        self.terminals = terminals
    }

    public var termination: Termination {
        get async {
            await state.wait()
        }
    }

    public func send(_ signal: DarwinSignal) throws(POSIXError) {
        let code = try runtime.withActiveHandle { container in
            swipterm_darwin_signal(container, id, signal.rawValue)
        }
        try checkDarwin(code)
    }
}
