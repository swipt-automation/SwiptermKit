import Foundation
import LibSwipterm

public enum MacCertificateError: LocalizedError, Sendable {
    case authenticationFailed
    case certificateNotFound
    case keychainLocked
    case localNetworkDenied
    case failed(String)

    public var errorDescription: String? {
        switch self {
        case .authenticationFailed:
            "The username or password is incorrect."
        case .certificateNotFound:
            "No matching developer certificate was found."
        case .keychainLocked:
            "The keychain could not be unlocked."
        case .localNetworkDenied:
            "Local network access was denied."
        case let .failed(message):
            message
        }
    }
}

public enum MacCertificateImport {
    public struct Imported: Sendable {
        public let pkcs12: Data
        public let password: String
    }

    public static func fetch(
        host: String,
        port: UInt16 = 22,
        username: String,
        password: String,
        teamIdentifier: String?,
        preferredSHA1Fingerprints: [String]
    ) async throws -> Imported {
        do {
            let result = try await fetchMacCertificate(MacCertificateRequest(
                host: host,
                port: port,
                username: username,
                password: password,
                teamIdentifier: teamIdentifier ?? "",
                preferredSHA1Fingerprints: preferredSHA1Fingerprints
            ))
            if let failure = result?.failure {
                if failure.authenticationFailed {
                    throw MacCertificateError.authenticationFailed
                }
                if failure.certificateNotFound {
                    throw MacCertificateError.certificateNotFound
                }
                if failure.keychainLocked {
                    throw MacCertificateError.keychainLocked
                }
                if failure.localNetworkDenied {
                    throw MacCertificateError.localNetworkDenied
                }
                throw MacCertificateError.failed(failure.message)
            }
            guard let result else {
                throw MacCertificateError.failed("No certificate import result was returned.")
            }
            return Imported(pkcs12: result.pkcs12, password: result.password)
        } catch is CancellationError {
            throw CancellationError()
        } catch let error as MacCertificateError {
            throw error
        } catch let error as LibSwiptermError {
            throw MacCertificateError.failed(error.message)
        }
    }
}
