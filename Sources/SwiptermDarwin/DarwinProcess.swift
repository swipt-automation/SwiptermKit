import Foundation
import LibSwiptermDarwin
import SwiptermSupport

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
        case fileDescriptor(Int32)

        var descriptor: Int32 {
            switch self {
            case .null: -1
            case let .fileDescriptor(fd): fd
            }
        }
    }

    public let id: pid_t
    private let runtime: DarwinRuntime
    private let state = TerminationState()
    private let queue = DispatchQueue(label: "SwiptermDarwin.Process")
    private let source: DispatchSourceProcess

    init(runtime: DarwinRuntime, container: OpaquePointer, _ configuration: Configuration) throws {
        let arguments = [configuration.executablePath] + configuration.arguments
        let environment = configuration.environment.sorted { $0.key < $1.key }.map { "\($0.key)=\($0.value)" }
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
                            stdio: (
                                configuration.standardInput.descriptor,
                                configuration.standardOutput.descriptor,
                                configuration.standardError.descriptor
                            ),
                            session: configuration.startsSession
                        )
                        return swipterm_darwin_spawn(container, &options, &pid, &message)
                    }
                }
            }
        }
        try checkDarwin(code, message: message)
        id = pid
        self.runtime = runtime
        source = DispatchSource.makeProcessSource(identifier: pid, eventMask: .exit, queue: queue)
        source.setEventHandler { [source, state, pid] in
            source.cancel()
            var status: Int32 = 0
            while waitpid(pid, &status, 0) < 0, errno == EINTR {}
            state.exit(ProcessTermination(status: status))
        }
        source.activate()
    }

    public var termination: ProcessTermination {
        get async {
            await state.wait()
        }
    }

    public func send(_ signal: ProcessSignal) throws(POSIXError) {
        let code = queue.sync {
            if source.isCancelled { return ESRCH }
            return kill(id, signal.rawValue) == 0 ? 0 : errno
        }
        try checkDarwin(code)
    }
}
