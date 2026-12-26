import Foundation
import LibSwipterm

public enum HTTPClient {
    public static func data(from url: URL) async throws -> (Data, HTTPURLResponse) {
        try await data(for: URLRequest(url: url))
    }

    public static func data(for request: URLRequest) async throws -> (Data, HTTPURLResponse) {
        let (response, httpResponse) = try await execute(request)
        defer { response.close() }
        let data = try await mappingTimeout { try await response.readAll() }
        return (data, httpResponse)
    }

    public static func download(
        from url: URL,
        to destination: URL,
        progress: @escaping @Sendable (_ bytesWritten: Int64, _ totalBytes: Int64?) -> Void
    ) async throws -> HTTPURLResponse {
        try await download(for: URLRequest(url: url), to: destination, progress: progress)
    }

    public static func download(
        for request: URLRequest,
        to destination: URL,
        digest: String? = nil,
        size: Int64? = nil,
        progress: @escaping @Sendable (_ bytesWritten: Int64, _ totalBytes: Int64?) -> Void
    ) async throws -> HTTPURLResponse {
        try await receive(request) { response in
            try await response.download(destination.path, digest ?? "", size ?? -1, DownloadHandler(onProgress: progress))
        }
    }

    /// Continues a download that failed before. The content received so far stays in a `partial` file next to `destination`.
    ///
    /// Reconnects by itself for as long as every connection receives some content.
    public static func resumeDownload(
        for request: URLRequest,
        to destination: URL,
        digest: String,
        size: Int64,
        progress: @escaping @Sendable (_ bytesWritten: Int64, _ totalBytes: Int64?) -> Void
    ) async throws -> HTTPURLResponse {
        let partial = destination.appendingPathExtension("partial")
        var request = request
        while true {
            let received = Self.size(of: partial)
            // A range has at least one byte, so a complete file receives its last one again.
            request.setValue("bytes=\(min(received, size - 1))-", forHTTPHeaderField: "Range")
            do {
                return try await receive(request) { response in
                    try await response.resume(partial.path, destination.path, digest, size, DownloadHandler(onProgress: progress))
                }
            } catch where (error is LibSwiptermError || error is URLError) && Self.size(of: partial) > received {
                continue
            }
        }
    }

    private static func size(of file: URL) -> Int64 {
        (try? FileManager.default.attributesOfItem(atPath: file.path)[.size] as? Int64) ?? 0
    }

    private static func receive(
        _ request: URLRequest,
        _ transfer: (HTTPResponse) async throws -> Void
    ) async throws -> HTTPURLResponse {
        let (response, httpResponse) = try await execute(request)
        defer { response.close() }
        guard (200 ..< 300).contains(httpResponse.statusCode) else {
            return httpResponse
        }
        do {
            try await mappingTimeout {
                try await transfer(response)
            }
        } catch let error as LibSwiptermError {
            guard let code = POSIXErrorCode(rawValue: response.errorNumber()) else {
                throw error
            }
            throw POSIXError(code, userInfo: [NSLocalizedDescriptionKey: error.message])
        }
        return httpResponse
    }

    private static func execute(_ request: URLRequest) async throws -> (HTTPResponse, HTTPURLResponse) {
        let response = try await mappingTimeout {
            try await executeHTTP(HTTPRequest(
                url: request.url!.absoluteString,
                method: request.httpMethod ?? "",
                headers: (request.allHTTPHeaderFields ?? [:]).map { HTTPHeader(name: $0.key, value: $0.value) }
            ))!
        }
        let httpResponse = HTTPURLResponse(
            url: URL(string: response.url())!,
            statusCode: response.statusCode(),
            httpVersion: nil,
            headerFields: Dictionary(uniqueKeysWithValues: response.headers().map { ($0.name, $0.value) })
        )!
        return (response, httpResponse)
    }

    private static func mappingTimeout<Result>(_ body: () async throws -> Result) async throws -> Result {
        do {
            return try await body()
        } catch let error as LibSwiptermError where error.isDeadlineExceeded {
            throw URLError(.timedOut)
        }
    }
}

private struct DownloadHandler: HTTPDownloadHandler {
    let onProgress: @Sendable (_ bytesWritten: Int64, _ totalBytes: Int64?) -> Void

    func progress(_ written: Int64, _ total: Int64) {
        onProgress(written, total < 0 ? nil : total)
    }
}
