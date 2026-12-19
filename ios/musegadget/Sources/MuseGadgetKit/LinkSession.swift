/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

import Foundation

// MARK: - Constants & Errors

/// Wire limits, paths, and timing defaults for a Muse Link session.
public enum LinkSessionConstants {
    public static let noisePath = "/v1/noise"
    public static let controlPath = "/api/gadget/control"
    public static let gadgetMePath = "/api/gadget/me"
    public static let appID = "musegadget"
    public static let deviceUnpairCommand = "device.unpair"

    public static let maximumWebSocketMessageSize = 128 * 1024
    public static let maxOutboundControlMessageBytes = 256 * 1024
    public static let maxInboundControlMessageBytes = 4 * 1024 * 1024
    public static let maxHTTPResponseBytes = 1024 * 1024
    public static let maxConcurrentInvokes = 4
    public static let maxModelNameBytes = 128
    public static let maxDeviceGuideBytes = 4096

    public static let handshakeTimeoutSeconds: TimeInterval = 20
    public static let pingIntervalSeconds: TimeInterval = 20
    public static let pongTimeoutSeconds: TimeInterval = 20
    public static let requestTimeoutSeconds: TimeInterval = 60
    public static let unpairAckFlushDelaySeconds: TimeInterval = 0.25
    public static let maxRedirects = 5

    /// Management commands that must stay unadvertised in `link.register`.
    internal static let unadvertisedManagementCommands: Set<String> = [
        "device.unpair",
        "device.list_vms",
        "device.set_vm",
        "device.reset_vm",
        "device.set_wifi",
        "device.set_auth",
    ]
}

/// Errors raised by `WebSocketTransport` implementations.
public enum WebSocketTransportError: Error, Equatable, Sendable {
    case invalidURL(String)
    case upgradeRejected(statusCode: Int)
    case timeout
    case closed
    case closedWithCode(Int)
    case textFrameNotAllowed
    case sendFailed(String)
    case receiveFailed(String)
}

/// Errors raised by `LinkSession` framing, validation, or request operations.
public enum LinkSessionError: Error, Equatable, Sendable {
    case invalidDescriptor(String)
    case sessionAlreadyUsed
    case sessionClosed
    case pairingOwnershipLost
    case controlMessageTooLarge(Int)
    case inboundControlMessageTooLarge(UInt32)
    case registrationRejected
    case registrationTimeout
    case requestTimeout
    case responseTooLarge
    case invalidResponseFrame(String)
    case streamReset(String)
}

/// Binary or text frame delivered by a `WebSocketTransport`.
public enum WebSocketMessage: Equatable, Sendable {
    case binary(Data)
    case text(String)
}

/// Abstract bidirectional WebSocket transport used by `LinkSession`.
public protocol WebSocketTransport: Sendable {
    func send(_ data: Data) async throws
    func receive() async throws -> WebSocketMessage
    func close() async
}

/// Factory closure that opens a `WebSocketTransport` to the given URL with HTTP headers.
public typealias WebSocketConnector = @Sendable (URL, [String: String]) async throws -> any WebSocketTransport

/// Buffered HTTP response received over a Noise stream.
public struct NoiseHTTPResponse: Equatable, Sendable {
    public let status: Int32
    public let body: Data

    public var isOK: Bool {
        (200..<300).contains(status)
    }

    public init(status: Int32, body: Data) {
        self.status = status
        self.body = body
    }
}

// MARK: - Concurrency Primitives

/// Non-reentrant FIFO async mutex that serializes Noise encryption and WebSocket sends.
public final class AsyncMutex: @unchecked Sendable {
    private let stateLock = NSLock()
    private var locked = false
    private var waiters: [CheckedContinuation<Void, Never>] = []

    public init() {}

    /// Acquires the mutex in FIFO order.
    public func lock() async {
        let acquiredImmediately: Bool = stateLock.withLock {
            if !locked {
                locked = true
                return true
            }
            return false
        }
        if acquiredImmediately {
            return
        }
        await withCheckedContinuation { continuation in
            let resumeImmediately: Bool = stateLock.withLock {
                if !locked {
                    locked = true
                    return true
                }
                waiters.append(continuation)
                return false
            }
            if resumeImmediately {
                continuation.resume()
            }
        }
    }

    /// Releases the mutex and resumes the next waiting task, if any.
    public func unlock() {
        let next: CheckedContinuation<Void, Never>? = stateLock.withLock {
            if !waiters.isEmpty {
                return waiters.removeFirst()
            }
            locked = false
            return nil
        }
        next?.resume()
    }

    /// Executes an async throwing operation while holding the mutex.
    public func withLock<T>(_ operation: () async throws -> T) async rethrows -> T {
        await lock()
        defer { unlock() }
        return try await operation()
    }
}

/// Async counting semaphore used to bound concurrent `link.invoke` executions.
public final class AsyncSemaphore: @unchecked Sendable {
    private let stateLock = NSLock()
    private var permits: Int
    private var waiters: [CheckedContinuation<Void, Never>] = []

    public init(value: Int) {
        self.permits = max(1, value)
    }

    /// Acquires one permit, suspending until a permit becomes available.
    public func acquire() async {
        let acquiredImmediately: Bool = stateLock.withLock {
            if permits > 0 {
                permits -= 1
                return true
            }
            return false
        }
        if acquiredImmediately {
            return
        }
        await withCheckedContinuation { continuation in
            let resumeImmediately: Bool = stateLock.withLock {
                if permits > 0 {
                    permits -= 1
                    return true
                }
                waiters.append(continuation)
                return false
            }
            if resumeImmediately {
                continuation.resume()
            }
        }
    }

    /// Releases one permit and wakes the next queued waiter, if any.
    public func release() {
        let next: CheckedContinuation<Void, Never>? = stateLock.withLock {
            if !waiters.isEmpty {
                return waiters.removeFirst()
            }
            permits += 1
            return nil
        }
        next?.resume()
    }
}

// MARK: - Control Stream Framing

/// Encodes and decodes little-endian UInt32 length-prefixed JSON control stream messages.
public enum ControlMessageCodec {
    /// Encodes a JSON object into a length-prefixed frame and enforces the 256 KiB outbound limit.
    public static func encode(_ message: [String: JSONValue]) throws -> Data {
        let foundation = JSONValue.object(message).toFoundationObject()
        let jsonData = try JSONSerialization.data(withJSONObject: foundation, options: [])
        let totalLength = 4 + jsonData.count
        guard totalLength <= LinkSessionConstants.maxOutboundControlMessageBytes else {
            throw LinkSessionError.controlMessageTooLarge(totalLength)
        }
        var out = Data()
        out.reserveCapacity(totalLength)
        var leLength = UInt32(jsonData.count).littleEndian
        withUnsafeBytes(of: &leLength) { out.append(contentsOf: $0) }
        out.append(jsonData)
        return out
    }
}

/// Incremental decoder for little-endian UInt32 length-prefixed JSON control stream messages.
public final class ControlMessageDecoder: @unchecked Sendable {
    private var buffer = Data()
    private let logger: any GadgetLogger

    public init(logger: any GadgetLogger = DefaultGadgetLogger()) {
        self.logger = logger
    }

    /// Appends inbound bytes and returns all complete JSON object messages found.
    public func feed(_ chunk: Data) throws -> [[String: JSONValue]] {
        if !chunk.isEmpty {
            buffer.append(chunk)
        }
        var messages: [[String: JSONValue]] = []

        while buffer.count >= 4 {
            let start = buffer.startIndex
            let b0 = UInt32(buffer[start])
            let b1 = UInt32(buffer[buffer.index(start, offsetBy: 1)])
            let b2 = UInt32(buffer[buffer.index(start, offsetBy: 2)])
            let b3 = UInt32(buffer[buffer.index(start, offsetBy: 3)])
            let length = b0 | (b1 << 8) | (b2 << 16) | (b3 << 24)

            guard length <= UInt32(LinkSessionConstants.maxInboundControlMessageBytes) else {
                throw LinkSessionError.inboundControlMessageTooLarge(length)
            }

            let frameLength = 4 + Int(length)
            guard buffer.count >= frameLength else {
                break
            }

            let payloadStart = buffer.index(start, offsetBy: 4)
            let payloadEnd = buffer.index(start, offsetBy: frameLength)
            let payload = Data(buffer[payloadStart..<payloadEnd])
            buffer.removeFirst(frameLength)

            if payload.isEmpty {
                // Zero-length frame is a keepalive.
                continue
            }

            do {
                let foundation = try JSONSerialization.jsonObject(with: payload, options: [])
                if let value = JSONValue(foundationObject: foundation),
                   case .object(let dict) = value {
                    messages.append(dict)
                }
            } catch {
                logger.warning("link", "Dropping malformed control message (\(length) bytes)")
            }
        }
        return messages
    }
}

// MARK: - URLSessionWebSocketTransport

/// Internal delegate bridge that tracks WebSocket upgrade status, remote closure, redirects, and TLS challenges.
internal final class URLSessionWebSocketBridgeDelegate: NSObject, URLSessionWebSocketDelegate, URLSessionTaskDelegate, URLSessionDelegate, @unchecked Sendable {
    private let lock = NSLock()
    private let originURL: URL
    private let tlsDelegate: URLSessionDelegate?
    private var redirectsFollowed = 0
    private var openContinuation: CheckedContinuation<Void, Error>?
    private var openResult: Result<Void, Error>?
    private var terminalError: Error?
    private var remoteClosed = false
    private var remoteCloseCode: Int?
    private var onRemoteCloseHandler: (@Sendable () -> Void)?

    init(originURL: URL, tlsDelegate: URLSessionDelegate?) {
        self.originURL = originURL
        self.tlsDelegate = tlsDelegate
    }

    func setOnRemoteClose(_ handler: (@Sendable () -> Void)?) {
        let alreadyClosed: Bool = lock.withLock {
            onRemoteCloseHandler = handler
            return remoteClosed
        }
        if alreadyClosed {
            handler?()
        }
    }

    var isRemoteClosed: Bool {
        lock.withLock { remoteClosed }
    }

    var recordedCloseCode: Int? {
        lock.withLock { remoteCloseCode }
    }

    func markRemoteClosed(closeCode: Int? = nil, error: Error? = nil) {
        let handler: (@Sendable () -> Void)? = lock.withLock {
            let wasClosed = remoteClosed
            remoteClosed = true
            if let closeCode, remoteCloseCode == nil {
                remoteCloseCode = closeCode
            }
            if let error, terminalError == nil {
                terminalError = error
            } else if let closeCode, terminalError == nil {
                terminalError = WebSocketTransportError.closedWithCode(closeCode)
            }
            return wasClosed ? nil : onRemoteCloseHandler
        }
        handler?()
    }

    func waitForOpen() async throws {
        try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { continuation in
                let existing: Result<Void, Error>? = lock.withLock {
                    if let result = openResult {
                        return result
                    }
                    openContinuation = continuation
                    return nil
                }
                if let existing {
                    continuation.resume(with: existing)
                }
            }
        } onCancel: {
            failOpen(with: CancellationError())
        }
    }

    func failOpen(with error: Error) {
        let continuation: CheckedContinuation<Void, Error>? = lock.withLock {
            if terminalError == nil {
                terminalError = error
            }
            guard openResult == nil else { return nil }
            openResult = .failure(error)
            let cont = openContinuation
            openContinuation = nil
            return cont
        }
        continuation?.resume(throwing: error)
    }

    var recordedTerminalError: Error? {
        lock.withLock { terminalError }
    }

    /// Extracts HTTP 401/403 upgrade rejection from a completed WebSocket task response.
    internal static func extractUpgradeError(response: URLResponse?, error: Error?) -> Error {
        if let httpResponse = response as? HTTPURLResponse {
            let code = httpResponse.statusCode
            if code == 401 || code == 403 {
                return WebSocketTransportError.upgradeRejected(statusCode: code)
            }
            if code >= 300 {
                return WebSocketTransportError.upgradeRejected(statusCode: code)
            }
        }
        if let error {
            return WebSocketTransportError.receiveFailed(error.localizedDescription)
        }
        return WebSocketTransportError.closed
    }

    func urlSession(
        _ session: URLSession,
        webSocketTask: URLSessionWebSocketTask,
        didOpenWithProtocol protocol: String?
    ) {
        let continuation: CheckedContinuation<Void, Error>? = lock.withLock {
            guard openResult == nil else { return nil }
            openResult = .success(())
            let cont = openContinuation
            openContinuation = nil
            return cont
        }
        continuation?.resume()
    }

    func urlSession(
        _ session: URLSession,
        webSocketTask: URLSessionWebSocketTask,
        didCloseWith closeCode: URLSessionWebSocketTask.CloseCode,
        reason: Data?
    ) {
        let code = closeCode.rawValue
        let err = WebSocketTransportError.closedWithCode(code)
        markRemoteClosed(closeCode: code, error: err)
        failOpen(with: err)
    }

    func urlSession(
        _ session: URLSession,
        task: URLSessionTask,
        didCompleteWithError error: Error?
    ) {
        let mapped = Self.extractUpgradeError(response: task.response, error: error)
        markRemoteClosed(error: mapped)
        failOpen(with: mapped)
    }

    func urlSession(
        _ session: URLSession,
        task: URLSessionTask,
        willPerformHTTPRedirection response: HTTPURLResponse,
        newRequest request: URLRequest,
        completionHandler: @escaping (URLRequest?) -> Void
    ) {
        guard let targetURL = request.url, ServerHosts.sameOrigin(originURL, targetURL) else {
            completionHandler(nil)
            return
        }
        let allowed: Bool = lock.withLock {
            guard redirectsFollowed < LinkSessionConstants.maxRedirects else {
                return false
            }
            redirectsFollowed += 1
            return true
        }
        completionHandler(allowed ? request : nil)
    }

    func urlSession(
        _ session: URLSession,
        didReceive challenge: URLAuthenticationChallenge,
        completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void
    ) {
        if let tlsDelegate,
           tlsDelegate.responds(to: #selector(URLSessionDelegate.urlSession(_:didReceive:completionHandler:))) {
            tlsDelegate.urlSession?(session, didReceive: challenge, completionHandler: completionHandler)
            return
        }
        completionHandler(.performDefaultHandling, nil)
    }
}

/// `URLSessionWebSocketTask` transport with strict message size, upgrade status, TLS hook, and ping/pong watchdog.
public final class URLSessionWebSocketTransport: WebSocketTransport, @unchecked Sendable {
    private let session: URLSession
    private let task: URLSessionWebSocketTask
    private let delegate: URLSessionWebSocketBridgeDelegate
    private let stateLock = NSLock()
    private var closed = false
    private var pingTask: Task<Void, Never>?

    private init(
        session: URLSession,
        task: URLSessionWebSocketTask,
        delegate: URLSessionWebSocketBridgeDelegate
    ) {
        self.session = session
        self.task = task
        self.delegate = delegate
    }

    /// Opens an authenticated WebSocket connection with handshake timeout and periodic ping/pong monitoring.
    public static func connect(
        url: URL,
        headers: [String: String],
        tlsDelegate: URLSessionDelegate? = nil,
        openTimeout: TimeInterval = LinkSessionConstants.handshakeTimeoutSeconds,
        pingInterval: TimeInterval = LinkSessionConstants.pingIntervalSeconds,
        pongTimeout: TimeInterval = LinkSessionConstants.pongTimeoutSeconds,
        maximumMessageSize: Int = LinkSessionConstants.maximumWebSocketMessageSize
    ) async throws -> URLSessionWebSocketTransport {
        var request = URLRequest(url: url)
        for (key, value) in headers {
            request.setValue(value, forHTTPHeaderField: key)
        }
        if request.value(forHTTPHeaderField: "User-Agent") == nil {
            request.setValue(
                "musegadget/\(MuseGadgetConstants.sdkVersion) (iOS)",
                forHTTPHeaderField: "User-Agent"
            )
        }

        let configuration = URLSessionConfiguration.ephemeral
        configuration.waitsForConnectivity = false
        configuration.httpShouldSetCookies = false
        configuration.urlCache = nil

        let bridge = URLSessionWebSocketBridgeDelegate(originURL: url, tlsDelegate: tlsDelegate)
        let session = URLSession(configuration: configuration, delegate: bridge, delegateQueue: nil)
        let wsTask = session.webSocketTask(with: request)
        wsTask.maximumMessageSize = maximumMessageSize
        wsTask.resume()

        let transport = URLSessionWebSocketTransport(
            session: session,
            task: wsTask,
            delegate: bridge
        )
        bridge.setOnRemoteClose { [weak transport] in
            transport?.cancelPingLoop()
        }

        do {
            try await withDeadline(seconds: openTimeout, timeoutError: WebSocketTransportError.timeout) {
                try await bridge.waitForOpen()
            }
        } catch {
            await transport.close()
            throw error
        }

        transport.startPingLoop(pingInterval: pingInterval, pongTimeout: pongTimeout)
        return transport
    }

    public func send(_ data: Data) async throws {
        let isClosed = stateLock.withLock { closed } || delegate.isRemoteClosed
        guard !isClosed else {
            throw delegate.recordedTerminalError ?? WebSocketTransportError.closed
        }
        try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Void, Error>) in
            task.send(.data(data)) { [weak self] error in
                if let error {
                    self?.delegate.markRemoteClosed(error: WebSocketTransportError.sendFailed(error.localizedDescription))
                    continuation.resume(throwing: WebSocketTransportError.sendFailed(error.localizedDescription))
                } else {
                    continuation.resume()
                }
            }
        }
    }

    public func receive() async throws -> WebSocketMessage {
        let isClosed = stateLock.withLock { closed }
        guard !isClosed else {
            throw delegate.recordedTerminalError ?? WebSocketTransportError.closed
        }
        return try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<WebSocketMessage, Error>) in
            task.receive { [weak self] result in
                switch result {
                case .success(let message):
                    switch message {
                    case .data(let data):
                        continuation.resume(returning: .binary(data))
                    case .string(let text):
                        continuation.resume(returning: .text(text))
                    @unknown default:
                        continuation.resume(throwing: WebSocketTransportError.receiveFailed("unsupported frame"))
                    }
                case .failure(let error):
                    let mapped = WebSocketTransportError.receiveFailed(error.localizedDescription)
                    self?.delegate.markRemoteClosed(error: mapped)
                    if let recorded = self?.delegate.recordedTerminalError {
                        continuation.resume(throwing: recorded)
                    } else {
                        continuation.resume(throwing: mapped)
                    }
                }
            }
        }
    }

    public func close() async {
        let taskToCancel: Task<Void, Never>? = stateLock.withLock {
            guard !closed else { return nil }
            closed = true
            let current = pingTask
            pingTask = nil
            return current
        }
        taskToCancel?.cancel()
        delegate.setOnRemoteClose(nil)
        delegate.failOpen(with: WebSocketTransportError.closed)
        // Avoid queueing a WebSocket Close frame write when the peer or socket already failed.
        if delegate.isRemoteClosed {
            task.cancel()
        } else {
            task.cancel(with: .normalClosure, reason: nil)
        }
        session.invalidateAndCancel()
    }

    private func cancelPingLoop() {
        let taskToCancel: Task<Void, Never>? = stateLock.withLock {
            let current = pingTask
            pingTask = nil
            return current
        }
        taskToCancel?.cancel()
    }

    private func startPingLoop(pingInterval: TimeInterval, pongTimeout: TimeInterval) {
        guard pingInterval > 0, !delegate.isRemoteClosed else { return }
        let loop = Task { [weak self] in
            while !Task.isCancelled {
                let sleepNanos = UInt64(max(0.001, pingInterval) * 1_000_000_000)
                try? await Task.sleep(nanoseconds: sleepNanos)
                if Task.isCancelled { return }
                guard let self else { return }
                let isClosed = self.stateLock.withLock { self.closed } || self.delegate.isRemoteClosed
                if isClosed { return }

                do {
                    try await withDeadline(seconds: pongTimeout, timeoutError: WebSocketTransportError.timeout) {
                        try await withTaskCancellationHandler {
                            try await self.sendSinglePing()
                        } onCancel: {
                            self.delegate.markRemoteClosed(error: WebSocketTransportError.timeout)
                            self.task.cancel()
                        }
                    }
                } catch {
                    self.delegate.markRemoteClosed(error: error)
                    await self.close()
                    return
                }
            }
        }
        stateLock.withLock {
            if !closed && !delegate.isRemoteClosed {
                pingTask = loop
            } else {
                loop.cancel()
            }
        }
    }

    private func sendSinglePing() async throws {
        guard !delegate.isRemoteClosed else {
            throw WebSocketTransportError.closed
        }
        try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Void, Error>) in
            task.sendPing { [weak self] error in
                if let error {
                    let mapped = WebSocketTransportError.sendFailed(error.localizedDescription)
                    self?.delegate.markRemoteClosed(error: mapped)
                    continuation.resume(throwing: mapped)
                } else {
                    continuation.resume()
                }
            }
        }
    }
}

// MARK: - Deadline Helper

/// Runs an async operation and fails with `timeoutError` when `seconds` elapses first.
internal func withDeadline<T: Sendable>(
    seconds: TimeInterval,
    timeoutError: Error,
    operation: @escaping @Sendable () async throws -> T
) async throws -> T {
    try await withThrowingTaskGroup(of: T.self) { group in
        group.addTask {
            try await operation()
        }
        group.addTask {
            let nanos = UInt64(max(0.001, seconds) * 1_000_000_000)
            try await Task.sleep(nanoseconds: nanos)
            throw timeoutError
        }
        guard let result = try await group.next() else {
            throw timeoutError
        }
        group.cancelAll()
        return result
    }
}

// MARK: - Pending Request Tracker

private final class PendingNoiseRequest: @unchecked Sendable {
    private let lock = NSLock()
    private var status: Int32 = 0
    private var body = Data()
    private var completed = false
    private var continuation: CheckedContinuation<NoiseHTTPResponse, Error>?
    private var pendingResult: Result<NoiseHTTPResponse, Error>?

    func wait() async throws -> NoiseHTTPResponse {
        try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { continuation in
                let existing: Result<NoiseHTTPResponse, Error>? = lock.withLock {
                    if let pendingResult {
                        return pendingResult
                    }
                    self.continuation = continuation
                    return nil
                }
                if let existing {
                    continuation.resume(with: existing)
                }
            }
        } onCancel: {
            fail(CancellationError())
        }
    }

    func fail(_ error: Error) {
        finish(.failure(error))
    }

    func handleFrame(_ frame: DecryptedFrame) {
        let outcome: Result<NoiseHTTPResponse, Error>? = lock.withLock {
            guard !completed else { return nil }
            switch frame.payload {
            case .reset(let reset):
                return .failure(LinkSessionError.streamReset(reset.reason))
            case .response(let response):
                guard status == 0, (100...599).contains(response.status) else {
                    return .failure(LinkSessionError.invalidResponseFrame("invalid or duplicate response head"))
                }
                status = response.status
                return appendLocked(data: response.body, ended: response.endBody)
            case .bodyChunk(let chunk):
                guard status != 0 else {
                    return .failure(LinkSessionError.invalidResponseFrame("response body before head"))
                }
                return appendLocked(data: chunk.data, ended: chunk.endBody)
            }
        }
        if let outcome {
            finish(outcome)
        }
    }

    private func appendLocked(data: Data, ended: Bool) -> Result<NoiseHTTPResponse, Error>? {
        let (nextSize, overflow) = body.count.addingReportingOverflow(data.count)
        guard !overflow, nextSize <= LinkSessionConstants.maxHTTPResponseBytes else {
            return .failure(LinkSessionError.responseTooLarge)
        }
        if !data.isEmpty {
            body.append(data)
        }
        if ended {
            return .success(NoiseHTTPResponse(status: status, body: body))
        }
        return nil
    }

    private func finish(_ result: Result<NoiseHTTPResponse, Error>) {
        let cont: CheckedContinuation<NoiseHTTPResponse, Error>? = lock.withLock {
            guard !completed else { return nil }
            completed = true
            pendingResult = result
            let saved = continuation
            continuation = nil
            return saved
        }
        cont?.resume(with: result)
    }
}

// MARK: - LinkSession

/// Manages one encrypted Noise XX WebSocket session and control stream with a Muse VM.
public final class LinkSession: @unchecked Sendable {
    public let sessionID: String

    private let noiseHost: String
    private let vmID: String
    private let vmAuthToken: String
    private let device: DeviceDescriptor
    private let commandHandler: (any GadgetCommandHandler)?
    private let invokeSlots: AsyncSemaphore
    private let ownerGuard: (@Sendable () -> Bool)?
    private let tlsDelegate: URLSessionDelegate?
    private let connector: WebSocketConnector?
    private let logger: any GadgetLogger
    private let handshakeTimeout: TimeInterval
    private let pingInterval: TimeInterval
    private let pongTimeout: TimeInterval
    private let unpairAckFlushDelay: TimeInterval
    private let onMuseName: (@Sendable (String) -> Void)?
    private let onRemoteUnpair: (@Sendable () async -> Bool)?

    private let sendMutex = AsyncMutex()
    private let stateLock = NSLock()

    private weak var delegateStorage: (any LinkSessionDelegate)?
    private var stateStorage: LinkSessionState = .disconnected
    private var museNameStorage: String?
    private var registeredAtStorage: TimeInterval?

    private var used = false
    private var closed = false
    private var running = false
    private var stopRequested = false
    private var remoteUnpairStarted = false
    private var remoteUnpaired = false

    private var transport: (any WebSocketTransport)?
    private var noiseTransport: NoiseTransport?
    private var controlStreamID: Int64 = 0
    private var registerID = ""

    private var pendingRequests: [Int64: PendingNoiseRequest] = [:]
    private var childTasks: [UUID: Task<Void, Never>] = [:]
    private var activePhaseTask: Task<Void, Never>?
    private var readTask: Task<ControlOutcome, Never>?

    private var registrationResult: Result<Void, Error>?
    private var registrationWaiters: [UUID: CheckedContinuation<Void, Error>] = [:]

    /// Creates a new single-use Link session.
    public init(
        sessionID: String = UUID().uuidString,
        noiseHost: String,
        vmID: String,
        vmAuthToken: String,
        device: DeviceDescriptor,
        commandHandler: (any GadgetCommandHandler)? = nil,
        invokeSlots: AsyncSemaphore? = nil,
        ownerGuard: (@Sendable () -> Bool)? = nil,
        tlsDelegate: URLSessionDelegate? = nil,
        connector: WebSocketConnector? = nil,
        delegate: (any LinkSessionDelegate)? = nil,
        logger: any GadgetLogger = DefaultGadgetLogger(),
        handshakeTimeout: TimeInterval = LinkSessionConstants.handshakeTimeoutSeconds,
        pingInterval: TimeInterval = LinkSessionConstants.pingIntervalSeconds,
        pongTimeout: TimeInterval = LinkSessionConstants.pongTimeoutSeconds,
        unpairAckFlushDelay: TimeInterval = LinkSessionConstants.unpairAckFlushDelaySeconds,
        onMuseName: (@Sendable (String) -> Void)? = nil,
        onRemoteUnpair: (@Sendable () async -> Bool)? = nil
    ) {
        self.sessionID = sessionID
        self.noiseHost = noiseHost
        self.vmID = vmID
        self.vmAuthToken = vmAuthToken
        self.device = device
        self.commandHandler = commandHandler
        self.invokeSlots = invokeSlots ?? AsyncSemaphore(value: LinkSessionConstants.maxConcurrentInvokes)
        self.ownerGuard = ownerGuard
        self.tlsDelegate = tlsDelegate
        self.connector = connector
        self.delegateStorage = delegate
        self.logger = logger
        self.handshakeTimeout = handshakeTimeout
        self.pingInterval = pingInterval
        self.pongTimeout = pongTimeout
        self.unpairAckFlushDelay = unpairAckFlushDelay
        self.onMuseName = onMuseName
        self.onRemoteUnpair = onRemoteUnpair
    }

    /// Delegate receiving lifecycle state updates, control events, and terminal outcomes.
    public var delegate: (any LinkSessionDelegate)? {
        get { stateLock.withLock { delegateStorage } }
        set { stateLock.withLock { delegateStorage = newValue } }
    }

    /// Current session lifecycle state.
    public var state: LinkSessionState {
        stateLock.withLock { stateStorage }
    }

    /// Muse display name read from `GET /api/gadget/me`, or nil until loaded.
    public var museName: String? {
        stateLock.withLock { museNameStorage }
    }

    /// Monotonic uptime timestamp recorded when `link.register` succeeded.
    public var registeredAt: TimeInterval? {
        stateLock.withLock { registeredAtStorage }
    }

    /// Returns true while the session's pairing owner remains active.
    public var isOwned: Bool {
        ownerGuard?() ?? true
    }

    /// Encodes a URI component matching JavaScript `encodeURIComponent` (`A-Za-z0-9-_.!~*'()`).
    public static func encodeURIComponent(_ value: String) -> String {
        var output = ""
        output.reserveCapacity(value.utf8.count)
        for byte in value.utf8 {
            if isURIComponentUnreserved(byte) {
                output.unicodeScalars.append(UnicodeScalar(byte))
            } else {
                output.append(String(format: "%%%02X", byte))
            }
        }
        return output
    }

    /// Builds the Noise ingress WebSocket URL `wss://<noise_host>/v1/noise?vm_id=<encoded>`.
    public static func buildNoiseURL(noiseHost: String, vmID: String) throws -> URL {
        let host = noiseHost.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !host.isEmpty,
              !host.contains("/"),
              !host.contains("?"),
              !host.contains("#"),
              !host.contains("@"),
              !host.contains(" ")
        else {
            throw WebSocketTransportError.invalidURL(noiseHost)
        }
        let encodedVM = encodeURIComponent(vmID)
        let raw = "wss://\(host)\(LinkSessionConstants.noisePath)?vm_id=\(encodedVM)"
        guard let url = URL(string: raw) else {
            throw WebSocketTransportError.invalidURL(raw)
        }
        return url
    }

    /// Validates `DeviceDescriptor` fields against `protocols/DEVICE.md`.
    public static func validateDeviceDescriptor(_ device: DeviceDescriptor) throws {
        let modelIDBytes = Array(device.modelID.utf8)
        guard (1...64).contains(modelIDBytes.count),
              modelIDBytes.allSatisfy({ ($0 >= 0x61 && $0 <= 0x7A) || ($0 >= 0x30 && $0 <= 0x39) || $0 == 0x2D })
        else {
            throw LinkSessionError.invalidDescriptor(
                "model_id must be 1 to 64 lowercase letters, digits, and hyphens"
            )
        }

        let modelNameBytes = Array(device.modelName.utf8)
        guard (1...LinkSessionConstants.maxModelNameBytes).contains(modelNameBytes.count),
              modelNameBytes.allSatisfy({ $0 >= 0x20 && $0 <= 0x7E && $0 != 0x22 && $0 != 0x5C })
        else {
            throw LinkSessionError.invalidDescriptor(
                "model_name must be 1 to 128 printable ASCII characters without quote or backslash"
            )
        }

        if let guide = device.guide {
            let size = guide.utf8.count
            guard (1...LinkSessionConstants.maxDeviceGuideBytes).contains(size) else {
                throw LinkSessionError.invalidDescriptor(
                    "device guide must be 1 to \(LinkSessionConstants.maxDeviceGuideBytes) UTF-8 bytes"
                )
            }
        }
    }

    // MARK: - Run & Stop

    /// Runs the Link session until it ends or `stop()` is called, returning the terminal outcome.
    public func run() async -> ControlOutcome {
        let canStart: Bool = stateLock.withLock {
            guard !used else { return false }
            used = true
            return true
        }
        guard canStart else {
            logger.error("link", "LinkSession cannot run more than once")
            return .stopped
        }

        var outcome: ControlOutcome = .closed
        defer {
            // Final state and delegate notifications run after cleanup completes in runBody.
            notifyEnded(outcome)
        }

        do {
            try Self.validateDeviceDescriptor(device)
        } catch {
            logger.error("link", "Invalid device descriptor: \(error)")
            outcome = .closed
            await cleanup()
            return outcome
        }

        if isStopRequested() {
            outcome = .stopped
            await cleanup()
            return outcome
        }

        let ws: any WebSocketTransport
        do {
            transitionState(.connecting)
            ws = try await openWebSocket()
            stateLock.withLock {
                transport = ws
            }
        } catch let error as WebSocketTransportError {
            if case .upgradeRejected(let statusCode) = error {
                logger.warning("link", "VM refused WebSocket upgrade: HTTP \(statusCode)")
                if statusCode == 401 {
                    outcome = .authRejected
                } else if statusCode == 403 {
                    outcome = .forbidden
                } else {
                    outcome = .closed
                }
            } else {
                logger.warning("link", "WebSocket open failed: \(error)")
                outcome = isStopRequested() ? .stopped : .closed
            }
            await cleanup()
            return outcome
        } catch {
            logger.warning("link", "WebSocket open failed: \(error)")
            outcome = isStopRequested() ? .stopped : .closed
            await cleanup()
            return outcome
        }

        if isStopRequested() {
            outcome = .stopped
            await cleanup()
            return outcome
        }

        do {
            transitionState(.handshaking)
            let timeout = handshakeTimeout
            let established = try await runCancellablePhase {
                try await withDeadline(
                    seconds: timeout,
                    timeoutError: WebSocketTransportError.timeout
                ) {
                    try await withTaskCancellationHandler {
                        try await Self.performNoiseHandshake(ws: ws)
                    } onCancel: {
                        Task {
                            await ws.close()
                        }
                    }
                }
            }
            stateLock.withLock {
                noiseTransport = established
                running = true
            }
            logger.info("link", "Noise XX session established")
        } catch {
            logger.warning("link", "Noise XX handshake failed: \(error)")
            outcome = isStopRequested() ? .stopped : .closed
            await cleanup()
            return outcome
        }

        if isStopRequested() {
            outcome = .stopped
            await cleanup()
            return outcome
        }

        do {
            transitionState(.registering)
            try await openControlStreamAndRegister()
        } catch {
            logger.warning("link", "Control stream setup failed: \(error)")
            outcome = isStopRequested() ? .stopped : .closed
            await cleanup()
            return outcome
        }

        let loopTask = Task<ControlOutcome, Never> {
            await self.receiveLoop(ws: ws)
        }
        stateLock.withLock {
            readTask = loopTask
        }

        outcome = await loopTask.value
        if isRemoteUnpaired() {
            outcome = .unpaired
        } else if isStopRequested() && outcome == .closed {
            outcome = .stopped
        }
        await cleanup()
        return outcome
    }

    /// Requests immediate shutdown of the session.
    public func stop() {
        let (ws, reader, phaseTask): ((any WebSocketTransport)?, Task<ControlOutcome, Never>?, Task<Void, Never>?) = stateLock.withLock {
            if stopRequested {
                return (nil, nil, nil)
            }
            stopRequested = true
            closed = true
            running = false
            return (transport, readTask, activePhaseTask)
        }
        transitionState(.stopping)
        phaseTask?.cancel()
        reader?.cancel()
        if let ws {
            Task {
                await ws.close()
            }
        }
    }

    /// Waits until `link.register` receives an acknowledgment or the session ends.
    public func waitRegistered(timeout: TimeInterval = LinkSessionConstants.handshakeTimeoutSeconds) async throws {
        try await withDeadline(seconds: timeout, timeoutError: LinkSessionError.registrationTimeout) {
            let waiterID = UUID()
            try await withTaskCancellationHandler {
                try await withCheckedThrowingContinuation { continuation in
                    let existing: Result<Void, Error>? = self.stateLock.withLock {
                        if let result = self.registrationResult {
                            return result
                        }
                        self.registrationWaiters[waiterID] = continuation
                        return nil
                    }
                    if let existing {
                        continuation.resume(with: existing)
                    }
                }
            } onCancel: {
                let cancelled: CheckedContinuation<Void, Error>? = self.stateLock.withLock {
                    self.registrationWaiters.removeValue(forKey: waiterID)
                }
                cancelled?.resume(throwing: CancellationError())
            }
        }
    }

    // MARK: - Control & HTTP Requests

    /// Sends one JSON message over the active control stream using the serialized send lock.
    public func sendControlMessage(_ message: [String: JSONValue]) async throws {
        let encoded = try ControlMessageCodec.encode(message)
        let streamID = stateLock.withLock { controlStreamID }
        guard streamID != 0 else {
            throw LinkSessionError.sessionClosed
        }
        _ = try await sendEncrypted { transport in
            try transport.encryptBodyChunk(
                streamID: streamID,
                data: encoded,
                service: .gadget,
                endBody: false
            )
        }
    }

    /// Queries `GET /api/gadget/me` over `ServiceType.gadget` and returns the Muse display name.
    @discardableResult
    public func fetchMuseName(timeout: TimeInterval = LinkSessionConstants.requestTimeoutSeconds) async -> String? {
        let headers = Self.defaultHTTPHeaders()
        let reply: NoiseHTTPResponse
        do {
            reply = try await request(
                method: "GET",
                path: LinkSessionConstants.gadgetMePath,
                body: Data(),
                headers: headers,
                service: .gadget,
                timeout: timeout
            )
        } catch {
            logger.warning("link", "Could not read Muse name: \(type(of: error))")
            return nil
        }

        guard reply.isOK else {
            logger.warning("link", "Could not read Muse name: HTTP \(reply.status)")
            return nil
        }

        guard let foundation = try? JSONSerialization.jsonObject(with: reply.body, options: []),
              let json = JSONValue(foundationObject: foundation),
              let root = json.objectValue,
              let result = root["result"]?.objectValue,
              let name = result["muse_name"]?.stringValue,
              !name.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        else {
            logger.warning("link", "VM reply contained no Muse name")
            return nil
        }

        stateLock.withLock {
            museNameStorage = name
        }
        logger.info("link", "Connected Muse name: \(Self.printable(name))")
        onMuseName?(name)
        return name
    }

    /// Sends one buffered HTTP-over-Noise request and awaits its complete response.
    public func request(
        method: String,
        path: String,
        body: Data = Data(),
        headers: [NoiseHeader] = [],
        service: ServiceType = .daemon,
        timeout: TimeInterval = LinkSessionConstants.requestTimeoutSeconds
    ) async throws -> NoiseHTTPResponse {
        let pending = PendingNoiseRequest()
        var assignedStreamID: Int64?

        do {
            let encrypted: EncryptedFrames = try await sendEncrypted { transport in
                let result = try transport.encryptHTTPRequest(
                    method: method,
                    path: path,
                    body: body,
                    service: service,
                    headers: headers
                )
                assignedStreamID = result.streamID
                self.stateLock.withLock {
                    self.pendingRequests[result.streamID] = pending
                }
                return result
            }
            assignedStreamID = encrypted.streamID
            let response = try await withDeadline(
                seconds: timeout,
                timeoutError: LinkSessionError.requestTimeout
            ) {
                try await pending.wait()
            }
            if let streamID = assignedStreamID {
                _ = stateLock.withLock { pendingRequests.removeValue(forKey: streamID) }
            }
            return response
        } catch {
            if let streamID = assignedStreamID {
                _ = stateLock.withLock { pendingRequests.removeValue(forKey: streamID) }
                let stillOpen = stateLock.withLock { !closed }
                if stillOpen {
                    _ = try? await sendEncrypted { transport in
                        try transport.encryptReset(
                            streamID: streamID,
                            service: service,
                            reason: "request ended",
                            code: .cancelled
                        )
                    }
                }
            }
            throw error
        }
    }

    // MARK: - Connection & Handshake

    private func runCancellablePhase<T: Sendable>(
        _ operation: @escaping @Sendable () async throws -> T
    ) async throws -> T {
        let box = Task<T, Error> {
            try await operation()
        }
        let cancelWrapper = Task<Void, Never> {
            await withTaskCancellationHandler {
                _ = try? await box.value
            } onCancel: {
                box.cancel()
            }
        }
        let alreadyStopped: Bool = stateLock.withLock {
            if stopRequested {
                return true
            }
            activePhaseTask = cancelWrapper
            return false
        }
        if alreadyStopped {
            cancelWrapper.cancel()
            box.cancel()
            throw CancellationError()
        }
        defer {
            stateLock.withLock {
                if activePhaseTask == cancelWrapper {
                    activePhaseTask = nil
                }
            }
        }
        return try await box.value
    }

    private func openWebSocket() async throws -> any WebSocketTransport {
        let url = try Self.buildNoiseURL(noiseHost: noiseHost, vmID: vmID)
        let headers = ["Authorization": "Bearer \(vmAuthToken)"]
        let customConnector = connector
        let delegate = tlsDelegate
        let openTimeout = handshakeTimeout
        let ping = pingInterval
        let pong = pongTimeout
        return try await runCancellablePhase {
            if let customConnector {
                return try await withDeadline(
                    seconds: openTimeout,
                    timeoutError: WebSocketTransportError.timeout
                ) {
                    try await customConnector(url, headers)
                }
            }
            return try await URLSessionWebSocketTransport.connect(
                url: url,
                headers: headers,
                tlsDelegate: delegate,
                openTimeout: openTimeout,
                pingInterval: ping,
                pongTimeout: pong,
                maximumMessageSize: LinkSessionConstants.maximumWebSocketMessageSize
            )
        }
    }

    private static func performNoiseHandshake(ws: any WebSocketTransport) async throws -> NoiseTransport {
        let initiator = NoiseXXInitiator()
        try initiator.initialize()

        let msg1 = try initiator.writeMessage1()
        try await ws.send(msg1)

        let inbound = try await ws.receive()
        guard case .binary(let msg2) = inbound else {
            throw WebSocketTransportError.textFrameNotAllowed
        }
        _ = try initiator.readMessage2(msg2)

        let msg3 = try initiator.writeMessage3()
        try await ws.send(msg3)

        let (sendCipher, recvCipher) = try initiator.split()
        return NoiseTransport(send: sendCipher, recv: recvCipher)
    }

    private func openControlStreamAndRegister() async throws {
        let encrypted: EncryptedFrames = try await sendEncrypted { transport in
            try transport.startStreamRequest(
                method: "POST",
                path: LinkSessionConstants.controlPath,
                service: .gadget
            )
        }
        let regID = UUID().uuidString.lowercased()
        stateLock.withLock {
            controlStreamID = encrypted.streamID
            registerID = regID
        }

        let registerMessage = buildRegisterMessage(requestID: regID)
        try await sendControlMessage(registerMessage)
        logger.info("link", "Sent link.register for \(device.nodeID)")
    }

    private func buildRegisterMessage(requestID: String) -> [String: JSONValue] {
        var commandsV2: [String: JSONValue] = [:]
        for spec in device.commands
            where !LinkSessionConstants.unadvertisedManagementCommands.contains(spec.name) {
            commandsV2[spec.name] = spec.wireRepresentation()
        }
        if let handler = commandHandler {
            for spec in handler.commandSpecs
                where commandsV2[spec.name] == nil
                && !LinkSessionConstants.unadvertisedManagementCommands.contains(spec.name) {
                commandsV2[spec.name] = spec.wireRepresentation()
            }
        }
        if device.guide != nil && commandsV2["device.guide"] == nil {
            commandsV2["device.guide"] = .object([
                "description": .string(
                    "This device's usage guide (Markdown): what it is, its controls and limits."
                ),
                "required": .object([:]),
                "optional": .object([:]),
            ])
        }

        let params: [String: JSONValue] = [
            "node_id": .string(device.nodeID),
            "display_name": .string(device.displayName),
            "platform": .string(device.platform),
            "version": .string(device.version),
            "device_family": .string(device.deviceFamily),
            "model_id": .string(device.modelID),
            "metadata": .object([
                "model_name": .string(device.modelName),
            ]),
            "is_wakeup_supported": .bool(device.isWakeupSupported),
            "commands_v2": .object(commandsV2),
        ]

        return [
            "type": .string("req"),
            "id": .string(requestID),
            "method": .string("link.register"),
            "params": .object(params),
        ]
    }

    // MARK: - Serialized Encrypted Send

    private func sendEncrypted<R>(
        requireOwnership: Bool = true,
        closeAfterSend: Bool = false,
        _ encrypt: @escaping (NoiseTransport) throws -> R
    ) async throws -> R {
        try await sendMutex.withLock {
            let (isClosed, activeNoise, activeWS) = self.stateLock.withLock {
                (self.closed, self.noiseTransport, self.transport)
            }
            guard !isClosed, let activeNoise, let activeWS else {
                throw LinkSessionError.sessionClosed
            }
            if requireOwnership {
                guard self.isOwned else {
                    throw LinkSessionError.pairingOwnershipLost
                }
            }

            do {
                let result = try encrypt(activeNoise)
                let frames: [Data]
                if let encryptedFrames = result as? EncryptedFrames {
                    frames = encryptedFrames.frames
                } else if let rawFrames = result as? [Data] {
                    frames = rawFrames
                } else {
                    frames = []
                }
                for frame in frames {
                    try await activeWS.send(frame)
                }
                if closeAfterSend {
                    self.stateLock.withLock {
                        self.closed = true
                        self.running = false
                    }
                }
                return result
            } catch {
                // Cipher nonce state is now ambiguous; close and poison immediately.
                await self.poisonAndCloseOnSendFailure(noise: activeNoise, ws: activeWS)
                throw error
            }
        }
    }

    private func poisonAndCloseOnSendFailure(noise: NoiseTransport, ws: any WebSocketTransport) async {
        let requestsToFail: [PendingNoiseRequest] = stateLock.withLock {
            closed = true
            running = false
            let pending = Array(pendingRequests.values)
            pendingRequests.removeAll()
            return pending
        }
        noise.poison()
        for pending in requestsToFail {
            pending.fail(LinkSessionError.sessionClosed)
        }
        resolveRegistration(.failure(LinkSessionError.sessionClosed))
        await ws.close()
    }

    // MARK: - Receive Loop

    private func receiveLoop(ws: any WebSocketTransport) async -> ControlOutcome {
        let decoder = ControlMessageDecoder(logger: logger)

        while !Task.isCancelled {
            if isStopRequested() {
                return .stopped
            }

            let inbound: WebSocketMessage
            do {
                inbound = try await ws.receive()
            } catch {
                stateLock.withLock {
                    closed = true
                    running = false
                }
                if isRemoteUnpaired() {
                    return .unpaired
                }
                if isStopRequested() {
                    return .stopped
                }
                if case WebSocketTransportError.closedWithCode(let code) = error {
                    logger.info("link", "Control WebSocket closed (code \(code))")
                } else {
                    logger.info("link", "Control WebSocket closed (\(error))")
                }
                return .closed
            }

            guard case .binary(let rawData) = inbound else {
                logger.warning("link", "Ignoring unexpected text frame on Noise connection")
                continue
            }

            let noise = stateLock.withLock { noiseTransport }
            guard let noise else {
                return isStopRequested() ? .stopped : .closed
            }

            let decrypted: DecryptedFrame?
            do {
                decrypted = try noise.decryptFrame(rawData)
            } catch {
                logger.warning("link", "Noise frame decryption failed: \(error)")
                return isStopRequested() ? .stopped : .closed
            }

            guard let frame = decrypted else {
                continue
            }

            let activeControlStreamID = stateLock.withLock { controlStreamID }
            if frame.streamID != activeControlStreamID {
                let target = stateLock.withLock { pendingRequests[frame.streamID] }
                target?.handleFrame(frame)
                continue
            }

            let chunkData: Data
            let streamEnded: Bool
            switch frame.payload {
            case .reset(let reset):
                logger.warning("link", "Control stream reset: \(Self.printable(reset.reason))")
                return .closed
            case .response(let response):
                if !(200..<300).contains(response.status) {
                    logger.warning("link", "Control stream refused: HTTP \(response.status)")
                    return response.status == 403 ? .forbidden : .closed
                }
                chunkData = response.body
                streamEnded = response.endBody
            case .bodyChunk(let chunk):
                chunkData = chunk.data
                streamEnded = chunk.endBody
            }

            let messages: [[String: JSONValue]]
            do {
                messages = try decoder.feed(chunkData)
            } catch {
                logger.warning("link", "Control stream framing error: \(error)")
                return .closed
            }

            for message in messages {
                if let terminal = handleControlMessage(message) {
                    return terminal
                }
            }

            if streamEnded {
                logger.info("link", "Control stream ended by VM")
                return .closed
            }
        }
        return isStopRequested() ? .stopped : .closed
    }

    private func handleControlMessage(_ message: [String: JSONValue]) -> ControlOutcome? {
        let currentRegisterID = stateLock.withLock { registerID }
        if let id = message["id"]?.stringValue,
           id == currentRegisterID,
           message["method"] == nil {
            let hasError: Bool
            if let errorVal = message["error"] {
                switch errorVal {
                case .null:
                    hasError = false
                case .bool(let flag):
                    hasError = flag
                case .string(let text):
                    hasError = !text.isEmpty
                default:
                    hasError = true
                }
            } else {
                hasError = false
            }

            let explicitFailure = message["ok"]?.boolValue == false
            if hasError || explicitFailure {
                logger.error("link", "link.register rejected by VM")
                resolveRegistration(.failure(LinkSessionError.registrationRejected))
                return .forbidden
            }

            let isFirstRegistration: Bool = stateLock.withLock {
                let first = registeredAtStorage == nil
                if first {
                    registeredAtStorage = ProcessInfo.processInfo.systemUptime
                }
                return first
            }
            transitionState(.connected)
            resolveRegistration(.success(()))
            logger.info("link", "Registered with Muse VM")

            if isFirstRegistration {
                spawnChildTask { [weak self] in
                    guard let self else { return }
                    _ = await self.fetchMuseName()
                }
            }
            return nil
        }

        if let event = message["event"]?.stringValue {
            let eventPayload = message["payload"]?.objectValue ?? message
            notifyEvent(event, payload: eventPayload)
            if event == "link.unpaired" || event == "node.unpaired" {
                logger.warning("link", "Muse removed this device (\(event))")
                return .unpaired
            }
            return nil
        }

        if let method = message["method"]?.stringValue {
            if method == "link.unpaired" || method == "node.unpaired" {
                let eventPayload = message["params"]?.objectValue ?? message["payload"]?.objectValue ?? message
                notifyEvent(method, payload: eventPayload)
                logger.warning("link", "Muse removed this device (\(method))")
                return .unpaired
            }
            if method == "link.invoke" {
                spawnChildTask { [weak self] in
                    guard let self else { return }
                    await self.handleInvoke(message)
                }
                return nil
            }
        }

        let msgType = Self.printable(message["type"]?.stringValue ?? "?")
        let msgMethod = Self.printable(message["method"]?.stringValue ?? "?")
        logger.info("link", "Ignored unhandled control message (type: \(msgType), method: \(msgMethod))")
        return nil
    }

    private func handleRemoteUnpairInvoke(invokeID: String) async {
        guard isOwned else {
            logger.info("link", "Ignoring stale device.unpair: pairing ownership changed")
            return
        }
        let started: Bool = stateLock.withLock {
            guard !remoteUnpairStarted else { return false }
            remoteUnpairStarted = true
            return true
        }
        guard started else {
            try? await sendControlMessage([
                "method": .string("link.result"),
                "id": .string(invokeID),
                "ok": .bool(false),
                "error": .string("unpair already in progress"),
            ])
            return
        }

        let cleared: Bool
        if let onRemoteUnpair {
            cleared = await onRemoteUnpair()
        } else {
            cleared = true
        }

        guard cleared else {
            stateLock.withLock {
                remoteUnpairStarted = false
            }
            // Drop silently if a newer pairing replaced this session; report storage failure otherwise.
            guard isOwned else {
                logger.info("link", "Dropping device.unpair reply: pairing ownership changed")
                return
            }
            try? await sendControlMessage([
                "method": .string("link.result"),
                "id": .string(invokeID),
                "ok": .bool(false),
                "error": .string("failed to clear setup credentials"),
            ])
            return
        }

        stateLock.withLock {
            remoteUnpaired = true
        }
        notifyEvent(LinkSessionConstants.deviceUnpairCommand, payload: [:])

        let ack: [String: JSONValue] = [
            "method": .string("link.result"),
            "id": .string(invokeID),
            "ok": .bool(true),
            "payload": .object([
                "accepted": .bool(true),
            ]),
        ]
        if let encoded = try? ControlMessageCodec.encode(ack) {
            let streamID = stateLock.withLock { controlStreamID }
            if streamID != 0 {
                _ = try? await sendEncrypted(requireOwnership: false, closeAfterSend: true) { transport in
                    try transport.encryptBodyChunk(
                        streamID: streamID,
                        data: encoded,
                        service: .gadget,
                        endBody: false
                    )
                }
            }
        }

        if unpairAckFlushDelay > 0 {
            let nanos = UInt64(unpairAckFlushDelay * 1_000_000_000)
            try? await Task.sleep(nanoseconds: nanos)
        }

        let (ws, reader) = stateLock.withLock { (transport, readTask) }
        reader?.cancel()
        if let ws {
            await ws.close()
        }
    }

    private func handleInvoke(_ message: [String: JSONValue]) async {
        guard let invokeID = message["id"]?.stringValue, !invokeID.isEmpty else {
            return
        }
        guard let command = message["command"]?.stringValue else {
            try? await sendControlMessage([
                "method": .string("link.result"),
                "id": .string(invokeID),
                "ok": .bool(false),
                "error": .string("command must be a string"),
            ])
            return
        }

        let params = message["params"]?.objectValue ?? [:]
        let timeoutMs = message["timeout_ms"]?.intValue
        let safeCommand = Self.printable(command)
        logger.info("link", "Invoke command \(safeCommand)")

        if command == LinkSessionConstants.deviceUnpairCommand {
            await handleRemoteUnpairInvoke(invokeID: invokeID)
            return
        }

        let handlerOwnsDeviceGuide = commandHandler?.commandSpecs.contains(where: { $0.name == "device.guide" }) ?? false
        if command == "device.guide", let guide = device.guide, !handlerOwnsDeviceGuide {
            guard isOwned else {
                logger.info("link", "Skipping \(safeCommand): pairing ownership changed")
                return
            }
            let reply: [String: JSONValue] = [
                "method": .string("link.result"),
                "id": .string(invokeID),
                "ok": .bool(true),
                "payload": .object([
                    "format": .string("markdown"),
                    "guide": .string(guide),
                ]),
            ]
            try? await sendControlMessage(reply)
            return
        }

        await invokeSlots.acquire()
        defer { invokeSlots.release() }

        // Check ownership after acquiring an invoke slot and before executing the command.
        guard isOwned else {
            logger.info("link", "Not running \(safeCommand): pairing ownership changed")
            return
        }

        let response: GadgetCommandResponse
        if let commandHandler {
            response = await commandHandler.handleCommand(
                name: command,
                params: params,
                timeoutMs: timeoutMs
            )
        } else {
            response = .failure(code: "unsupported", message: "unsupported command: \(safeCommand)")
        }

        // Check ownership again before preparing and encrypting link.result.
        guard isOwned else {
            logger.info("link", "Dropping result for \(safeCommand): pairing ownership changed")
            return
        }

        var resultMessage: [String: JSONValue] = [
            "method": .string("link.result"),
            "id": .string(invokeID),
            "ok": .bool(response.ok),
        ]
        if response.ok {
            resultMessage["payload"] = .object(response.payload)
        } else {
            let errorText: String
            if let message = response.errorMessage, !message.isEmpty {
                errorText = message
            } else if let code = response.errorCode, !code.isEmpty {
                errorText = code
            } else {
                errorText = "command failed"
            }
            resultMessage["error"] = .string(errorText)
        }

        do {
            _ = try ControlMessageCodec.encode(resultMessage)
        } catch {
            resultMessage = [
                "method": .string("link.result"),
                "id": .string(invokeID),
                "ok": .bool(false),
                "error": .string("command response exceeds control message limit"),
            ]
        }

        try? await sendControlMessage(resultMessage)
    }

    // MARK: - Cleanup & Notifications

    private func cleanup() async {
        let (ws, tasksToCancel, requestsToFail) = stateLock.withLock {
            closed = true
            running = false
            let activeWS = transport
            let tasks = Array(childTasks.values)
            childTasks.removeAll()
            let pending = Array(pendingRequests.values)
            pendingRequests.removeAll()
            readTask = nil
            activePhaseTask = nil
            return (activeWS, tasks, pending)
        }

        resolveRegistration(.failure(LinkSessionError.sessionClosed))

        for task in tasksToCancel {
            task.cancel()
        }
        for pending in requestsToFail {
            pending.fail(LinkSessionError.sessionClosed)
        }
        if let ws {
            await ws.close()
        }
        transitionState(.disconnected)
    }

    private func spawnChildTask(_ operation: @escaping @Sendable () async -> Void) {
        let id = UUID()
        let task = Task { [weak self] in
            await operation()
            self?.stateLock.withLock {
                _ = self?.childTasks.removeValue(forKey: id)
            }
        }
        stateLock.withLock {
            if !closed {
                childTasks[id] = task
            } else {
                task.cancel()
            }
        }
    }

    private func resolveRegistration(_ result: Result<Void, Error>) {
        let waiters: [CheckedContinuation<Void, Error>] = stateLock.withLock {
            guard registrationResult == nil else { return [] }
            registrationResult = result
            let saved = Array(registrationWaiters.values)
            registrationWaiters.removeAll()
            return saved
        }
        for waiter in waiters {
            waiter.resume(with: result)
        }
    }

    private func isStopRequested() -> Bool {
        stateLock.withLock { stopRequested }
    }

    private func isRemoteUnpaired() -> Bool {
        stateLock.withLock { remoteUnpaired }
    }

    private func transitionState(_ newState: LinkSessionState) {
        let delegateToNotify: (any LinkSessionDelegate)? = stateLock.withLock {
            guard stateStorage != newState else { return nil }
            stateStorage = newState
            return delegateStorage
        }
        delegateToNotify?.linkSession(sessionID, didChangeState: newState)
    }

    private func notifyEvent(_ name: String, payload: [String: JSONValue]) {
        let delegateToNotify = stateLock.withLock { delegateStorage }
        delegateToNotify?.linkSession(sessionID, didReceiveEvent: name, payload: payload)
    }

    private func notifyEnded(_ outcome: ControlOutcome) {
        let delegateToNotify = stateLock.withLock { delegateStorage }
        delegateToNotify?.linkSession(sessionID, didEndWith: outcome)
    }

    // MARK: - Helpers

    private static func defaultHTTPHeaders() -> [NoiseHeader] {
        [
            NoiseHeader(key: "x-request-id", value: UUID().uuidString.lowercased()),
            NoiseHeader(key: "x-app-id", value: LinkSessionConstants.appID),
        ]
    }

    private static func isURIComponentUnreserved(_ byte: UInt8) -> Bool {
        if byte >= 0x41 && byte <= 0x5A { return true } // A-Z
        if byte >= 0x61 && byte <= 0x7A { return true } // a-z
        if byte >= 0x30 && byte <= 0x39 { return true } // 0-9
        switch byte {
        case 0x2D, // -
             0x5F, // _
             0x2E, // .
             0x21, // !
             0x7E, // ~
             0x2A, // *
             0x27, // '
             0x28, // (
             0x29: // )
            return true
        default:
            return false
        }
    }

    private static func printable(_ text: String) -> String {
        String(text.unicodeScalars.map { scalar in
            let v = scalar.value
            if v < 0x20 || v == 0x7F || (v >= 0x80 && v <= 0x9F) {
                return Character("?")
            }
            return Character(scalar)
        })
    }
}
