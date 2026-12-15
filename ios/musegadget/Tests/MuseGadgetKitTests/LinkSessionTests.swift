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
import XCTest
@testable import MuseGadgetKit

// MARK: - In-Memory WebSocket & Fake VM Harness

private final class AsyncBoxQueue<Element: Sendable>: @unchecked Sendable {
    private let lock = NSLock()
    private var buffer: [Element?] = []
    private var waiters: [CheckedContinuation<Element?, Never>] = []
    private var closed = false

    func push(_ value: Element) {
        let waiter: CheckedContinuation<Element?, Never>? = lock.withLock {
            guard !closed else { return nil }
            if !waiters.isEmpty {
                return waiters.removeFirst()
            }
            buffer.append(value)
            return nil
        }
        waiter?.resume(returning: value)
    }

    func close() {
        let toWake: [CheckedContinuation<Element?, Never>] = lock.withLock {
            guard !closed else { return [] }
            closed = true
            let current = waiters
            waiters.removeAll()
            buffer.append(nil)
            return current
        }
        for waiter in toWake {
            waiter.resume(returning: nil)
        }
    }

    func pop() async -> Element? {
        let immediate: (found: Bool, value: Element?) = lock.withLock {
            if !buffer.isEmpty {
                return (true, buffer.removeFirst())
            }
            if closed {
                return (true, nil)
            }
            return (false, nil)
        }
        if immediate.found {
            return immediate.value
        }
        return await withCheckedContinuation { continuation in
            let fallback: (found: Bool, value: Element?) = lock.withLock {
                if !buffer.isEmpty {
                    return (true, buffer.removeFirst())
                }
                if closed {
                    return (true, nil)
                }
                waiters.append(continuation)
                return (false, nil)
            }
            if fallback.found {
                continuation.resume(returning: fallback.value)
            }
        }
    }
}

private final class MockWebSocketPipe: WebSocketTransport, @unchecked Sendable {
    private let inbox: AsyncBoxQueue<WebSocketMessage>
    private let outbox: AsyncBoxQueue<WebSocketMessage>
    private let lock = NSLock()
    private var sendHook: (@Sendable (Int, Data) async throws -> Void)?
    private var sendCount = 0
    private var closedFlag = false

    init(
        inbox: AsyncBoxQueue<WebSocketMessage>,
        outbox: AsyncBoxQueue<WebSocketMessage>
    ) {
        self.inbox = inbox
        self.outbox = outbox
    }

    var isClosed: Bool {
        lock.withLock { closedFlag }
    }

    var sentFrameCount: Int {
        lock.withLock { sendCount }
    }

    func setSendHook(_ hook: (@Sendable (Int, Data) async throws -> Void)?) {
        lock.withLock { sendHook = hook }
    }

    func send(_ data: Data) async throws {
        let (isClosed, index, hook) = lock.withLock { () -> (Bool, Int, (@Sendable (Int, Data) async throws -> Void)?) in
            let idx = sendCount
            sendCount += 1
            return (closedFlag, idx, sendHook)
        }
        guard !isClosed else {
            throw WebSocketTransportError.closed
        }
        if let hook {
            try await hook(index, data)
        }
        outbox.push(.binary(data))
    }

    func receive() async throws -> WebSocketMessage {
        guard let next = await inbox.pop() else {
            throw WebSocketTransportError.closed
        }
        return next
    }

    func close() async {
        lock.withLock { closedFlag = true }
        inbox.close()
        outbox.close()
    }
}

private final class FakeNoiseVM: @unchecked Sendable {
    let ws: MockWebSocketPipe
    private let frameDecoder = NoiseFrameDecoder()
    private let messageDecoder = ControlMessageDecoder()
    private var sendCipher: CipherState?
    private var recvCipher: CipherState?
    var controlStreamID: Int64 = 0
    var museName = "Aria"
    var autoAnswerGadgetMe = true
    var capturedMeRequestHeaders: [NoiseHeader] = []
    var capturedMeService: ServiceType?

    init(ws: MockWebSocketPipe) {
        self.ws = ws
    }

    func performHandshake() async throws {
        let responder = NoiseXXResponder()
        try responder.initialize()
        guard case .binary(let msg1) = try await ws.receive() else {
            throw WebSocketTransportError.textFrameNotAllowed
        }
        let msg2 = try responder.readMessage1AndWriteMessage2(msg1)
        try await ws.send(msg2)
        guard case .binary(let msg3) = try await ws.receive() else {
            throw WebSocketTransportError.textFrameNotAllowed
        }
        _ = try responder.readMessage3(msg3)
        let (send, recv) = try responder.split()
        sendCipher = send
        recvCipher = recv
    }

    func nextRawRequest() async throws -> (ServiceType, ServiceFrame) {
        guard let recvCipher else {
            throw NoiseProtocolError.poisoned
        }
        while true {
            guard case .binary(let raw) = try await ws.receive() else {
                continue
            }
            let plain = try recvCipher.decryptWithAD(Data(), ciphertext: raw)
            if let assembled = try frameDecoder.decode(plain) {
                return try decodeRequestEnvelope(assembled)
            }
        }
    }

    func nextFrame() async throws -> (ServiceType, ServiceFrame) {
        while true {
            let (service, frame) = try await nextRawRequest()
            if autoAnswerGadgetMe,
               case .request(let req) = frame.payload,
               req.path == LinkSessionConstants.gadgetMePath {
                capturedMeService = service
                capturedMeRequestHeaders = req.headers
                try await answerGadgetMe(streamID: frame.streamID)
                continue
            }
            return (service, frame)
        }
    }

    func answerGadgetMe(streamID: Int64, status: Int32 = 200) async throws {
        let body: Data
        if status == 200 {
            let payload: [String: Any] = [
                "ok": true,
                "result": [
                    "api_version": 1,
                    "device_node_id": "gadget-aabbcc",
                    "muse_name": museName,
                ],
            ]
            body = try JSONSerialization.data(withJSONObject: payload)
        } else {
            body = Data("{\"ok\":false}".utf8)
        }
        let response = ServiceFrame.response(
            streamID: streamID,
            ApplicationResponse(status: status, body: body, endBody: true)
        )
        try await sendFrame(response)
    }

    func acceptControlStream(status: Int32 = 200) async throws -> (ServiceType, ServiceFrame) {
        let (service, frame) = try await nextFrame()
        controlStreamID = frame.streamID
        let reply = ServiceFrame.response(
            streamID: controlStreamID,
            ApplicationResponse(status: status, endBody: status >= 400)
        )
        try await sendFrame(reply)
        return (service, frame)
    }

    func nextControlMessage() async throws -> [String: JSONValue] {
        while true {
            let (_, frame) = try await nextFrame()
            if case .bodyChunk(let chunk) = frame.payload {
                let messages = try messageDecoder.feed(chunk.data)
                if let first = messages.first {
                    return first
                }
            }
        }
    }

    func sendFrame(_ frame: ServiceFrame) async throws {
        guard let sendCipher else {
            throw NoiseProtocolError.poisoned
        }
        let envelope = try encodeResponseEnvelope(frame)
        let chunks = try NoiseTransportFrame.encodeFrames(for: envelope)
        for chunk in chunks {
            let ct = try sendCipher.encryptWithAD(Data(), plaintext: chunk)
            try await ws.send(ct)
        }
    }

    func sendControlMessage(_ message: [String: JSONValue]) async throws {
        let encoded = try ControlMessageCodec.encode(message)
        let frame = ServiceFrame.bodyChunk(
            streamID: controlStreamID,
            BodyChunk(data: encoded, endBody: false)
        )
        try await sendFrame(frame)
    }
}

private final class StubCommandHandler: GadgetCommandHandler, @unchecked Sendable {
    let commandSpecs: [GadgetCommandSpec]
    private let handler: @Sendable (String, [String: JSONValue], Int?) async -> GadgetCommandResponse

    init(
        specs: [GadgetCommandSpec] = [],
        handler: @escaping @Sendable (String, [String: JSONValue], Int?) async -> GadgetCommandResponse
    ) {
        self.commandSpecs = specs
        self.handler = handler
    }

    func handleCommand(
        name: String,
        params: [String: JSONValue],
        timeoutMs: Int?
    ) async -> GadgetCommandResponse {
        await handler(name, params, timeoutMs)
    }
}

private final class AtomicBox<T>: @unchecked Sendable {
    private let lock = NSLock()
    private var storage: T

    init(_ initial: T) {
        self.storage = initial
    }

    var value: T {
        get { lock.withLock { storage } }
        set { lock.withLock { storage = newValue } }
    }

    @discardableResult
    func modify<R>(_ body: (inout T) -> R) -> R {
        lock.withLock { body(&storage) }
    }
}

// MARK: - LinkSessionTests

final class LinkSessionTests: XCTestCase {
    private func makePipePair() -> (client: MockWebSocketPipe, vm: MockWebSocketPipe) {
        let toDevice = AsyncBoxQueue<WebSocketMessage>()
        let toVM = AsyncBoxQueue<WebSocketMessage>()
        let client = MockWebSocketPipe(inbox: toDevice, outbox: toVM)
        let vm = MockWebSocketPipe(inbox: toVM, outbox: toDevice)
        return (client, vm)
    }

    private func defaultDevice(commands: [GadgetCommandSpec] = []) -> DeviceDescriptor {
        DeviceDescriptor(
            nodeID: "gadget-aabbcc",
            displayName: "Test iPhone",
            platform: "ios",
            version: "0.1.0",
            deviceFamily: "gadget",
            modelID: "muse-gadget-ios",
            modelName: "iOS gadget",
            guide: nil,
            isWakeupSupported: false,
            commands: commands
        )
    }

    // MARK: - URI Component Encoding

    func testVMIDURIComponentEncoding() throws {
        // Exact encodeURIComponent unreserved set: A-Za-z0-9-_.!~*'()
        let unreserved = "AZaz09-_.!~*'()"
        XCTAssertEqual(LinkSession.encodeURIComponent(unreserved), unreserved)
        XCTAssertEqual(LinkSession.encodeURIComponent("vm 1&x"), "vm%201%26x")
        XCTAssertEqual(LinkSession.encodeURIComponent("+/=?#:%"), "%2B%2F%3D%3F%23%3A%25")
        XCTAssertEqual(LinkSession.encodeURIComponent("café"), "caf%C3%A9")

        let url = try LinkSession.buildNoiseURL(noiseHost: "gw.example", vmID: "vm 1&x")
        XCTAssertEqual(url.absoluteString, "wss://gw.example/v1/noise?vm_id=vm%201%26x")
    }

    // MARK: - Control Framing Limits & Keepalive

    func testControlMessageDecoderKeepaliveAndLimits() throws {
        let msg1 = try ControlMessageCodec.encode(["a": .int(1)])
        let msg2 = try ControlMessageCodec.encode(["b": .string("ok")])
        let keepalive = Data([0x00, 0x00, 0x00, 0x00])

        var combined = Data()
        combined.append(msg1)
        combined.append(keepalive)
        combined.append(msg2)

        let decoder = ControlMessageDecoder()
        XCTAssertTrue(try decoder.feed(combined.prefix(5)).isEmpty)
        let decoded = try decoder.feed(combined.dropFirst(5))
        XCTAssertEqual(decoded.count, 2)
        XCTAssertEqual(decoded[0]["a"], .int(1))
        XCTAssertEqual(decoded[1]["b"], .string("ok"))

        // Reject inbound message larger than 4 MiB.
        var oversizedHeader = Data()
        var tooBig = UInt32(LinkSessionConstants.maxInboundControlMessageBytes + 1).littleEndian
        withUnsafeBytes(of: &tooBig) { oversizedHeader.append(contentsOf: $0) }
        XCTAssertThrowsError(try decoder.feed(oversizedHeader)) { error in
            XCTAssertEqual(
                error as? LinkSessionError,
                .inboundControlMessageTooLarge(UInt32(LinkSessionConstants.maxInboundControlMessageBytes + 1))
            )
        }

        // Reject outbound message larger than 256 KiB.
        let hugeString = String(repeating: "x", count: LinkSessionConstants.maxOutboundControlMessageBytes)
        XCTAssertThrowsError(try ControlMessageCodec.encode(["big": .string(hugeString)])) { error in
            if case .controlMessageTooLarge = error as? LinkSessionError {
                // Expected.
            } else {
                XCTFail("Expected controlMessageTooLarge, got \(error)")
            }
        }
    }

    // MARK: - HTTP 401 / 403 Upgrade Handling

    func testUpgrade401And403Handling() async throws {
        let url = URL(string: "wss://gw.example/v1/noise?vm_id=vm1")!
        let r401 = HTTPURLResponse(url: url, statusCode: 401, httpVersion: "HTTP/1.1", headerFields: nil)
        let r403 = HTTPURLResponse(url: url, statusCode: 403, httpVersion: "HTTP/1.1", headerFields: nil)
        XCTAssertEqual(
            URLSessionWebSocketBridgeDelegate.extractUpgradeError(response: r401, error: nil) as? WebSocketTransportError,
            .upgradeRejected(statusCode: 401)
        )
        XCTAssertEqual(
            URLSessionWebSocketBridgeDelegate.extractUpgradeError(response: r403, error: nil) as? WebSocketTransportError,
            .upgradeRejected(statusCode: 403)
        )

        let session401 = LinkSession(
            noiseHost: "gw.example",
            vmID: "vm1",
            vmAuthToken: "tok",
            device: defaultDevice(),
            connector: { _, _ in throw WebSocketTransportError.upgradeRejected(statusCode: 401) }
        )
        let outcome401 = await session401.run()
        XCTAssertEqual(outcome401, .authRejected)

        let session403 = LinkSession(
            noiseHost: "gw.example",
            vmID: "vm1",
            vmAuthToken: "tok",
            device: defaultDevice(),
            connector: { _, _ in throw WebSocketTransportError.upgradeRejected(statusCode: 403) }
        )
        let outcome403 = await session403.run()
        XCTAssertEqual(outcome403, .forbidden)

        let session500 = LinkSession(
            noiseHost: "gw.example",
            vmID: "vm1",
            vmAuthToken: "tok",
            device: defaultDevice(),
            connector: { _, _ in throw WebSocketTransportError.upgradeRejected(statusCode: 500) }
        )
        let outcome500 = await session500.run()
        XCTAssertEqual(outcome500, .closed)
    }

    // MARK: - Handshake Timeout

    func testHandshakeTimeoutEndsSessionAsClosed() async throws {
        let (clientWS, vmWS) = makePipePair()
        let session = LinkSession(
            noiseHost: "gw.example",
            vmID: "vm1",
            vmAuthToken: "tok",
            device: defaultDevice(),
            connector: { _, _ in clientWS },
            handshakeTimeout: 0.15
        )

        let start = ProcessInfo.processInfo.systemUptime
        let runTask = Task { await session.run() }

        // Read msg1 but never send msg2 so handshake deadline fires.
        _ = try await vmWS.receive()
        let outcome = await runTask.value
        let elapsed = ProcessInfo.processInfo.systemUptime - start

        XCTAssertEqual(outcome, .closed)
        XCTAssertLessThan(elapsed, 2.0)
        XCTAssertTrue(clientWS.isClosed)
    }

    // MARK: - Register Payload, Rejection -> .forbidden, and Fetch Muse Name

    func testRegisterFieldsRejectionReturnsForbidden() async throws {
        let capturedConnect = AtomicBox<(URL, [String: String])?>(nil)
        let (clientWS, vmWS) = makePipePair()
        let vm = FakeNoiseVM(ws: vmWS)

        let cmdSpec = GadgetCommandSpec(
            name: "device.health",
            description: "Read device health",
            required: [:],
            optional: [:]
        )
        let session = LinkSession(
            noiseHost: "gw.example",
            vmID: "vm 1&x",
            vmAuthToken: "secret-vm-token",
            device: defaultDevice(commands: [cmdSpec]),
            connector: { url, headers in
                capturedConnect.value = (url, headers)
                return clientWS
            }
        )

        let runTask = Task { await session.run() }

        try await vm.performHandshake()
        let (service, openFrame) = try await vm.acceptControlStream()
        XCTAssertEqual(service, .gadget)
        if case .request(let appReq) = openFrame.payload {
            XCTAssertEqual(appReq.verb, "POST")
            XCTAssertEqual(appReq.path, "/api/gadget/control")
            XCTAssertFalse(appReq.endBody)
        } else {
            XCTFail("Expected ApplicationRequest on control stream")
        }

        let reg = try await vm.nextControlMessage()
        XCTAssertEqual(reg["type"], .string("req"))
        XCTAssertEqual(reg["method"], .string("link.register"))
        let regID = try XCTUnwrap(reg["id"]?.stringValue)
        let params = try XCTUnwrap(reg["params"]?.objectValue)
        XCTAssertEqual(params["node_id"], .string("gadget-aabbcc"))
        XCTAssertEqual(params["display_name"], .string("Test iPhone"))
        XCTAssertEqual(params["platform"], .string("ios"))
        XCTAssertEqual(params["version"], .string("0.1.0"))
        XCTAssertEqual(params["device_family"], .string("gadget"))
        XCTAssertEqual(params["model_id"], .string("muse-gadget-ios"))
        XCTAssertEqual(params["metadata"], .object(["model_name": .string("iOS gadget")]))
        XCTAssertEqual(params["is_wakeup_supported"], .bool(false))
        XCTAssertNotNil(params["commands_v2"]?.objectValue?["device.health"])

        // Verify upgrade URL and Authorization header.
        let connectInfo = try XCTUnwrap(capturedConnect.value)
        XCTAssertEqual(connectInfo.0.absoluteString, "wss://gw.example/v1/noise?vm_id=vm%201%26x")
        XCTAssertEqual(connectInfo.1["Authorization"], "Bearer secret-vm-token")

        // Reject registration with ok: false -> ControlOutcome.forbidden.
        try await vm.sendControlMessage([
            "type": .string("res"),
            "id": .string(regID),
            "ok": .bool(false),
            "error": .string("not permitted"),
        ])

        let outcome = await runTask.value
        XCTAssertEqual(outcome, .forbidden)
    }

    func testFetchMuseNameOverGadgetService() async throws {
        let (clientWS, vmWS) = makePipePair()
        let vm = FakeNoiseVM(ws: vmWS)
        vm.museName = "Nova"

        let receivedName = AtomicBox<String?>(nil)
        let nameExpectation = expectation(description: "muse name fetched")

        let session = LinkSession(
            noiseHost: "gw.example",
            vmID: "vm1",
            vmAuthToken: "tok",
            device: defaultDevice(),
            connector: { _, _ in clientWS },
            onMuseName: { name in
                receivedName.value = name
                nameExpectation.fulfill()
            }
        )

        let runTask = Task { await session.run() }

        try await vm.performHandshake()
        _ = try await vm.acceptControlStream()
        let reg = try await vm.nextControlMessage()
        let regID = try XCTUnwrap(reg["id"]?.stringValue)
        try await vm.sendControlMessage(["type": .string("res"), "id": .string(regID), "ok": .bool(true)])
        try await session.waitRegistered(timeout: 2.0)

        // Drive VM receive loop in background so GET /api/gadget/me is answered automatically.
        let vmDrain = Task {
            _ = try? await vm.nextFrame()
        }

        await fulfillment(of: [nameExpectation], timeout: 2.0)
        XCTAssertEqual(receivedName.value, "Nova")
        XCTAssertEqual(session.museName, "Nova")
        XCTAssertEqual(vm.capturedMeService, .gadget)
        XCTAssertTrue(vm.capturedMeRequestHeaders.contains(where: { $0.key == "x-app-id" && $0.value == "musegadget" }))
        XCTAssertTrue(vm.capturedMeRequestHeaders.contains(where: { $0.key == "x-request-id" && !$0.value.isEmpty }))

        session.stop()
        vmDrain.cancel()
        let outcome = await runTask.value
        XCTAssertEqual(outcome, .stopped)
    }

    // MARK: - Send Lock Nonce Ordering & Post-Encrypt Send Failure

    func testSendLockPreservesNonceOrderUnderConcurrency() async throws {
        let (clientWS, vmWS) = makePipePair()
        let vm = FakeNoiseVM(ws: vmWS)

        // Introduce varying async delays inside send() AFTER Noise encryption occurs.
        // Without a non-reentrant send mutex, concurrent callers would encrypt and send out of order.
        clientWS.setSendHook { index, _ in
            // Delay only transport frames after handshake (msg1=0, msg3=1, open=2, register=3).
            if index >= 4 && index % 2 == 0 {
                try await Task.sleep(nanoseconds: 15_000_000)
            }
        }

        let session = LinkSession(
            noiseHost: "gw.example",
            vmID: "vm1",
            vmAuthToken: "tok",
            device: defaultDevice(),
            connector: { _, _ in clientWS }
        )

        let runTask = Task { await session.run() }

        try await vm.performHandshake()
        _ = try await vm.acceptControlStream()
        let reg = try await vm.nextControlMessage()
        let regID = try XCTUnwrap(reg["id"]?.stringValue)
        try await vm.sendControlMessage(["type": .string("res"), "id": .string(regID), "ok": .bool(true)])
        try await session.waitRegistered(timeout: 2.0)

        let total = 12
        try await withThrowingTaskGroup(of: Void.self) { group in
            for i in 0..<total {
                group.addTask {
                    try await session.sendControlMessage([
                        "method": .string("link.result"),
                        "id": .string("seq-\(i)"),
                        "ok": .bool(true),
                    ])
                }
            }
            try await group.waitForAll()
        }

        var receivedIDs: Set<String> = []
        for _ in 0..<total {
            let msg = try await vm.nextControlMessage()
            if let id = msg["id"]?.stringValue {
                receivedIDs.insert(id)
            }
        }
        XCTAssertEqual(receivedIDs.count, total)

        session.stop()
        let outcome = await runTask.value
        XCTAssertEqual(outcome, .stopped)
    }

    func testPostEncryptSendFailureClosesAndPoisonsSessionImmediately() async throws {
        let (clientWS, vmWS) = makePipePair()
        let vm = FakeNoiseVM(ws: vmWS)
        let shouldFailSend = AtomicBox(false)

        clientWS.setSendHook { _, _ in
            if shouldFailSend.value {
                throw WebSocketTransportError.sendFailed("simulated socket drop")
            }
        }

        let session = LinkSession(
            noiseHost: "gw.example",
            vmID: "vm1",
            vmAuthToken: "tok",
            device: defaultDevice(),
            connector: { _, _ in clientWS }
        )

        let runTask = Task { await session.run() }

        try await vm.performHandshake()
        _ = try await vm.acceptControlStream()
        let reg = try await vm.nextControlMessage()
        let regID = try XCTUnwrap(reg["id"]?.stringValue)
        try await vm.sendControlMessage(["type": .string("res"), "id": .string(regID), "ok": .bool(true)])
        try await session.waitRegistered(timeout: 2.0)

        // Inject transport send error after encryption advances the Noise nonce.
        shouldFailSend.value = true
        do {
            try await session.sendControlMessage(["method": .string("link.result"), "id": .string("x"), "ok": .bool(true)])
            XCTFail("Expected send failure")
        } catch {
            // Expected send failure.
        }

        // Transport must be closed immediately, and any further send must be refused without reusing cipher state.
        XCTAssertTrue(clientWS.isClosed)
        shouldFailSend.value = false
        do {
            try await session.sendControlMessage(["method": .string("link.result"), "id": .string("y"), "ok": .bool(true)])
            XCTFail("Expected poisoned/closed session rejection")
        } catch let err as LinkSessionError {
            XCTAssertEqual(err, .sessionClosed)
        }

        let outcome = await runTask.value
        XCTAssertEqual(outcome, .closed)
    }

    // MARK: - 4-Slot Concurrency Cap

    func testInvokeConcurrencyCappedAtFourSlots() async throws {
        let (clientWS, vmWS) = makePipePair()
        let vm = FakeNoiseVM(ws: vmWS)

        let stats = AtomicBox<(active: Int, peak: Int)>((0, 0))
        let fourStarted = expectation(description: "4 invokes running concurrently")
        let releaseGate = AsyncBoxQueue<Void>()

        let handler = StubCommandHandler(
            specs: [GadgetCommandSpec(name: "test.slow", description: "Slow test command")]
        ) { _, params, _ in
            let currentActive = stats.modify { state -> Int in
                state.active += 1
                if state.active > state.peak {
                    state.peak = state.active
                }
                return state.active
            }
            if currentActive == LinkSessionConstants.maxConcurrentInvokes {
                fourStarted.fulfill()
            }
            _ = await releaseGate.pop()
            stats.modify { state in
                state.active -= 1
            }
            return .success(["n": params["n"] ?? .int(0)])
        }

        let session = LinkSession(
            noiseHost: "gw.example",
            vmID: "vm1",
            vmAuthToken: "tok",
            device: defaultDevice(),
            commandHandler: handler,
            connector: { _, _ in clientWS }
        )

        let runTask = Task { await session.run() }

        try await vm.performHandshake()
        _ = try await vm.acceptControlStream()
        let reg = try await vm.nextControlMessage()
        let regID = try XCTUnwrap(reg["id"]?.stringValue)
        try await vm.sendControlMessage(["type": .string("res"), "id": .string(regID), "ok": .bool(true)])
        try await session.waitRegistered(timeout: 2.0)

        // Dispatch 6 invokes simultaneously.
        for i in 1...6 {
            try await vm.sendControlMessage([
                "method": .string("link.invoke"),
                "id": .string("inv-\(i)"),
                "command": .string("test.slow"),
                "params": .object(["n": .int(Int64(i))]),
            ])
        }

        await fulfillment(of: [fourStarted], timeout: 2.0)
        // Brief pause to confirm invokes 5 and 6 do not bypass the 4-slot semaphore.
        try await Task.sleep(nanoseconds: 60_000_000)
        XCTAssertEqual(stats.value.peak, 4)
        XCTAssertEqual(stats.value.active, 4)

        // Unblock all 6 invocations.
        for _ in 1...6 {
            releaseGate.push(())
        }

        var answeredIDs: Set<String> = []
        for _ in 1...6 {
            let msg = try await vm.nextControlMessage()
            XCTAssertEqual(msg["method"], .string("link.result"))
            XCTAssertEqual(msg["ok"], .bool(true))
            if let id = msg["id"]?.stringValue {
                answeredIDs.insert(id)
            }
        }
        XCTAssertEqual(answeredIDs, Set((1...6).map { "inv-\($0)" }))
        XCTAssertEqual(stats.value.peak, 4)

        session.stop()
        _ = await runTask.value
    }

    // MARK: - ownerGuard Blocking Stale Invoke & Result

    func testOwnerGuardBlocksStaleInvokeAndResult() async throws {
        let (clientWS, vmWS) = makePipePair()
        let vm = FakeNoiseVM(ws: vmWS)
        let owned = AtomicBox(true)
        let executedCommands = AtomicBox<[String]>([])
        let inFlightStarted = expectation(description: "in-flight invoke started")
        let allowInFlightFinish = AsyncBoxQueue<Void>()

        let handler = StubCommandHandler(
            specs: [
                GadgetCommandSpec(name: "test.inflight", description: "In-flight command"),
                GadgetCommandSpec(name: "test.stale", description: "Should never run"),
            ]
        ) { name, _, _ in
            executedCommands.modify { $0.append(name) }
            if name == "test.inflight" {
                inFlightStarted.fulfill()
                _ = await allowInFlightFinish.pop()
            }
            return .success(["ran": .string(name)])
        }

        let session = LinkSession(
            noiseHost: "gw.example",
            vmID: "vm1",
            vmAuthToken: "tok",
            device: defaultDevice(),
            commandHandler: handler,
            ownerGuard: { owned.value },
            connector: { _, _ in clientWS }
        )

        let runTask = Task { await session.run() }

        try await vm.performHandshake()
        _ = try await vm.acceptControlStream()
        let reg = try await vm.nextControlMessage()
        let regID = try XCTUnwrap(reg["id"]?.stringValue)
        try await vm.sendControlMessage(["type": .string("res"), "id": .string(regID), "ok": .bool(true)])
        try await session.waitRegistered(timeout: 2.0)

        // Start one invoke while still owned.
        try await vm.sendControlMessage([
            "method": .string("link.invoke"),
            "id": .string("inv-inflight"),
            "command": .string("test.inflight"),
            "params": .object([:]),
        ])
        await fulfillment(of: [inFlightStarted], timeout: 2.0)

        let sentCountBeforeLoss = clientWS.sentFrameCount

        // Lose pairing ownership while inv-inflight is still running.
        owned.value = false

        // Send another invoke after ownership is lost: must never execute.
        try await vm.sendControlMessage([
            "method": .string("link.invoke"),
            "id": .string("inv-stale"),
            "command": .string("test.stale"),
            "params": .object([:]),
        ])

        // Let the in-flight command finish; its link.result must NOT be encrypted or sent.
        allowInFlightFinish.push(())
        try await Task.sleep(nanoseconds: 80_000_000)

        XCTAssertEqual(executedCommands.value, ["test.inflight"])
        XCTAssertEqual(clientWS.sentFrameCount, sentCountBeforeLoss)

        // Direct sendControlMessage must also throw pairingOwnershipLost without consuming a frame.
        do {
            try await session.sendControlMessage(["method": .string("link.result"), "id": .string("blocked")])
            XCTFail("Expected pairingOwnershipLost")
        } catch let err as LinkSessionError {
            XCTAssertEqual(err, .pairingOwnershipLost)
        }
        XCTAssertEqual(clientWS.sentFrameCount, sentCountBeforeLoss)

        session.stop()
        _ = await runTask.value
    }

    // MARK: - Unpaired Events

    func testUnpairedEventsReturnUnpairedOutcome() async throws {
        for eventName in ["link.unpaired", "node.unpaired"] {
            let (clientWS, vmWS) = makePipePair()
            let vm = FakeNoiseVM(ws: vmWS)
            let session = LinkSession(
                noiseHost: "gw.example",
                vmID: "vm1",
                vmAuthToken: "tok",
                device: defaultDevice(),
                connector: { _, _ in clientWS }
            )

            let runTask = Task { await session.run() }

            try await vm.performHandshake()
            _ = try await vm.acceptControlStream()
            let reg = try await vm.nextControlMessage()
            let regID = try XCTUnwrap(reg["id"]?.stringValue)
            try await vm.sendControlMessage(["type": .string("res"), "id": .string(regID), "ok": .bool(true)])
            try await session.waitRegistered(timeout: 2.0)

            try await vm.sendControlMessage(["type": .string("evt"), "event": .string(eventName)])
            let outcome = await runTask.value
            XCTAssertEqual(outcome, .unpaired, "Expected .unpaired for \(eventName)")
        }

        // Method-style unpair notifications must also end with .unpaired.
        for methodName in ["link.unpaired", "node.unpaired"] {
            let (clientWS, vmWS) = makePipePair()
            let vm = FakeNoiseVM(ws: vmWS)
            let session = LinkSession(
                noiseHost: "gw.example",
                vmID: "vm1",
                vmAuthToken: "tok",
                device: defaultDevice(),
                connector: { _, _ in clientWS }
            )

            let runTask = Task { await session.run() }

            try await vm.performHandshake()
            _ = try await vm.acceptControlStream()
            let reg = try await vm.nextControlMessage()
            let regID = try XCTUnwrap(reg["id"]?.stringValue)
            try await vm.sendControlMessage(["type": .string("res"), "id": .string(regID), "ok": .bool(true)])
            try await session.waitRegistered(timeout: 2.0)

            try await vm.sendControlMessage(["method": .string(methodName)])
            let outcome = await runTask.value
            XCTAssertEqual(outcome, .unpaired, "Expected .unpaired for method \(methodName)")
        }
    }

    // MARK: - Unadvertised device.unpair & Remote Close Tracking

    func testDeviceUnpairUnadvertisedClearsBeforeAckAndEndsUnpaired() async throws {
        let (clientWS, vmWS) = makePipePair()
        let vm = FakeNoiseVM(ws: vmWS)
        let owned = AtomicBox(true)
        let clearedBeforeAck = AtomicBox(false)

        // Include management commands on descriptor to verify link.register filters them out.
        let deviceWithMgmt = defaultDevice(commands: [
            GadgetCommandSpec(name: "device.health", description: "Health"),
            GadgetCommandSpec(name: "device.unpair", description: "Should be stripped"),
            GadgetCommandSpec(name: "device.set_vm", description: "Should be stripped"),
        ])

        let session = LinkSession(
            noiseHost: "gw.example",
            vmID: "vm1",
            vmAuthToken: "tok",
            device: deviceWithMgmt,
            ownerGuard: { owned.value },
            connector: { _, _ in clientWS },
            unpairAckFlushDelay: 0.02,
            onRemoteUnpair: {
                // Simulate credential wipe flipping ownerGuard to false BEFORE ACK is sent.
                owned.value = false
                clearedBeforeAck.value = true
                return true
            }
        )

        let runTask = Task { await session.run() }

        try await vm.performHandshake()
        _ = try await vm.acceptControlStream()
        let reg = try await vm.nextControlMessage()
        let regID = try XCTUnwrap(reg["id"]?.stringValue)
        let commandsV2 = try XCTUnwrap(reg["params"]?.objectValue?["commands_v2"]?.objectValue)
        XCTAssertNotNil(commandsV2["device.health"])
        XCTAssertNil(commandsV2["device.unpair"])
        XCTAssertNil(commandsV2["device.set_vm"])

        try await vm.sendControlMessage(["type": .string("res"), "id": .string(regID), "ok": .bool(true)])
        try await session.waitRegistered(timeout: 2.0)

        try await vm.sendControlMessage([
            "method": .string("link.invoke"),
            "id": .string("unpair-1"),
            "command": .string("device.unpair"),
            "params": .object([:]),
        ])

        let reply = try await vm.nextControlMessage()
        XCTAssertTrue(clearedBeforeAck.value)
        XCTAssertEqual(reply["method"], .string("link.result"))
        XCTAssertEqual(reply["id"], .string("unpair-1"))
        XCTAssertEqual(reply["ok"], .bool(true))
        XCTAssertEqual(reply["payload"]?.objectValue?["accepted"], .bool(true))

        let outcome = await runTask.value
        XCTAssertEqual(outcome, .unpaired)
    }

    func testDeviceUnpairStorageFailureRepliesErrorAndKeepsSessionAlive() async throws {
        let (clientWS, vmWS) = makePipePair()
        let vm = FakeNoiseVM(ws: vmWS)
        let session = LinkSession(
            noiseHost: "gw.example",
            vmID: "vm1",
            vmAuthToken: "tok",
            device: defaultDevice(),
            ownerGuard: { true },
            connector: { _, _ in clientWS },
            unpairAckFlushDelay: 0.01,
            onRemoteUnpair: { false }
        )

        let runTask = Task { await session.run() }

        try await vm.performHandshake()
        _ = try await vm.acceptControlStream()
        let reg = try await vm.nextControlMessage()
        let regID = try XCTUnwrap(reg["id"]?.stringValue)
        try await vm.sendControlMessage(["type": .string("res"), "id": .string(regID), "ok": .bool(true)])
        try await session.waitRegistered(timeout: 2.0)

        try await vm.sendControlMessage([
            "method": .string("link.invoke"),
            "id": .string("unpair-fail"),
            "command": .string("device.unpair"),
        ])

        let reply = try await vm.nextControlMessage()
        XCTAssertEqual(reply["method"], .string("link.result"))
        XCTAssertEqual(reply["id"], .string("unpair-fail"))
        XCTAssertEqual(reply["ok"], .bool(false))
        XCTAssertNotNil(reply["error"]?.stringValue)

        session.stop()
        let outcome = await runTask.value
        XCTAssertEqual(outcome, .stopped)
    }

    func testWebSocketBridgeTracksRemoteCloseAndCancelsPingOnce() {
        let url = URL(string: "wss://gw.example/v1/noise?vm_id=vm1")!
        let bridge = URLSessionWebSocketBridgeDelegate(originURL: url, tlsDelegate: nil)
        let closeCallbacks = AtomicBox(0)
        bridge.setOnRemoteClose {
            closeCallbacks.modify { $0 += 1 }
        }

        XCTAssertFalse(bridge.isRemoteClosed)
        bridge.markRemoteClosed(closeCode: 1000)
        XCTAssertTrue(bridge.isRemoteClosed)
        XCTAssertEqual(bridge.recordedCloseCode, 1000)
        XCTAssertEqual(
            bridge.recordedTerminalError as? WebSocketTransportError,
            .closedWithCode(1000)
        )
        XCTAssertEqual(closeCallbacks.value, 1)

        // Second markRemoteClosed is idempotent and does not fire the callback twice.
        bridge.markRemoteClosed(closeCode: 1006)
        XCTAssertEqual(bridge.recordedCloseCode, 1000)
        XCTAssertEqual(closeCallbacks.value, 1)
    }
}

// MARK: - GadgetService Tests

private final class InMemoryIdentityStore: IdentityStore, @unchecked Sendable {
    private let lock = NSLock()
    private var mac: String?

    init(mac: String? = "02:aa:bb:cc:dd:ee") {
        self.mac = mac
    }

    func loadMAC() throws -> String? {
        lock.withLock { mac }
    }

    func saveMAC(_ mac: String) throws {
        lock.withLock { self.mac = mac }
    }
}

private final class MockMuseAPIClient: MuseAPIClientProtocol, @unchecked Sendable {
    private let lock = NSLock()
    private var fetchHandler: @Sendable (String, String?) async throws -> [VMInfo]
    private var refreshHandler: @Sendable (String, String, String?, SDKToken?) async throws -> TokenPair
    private var fetchedTokensStorage: [String] = []
    private var refreshedTokensStorage: [(refreshToken: String, deviceID: String)] = []

    init(
        fetchVMs: @escaping @Sendable (String, String?) async throws -> [VMInfo],
        refreshToken: @escaping @Sendable (String, String, String?, SDKToken?) async throws -> TokenPair
    ) {
        self.fetchHandler = fetchVMs
        self.refreshHandler = refreshToken
    }

    var fetchedAccessTokens: [String] {
        lock.withLock { fetchedTokensStorage }
    }

    var refreshCalls: [(refreshToken: String, deviceID: String)] {
        lock.withLock { refreshedTokensStorage }
    }

    func fetchVMs(accessToken: String, apiURLV2: String?) async throws -> [VMInfo] {
        let handler = lock.withLock { () -> @Sendable (String, String?) async throws -> [VMInfo] in
            fetchedTokensStorage.append(accessToken)
            return fetchHandler
        }
        return try await handler(accessToken, apiURLV2)
    }

    func refreshDeviceToken(
        refreshToken: String,
        deviceID: String,
        apiURLV2: String?,
        sdkToken: SDKToken?
    ) async throws -> TokenPair {
        let handler = lock.withLock { () -> @Sendable (String, String, String?, SDKToken?) async throws -> TokenPair in
            refreshedTokensStorage.append((refreshToken, deviceID))
            return refreshHandler
        }
        return try await handler(refreshToken, deviceID, apiURLV2, sdkToken)
    }
}

private final class MockBLETransport: BLESetupTransport, @unchecked Sendable {
    let lock = NSLock()
    var started = false
    var stopped = false
    var sentPackets: [Data] = []

    func sendPackets(_ packets: [Data]) {
        lock.withLock { sentPackets.append(contentsOf: packets) }
    }

    func currentMTU() -> Int { 185 }

    func disconnect(after delay: TimeInterval) {}
}

final class GadgetServiceTests: XCTestCase {
    private func makeFastConfig() -> GadgetServiceConfiguration {
        GadgetServiceConfiguration(
            displayName: "Test iPhone",
            guide: nil,
            allowCustomHosts: true,
            backoffBaseSeconds: 0.02,
            backoffMaxSeconds: 0.05,
            authBackoffMinSeconds: 0.04,
            healthySessionSeconds: 30.0,
            healthyReconnectSeconds: 0.02,
            unpairedPollSeconds: 0.05,
            ownerPollSeconds: 0.03,
            tokenRefreshAgeSeconds: 3 * 3600,
            tokenRetrySeconds: 300,
            pairingWindowSeconds: 5.0,
            bleShutdownDelaySeconds: 0.01,
            handshakeTimeoutSeconds: 2.0
        )
    }

    private func makePipePair() -> (client: MockWebSocketPipe, vm: MockWebSocketPipe) {
        let toDevice = AsyncBoxQueue<WebSocketMessage>()
        let toVM = AsyncBoxQueue<WebSocketMessage>()
        return (
            MockWebSocketPipe(inbox: toDevice, outbox: toVM),
            MockWebSocketPipe(inbox: toVM, outbox: toDevice)
        )
    }

    private func completeHandshakeAndRegister(vm: FakeNoiseVM) async throws {
        try await vm.performHandshake()
        _ = try await vm.acceptControlStream()
        let reg = try await vm.nextControlMessage()
        let regID = try XCTUnwrap(reg["id"]?.stringValue)
        try await vm.sendControlMessage([
            "type": .string("res"),
            "id": .string(regID),
            "ok": .bool(true),
        ])
    }

    private func waitUntil(timeout: TimeInterval = 2.0, _ predicate: () -> Bool) async throws {
        let deadline = ProcessInfo.processInfo.systemUptime + timeout
        while ProcessInfo.processInfo.systemUptime < deadline {
            if predicate() { return }
            try await Task.sleep(nanoseconds: 10_000_000)
        }
        XCTFail("Timed out waiting for condition")
    }

    // MARK: - "Pair Again" Stops Old Session

    func testPairAgainStopsOldSessionAndPreservesCredentialsOnCancel() async throws {
        let wallNow: TimeInterval = 1_700_000_000
        let store = InMemoryCredentialStore()
        let ownerA = try store.saveNewPairing(PairingCredentials(
            accessToken: "token-owner-a",
            refreshToken: "refresh-owner-a",
            noiseHost: "gw.example",
            nodeID: "gadget-ccddee",
            accessTokenSavedAt: wallNow
        ))

        let vmPipes = AsyncBoxQueue<(client: MockWebSocketPipe, vm: FakeNoiseVM)>()
        let api = MockMuseAPIClient(
            fetchVMs: { token, _ in
                [VMInfo(vmURL: "wss://vm-a.example/", vmAuthToken: "vm-tok-\(token)", vmName: "VM A", vmID: "vm-a", isDefault: true)]
            },
            refreshToken: { _, _, _, _ in
                TokenPair(accessToken: "unused", refreshToken: "unused")
            }
        )

        let mockBLE = MockBLETransport()
        let service = GadgetService(
            configuration: makeFastConfig(),
            identityStore: InMemoryIdentityStore(),
            credentialStore: store,
            apiClient: api,
            networkStatus: StaticNetworkStatus(online: true),
            webSocketConnector: { [self] _, _ in
                let pair = self.makePipePair()
                let fakeVM = FakeNoiseVM(ws: pair.vm)
                vmPipes.push((pair.client, fakeVM))
                return pair.client
            },
            bleTransportFactory: { _, _, _, _ in
                BLESetupHandle(
                    transport: mockBLE,
                    start: { mockBLE.lock.withLock { mockBLE.started = true } },
                    stop: { mockBLE.lock.withLock { mockBLE.stopped = true } }
                )
            },
            wallClock: { wallNow }
        )

        service.start()
        let firstConnRaw = await vmPipes.pop()
        let firstConn = try XCTUnwrap(firstConnRaw)
        try await completeHandshakeAndRegister(vm: firstConn.vm)
        try await waitUntil {
            if case .connected = service.snapshot.state { return true }
            return false
        }

        // Start "Pair again" (force: true) -> must immediately stop old session and open BLE.
        let pairingTask = Task { await service.startPairing(force: true) }
        try await waitUntil {
            firstConn.client.isClosed && mockBLE.lock.withLock { mockBLE.started }
        }
        if case .pairing = service.snapshot.state {
            // Expected.
        } else {
            XCTFail("Expected .pairing state, got \(service.snapshot.state)")
        }

        // Cancel pairing before commit: Owner A credentials remain intact and reconnect succeeds.
        service.cancelPairing()
        let outcome = await pairingTask.value
        XCTAssertEqual(outcome, .cancelled)
        XCTAssertEqual(try store.loadCredentials()?.ownerID, ownerA.ownerID)

        let secondConnRaw = await vmPipes.pop()
        let secondConn = try XCTUnwrap(secondConnRaw)
        try await completeHandshakeAndRegister(vm: secondConn.vm)
        try await waitUntil {
            if case .connected = service.snapshot.state { return true }
            return false
        }

        await service.stopAndWait()
    }

    // MARK: - Stale Unpair Isolation vs Real Unpair

    func testStaleUnpairNeverWipesNewerPairingAndTransitionsToNewOwner() async throws {
        let wallNow: TimeInterval = 1_700_000_000
        let store = InMemoryCredentialStore()
        _ = try store.saveNewPairing(PairingCredentials(
            accessToken: "token-owner-a",
            refreshToken: "refresh-owner-a",
            noiseHost: "gw.example",
            nodeID: "gadget-ccddee",
            accessTokenSavedAt: wallNow
        ))

        let connections = AsyncBoxQueue<(authHeader: String, client: MockWebSocketPipe, vm: FakeNoiseVM)>()
        let api = MockMuseAPIClient(
            fetchVMs: { token, _ in
                [VMInfo(vmURL: "wss://vm.example/", vmAuthToken: "vm-for-\(token)", vmName: "VM", vmID: "vm1", isDefault: true)]
            },
            refreshToken: { _, _, _, _ in
                TokenPair(accessToken: "unused", refreshToken: "unused")
            }
        )

        let service = GadgetService(
            configuration: makeFastConfig(),
            identityStore: InMemoryIdentityStore(),
            credentialStore: store,
            apiClient: api,
            networkStatus: StaticNetworkStatus(online: true),
            webSocketConnector: { [self] _, headers in
                let pair = self.makePipePair()
                let fakeVM = FakeNoiseVM(ws: pair.vm)
                connections.push((headers["Authorization"] ?? "", pair.client, fakeVM))
                return pair.client
            },
            wallClock: { wallNow }
        )

        service.start()
        let connARaw = await connections.pop()
        let connA = try XCTUnwrap(connARaw)
        XCTAssertEqual(connA.authHeader, "Bearer vm-for-token-owner-a")
        try await completeHandshakeAndRegister(vm: connA.vm)
        try await waitUntil {
            if case .connected = service.snapshot.state { return true }
            return false
        }

        // Replace pairing with Owner B while Owner A's VM sends a stale link.unpaired event.
        let ownerB = try store.saveNewPairing(PairingCredentials(
            accessToken: "token-owner-b",
            refreshToken: "refresh-owner-b",
            noiseHost: "gw.example",
            nodeID: "gadget-ccddee",
            accessTokenSavedAt: wallNow
        ))
        let wipesAfterOwnerB = store.ownerWipeCount

        try? await connA.vm.sendControlMessage(["type": .string("evt"), "event": .string("link.unpaired")])

        // Service must switch cleanly to Owner B without ever wiping Owner B.
        let connBRaw = await connections.pop()
        let connB = try XCTUnwrap(connBRaw)
        XCTAssertEqual(connB.authHeader, "Bearer vm-for-token-owner-b")
        try await completeHandshakeAndRegister(vm: connB.vm)
        try await waitUntil {
            if case .connected = service.snapshot.state { return true }
            return false
        }

        XCTAssertEqual(try store.loadCredentials()?.ownerID, ownerB.ownerID)
        XCTAssertEqual(store.ownerWipeCount, wipesAfterOwnerB)

        // Now send a real link.unpaired from Owner B's VM -> MUST wipe Owner B and become .unpaired.
        try await connB.vm.sendControlMessage(["type": .string("evt"), "event": .string("link.unpaired")])
        try await waitUntil {
            (try? store.loadCredentials()) == nil && service.snapshot.state == .unpaired
        }
        XCTAssertEqual(store.ownerWipeCount, wipesAfterOwnerB + 1)

        await service.stopAndWait()
    }

    // MARK: - Token Rotation (3h, 300s Retry, Force on 401, Refresh 401 Wipe, Stale Refresh Isolation)

    func testTokenRotation3HourAndForceOn401() async throws {
        let wallClock = AtomicBox<TimeInterval>(1_700_020_000)
        let store = InMemoryCredentialStore()
        // Saved 3h + 10s ago -> proactive rotation due immediately.
        let original = try store.saveNewPairing(PairingCredentials(
            accessToken: "old-access",
            refreshToken: "old-refresh",
            noiseHost: "gw.example",
            nodeID: "gadget-ccddee",
            accessTokenSavedAt: wallClock.value - (3 * 3600 + 10)
        ))

        let fetchAttempt = AtomicBox(0)
        let connections = AsyncBoxQueue<(authHeader: String, vm: FakeNoiseVM)>()
        let api = MockMuseAPIClient(
            fetchVMs: { token, _ in
                let n = fetchAttempt.modify { v -> Int in
                    v += 1
                    return v
                }
                // Second call simulates 401 forcing immediate refresh even though token was just rotated.
                if n == 1 {
                    XCTAssertEqual(token, "rotated-access-1")
                    throw MuseAPIError.unauthorized
                }
                return [VMInfo(vmURL: "wss://vm.example/", vmAuthToken: "vm-tok-\(token)", vmName: "VM", vmID: "vm1", isDefault: true)]
            },
            refreshToken: { refresh, deviceID, _, _ in
                XCTAssertEqual(deviceID, "gadget-ccddee")
                if refresh == "old-refresh" {
                    return TokenPair(accessToken: "rotated-access-1", refreshToken: "rotated-refresh-1")
                }
                return TokenPair(accessToken: "rotated-access-2", refreshToken: "rotated-refresh-2")
            }
        )

        let service = GadgetService(
            configuration: makeFastConfig(),
            identityStore: InMemoryIdentityStore(),
            credentialStore: store,
            apiClient: api,
            networkStatus: StaticNetworkStatus(online: true),
            webSocketConnector: { [self] _, headers in
                let pair = self.makePipePair()
                connections.push((headers["Authorization"] ?? "", FakeNoiseVM(ws: pair.vm)))
                return pair.client
            },
            wallClock: { wallClock.value }
        )

        service.start()
        let connRaw = await connections.pop()
        let conn = try XCTUnwrap(connRaw)
        XCTAssertEqual(conn.authHeader, "Bearer vm-tok-rotated-access-2")
        try await completeHandshakeAndRegister(vm: conn.vm)
        try await waitUntil {
            if case .connected = service.snapshot.state { return true }
            return false
        }

        // Pairing ownerID survived both rotations.
        let saved = try XCTUnwrap(try store.loadCredentials())
        XCTAssertEqual(saved.ownerID, original.ownerID)
        XCTAssertEqual(saved.accessToken, "rotated-access-2")
        XCTAssertEqual(saved.refreshToken, "rotated-refresh-2")
        XCTAssertEqual(api.refreshCalls.count, 2)

        await service.stopAndWait()
    }

    func testRefresh300sRetryThrottleAnd401WipeAndStaleRefreshIsolation() async throws {
        // Part 1: Proactive refresh transient failure keeps current token and respects 300s retry window.
        let wallClock = AtomicBox<TimeInterval>(1_700_020_000)
        let monoClock = AtomicBox<TimeInterval>(1_000)
        let store1 = InMemoryCredentialStore()
        _ = try store1.saveNewPairing(PairingCredentials(
            accessToken: "still-working-access",
            refreshToken: "refresh-1",
            noiseHost: "gw.example",
            nodeID: "gadget-ccddee",
            accessTokenSavedAt: wallClock.value - (3 * 3600 + 60)
        ))

        let connQueue1 = AsyncBoxQueue<(client: MockWebSocketPipe, vm: FakeNoiseVM)>()
        let api1 = MockMuseAPIClient(
            fetchVMs: { token, _ in
                [VMInfo(vmURL: "wss://vm.example/", vmAuthToken: "vm-\(token)", vmName: "VM", vmID: "vm1", isDefault: true)]
            },
            refreshToken: { _, _, _, _ in
                throw MuseAPIError.transportError("temporary outage")
            }
        )

        let service1 = GadgetService(
            configuration: makeFastConfig(),
            identityStore: InMemoryIdentityStore(),
            credentialStore: store1,
            apiClient: api1,
            networkStatus: StaticNetworkStatus(online: true),
            webSocketConnector: { [self] _, _ in
                let pair = self.makePipePair()
                connQueue1.push((pair.client, FakeNoiseVM(ws: pair.vm)))
                return pair.client
            },
            wallClock: { wallClock.value },
            monotonicClock: { monoClock.value }
        )

        service1.start()
        let c1Raw = await connQueue1.pop()
        let c1 = try XCTUnwrap(c1Raw)
        try await completeHandshakeAndRegister(vm: c1.vm)
        XCTAssertEqual(api1.refreshCalls.count, 1)

        // Drop session before 300s passes: reconnect must NOT retry refresh yet.
        monoClock.value += 120
        await c1.vm.ws.close()
        let c2Raw = await connQueue1.pop()
        let c2 = try XCTUnwrap(c2Raw)
        try await completeHandshakeAndRegister(vm: c2.vm)
        XCTAssertEqual(api1.refreshCalls.count, 1)

        // Advance past 300s and drop session: refresh retries now.
        monoClock.value += 200
        await c2.vm.ws.close()
        let c3Raw = await connQueue1.pop()
        let c3 = try XCTUnwrap(c3Raw)
        try await completeHandshakeAndRegister(vm: c3.vm)
        XCTAssertEqual(api1.refreshCalls.count, 2)
        await service1.stopAndWait()

        // Part 2: Refresh HTTP 401 wipes current owner pairing.
        let store2 = InMemoryCredentialStore()
        _ = try store2.saveNewPairing(PairingCredentials(
            accessToken: "expired-access",
            refreshToken: "revoked-refresh",
            noiseHost: "gw.example",
            nodeID: "gadget-ccddee",
            accessTokenSavedAt: wallClock.value - (3 * 3600 + 60)
        ))
        let api2 = MockMuseAPIClient(
            fetchVMs: { _, _ in [] },
            refreshToken: { _, _, _, _ in throw MuseAPIError.unauthorized }
        )
        let service2 = GadgetService(
            configuration: makeFastConfig(),
            identityStore: InMemoryIdentityStore(),
            credentialStore: store2,
            apiClient: api2,
            networkStatus: StaticNetworkStatus(online: true),
            wallClock: { wallClock.value }
        )
        service2.start()
        try await waitUntil {
            (try? store2.loadCredentials()) == nil && service2.snapshot.state == .unpaired
        }
        await service2.stopAndWait()

        // Part 3: Stale refresh 401 for Owner A while Owner B replaced it NEVER wipes Owner B.
        let store3 = InMemoryCredentialStore()
        _ = try store3.saveNewPairing(PairingCredentials(
            accessToken: "owner-a-expired",
            refreshToken: "owner-a-refresh",
            noiseHost: "gw.example",
            nodeID: "gadget-ccddee",
            accessTokenSavedAt: wallClock.value - (3 * 3600 + 60)
        ))
        let refreshEntered = expectation(description: "owner A refresh entered")
        let allowRefreshReturn = AsyncBoxQueue<Void>()
        let ownerBConnected = AsyncBoxQueue<String>()

        let api3 = MockMuseAPIClient(
            fetchVMs: { token, _ in
                [VMInfo(vmURL: "wss://vm.example/", vmAuthToken: "vm-\(token)", vmName: "VM", vmID: "vm1", isDefault: true)]
            },
            refreshToken: { refresh, _, _, _ in
                if refresh == "owner-a-refresh" {
                    refreshEntered.fulfill()
                    _ = await allowRefreshReturn.pop()
                    throw MuseAPIError.unauthorized
                }
                return TokenPair(accessToken: "unexpected", refreshToken: "unexpected")
            }
        )

        let service3 = GadgetService(
            configuration: makeFastConfig(),
            identityStore: InMemoryIdentityStore(),
            credentialStore: store3,
            apiClient: api3,
            networkStatus: StaticNetworkStatus(online: true),
            webSocketConnector: { [self] _, headers in
                ownerBConnected.push(headers["Authorization"] ?? "")
                return self.makePipePair().client
            },
            wallClock: { wallClock.value }
        )
        service3.start()
        await fulfillment(of: [refreshEntered], timeout: 2.0)

        // Replace pairing with fresh Owner B while Owner A's refresh is in flight.
        let ownerB = try store3.saveNewPairing(PairingCredentials(
            accessToken: "owner-b-fresh",
            refreshToken: "owner-b-refresh",
            noiseHost: "gw.example",
            nodeID: "gadget-ccddee",
            accessTokenSavedAt: wallClock.value
        ))
        let wipesAfterB = store3.ownerWipeCount
        allowRefreshReturn.push(())

        let connectedAuthRaw = await ownerBConnected.pop()
        let connectedAuth = try XCTUnwrap(connectedAuthRaw)
        XCTAssertEqual(connectedAuth, "Bearer vm-owner-b-fresh")
        XCTAssertEqual(try store3.loadCredentials()?.ownerID, ownerB.ownerID)
        XCTAssertEqual(store3.ownerWipeCount, wipesAfterB)
        await service3.stopAndWait()
    }

    func testGadgetServiceHandlesRemoteDeviceUnpairAndWipesOwnerCleanly() async throws {
        let wallNow: TimeInterval = 1_700_000_000
        let store = InMemoryCredentialStore()
        _ = try store.saveNewPairing(PairingCredentials(
            accessToken: "token-owner-a",
            refreshToken: "refresh-owner-a",
            noiseHost: "gw.example",
            nodeID: "gadget-ccddee",
            accessTokenSavedAt: wallNow
        ))
        let initialWipes = store.ownerWipeCount

        let connections = AsyncBoxQueue<FakeNoiseVM>()
        let api = MockMuseAPIClient(
            fetchVMs: { token, _ in
                [VMInfo(vmURL: "wss://vm.example/", vmAuthToken: "vm-\(token)", vmName: "VM", vmID: "vm1", isDefault: true)]
            },
            refreshToken: { _, _, _, _ in
                TokenPair(accessToken: "unused", refreshToken: "unused")
            }
        )

        let service = GadgetService(
            configuration: makeFastConfig(),
            identityStore: InMemoryIdentityStore(),
            credentialStore: store,
            apiClient: api,
            networkStatus: StaticNetworkStatus(online: true),
            webSocketConnector: { [self] _, _ in
                let pair = self.makePipePair()
                connections.push(FakeNoiseVM(ws: pair.vm))
                return pair.client
            },
            wallClock: { wallNow }
        )

        service.start()
        let vmRaw = await connections.pop()
        let vm = try XCTUnwrap(vmRaw)
        try await completeHandshakeAndRegister(vm: vm)
        try await waitUntil {
            if case .connected = service.snapshot.state { return true }
            return false
        }

        // Server invokes unadvertised device.unpair command.
        try await vm.sendControlMessage([
            "method": .string("link.invoke"),
            "id": .string("srv-unpair-1"),
            "command": .string("device.unpair"),
        ])

        // VM must receive ok: true ACK AFTER local credentials are already wiped.
        let reply = try await vm.nextControlMessage()
        XCTAssertEqual(reply["method"], .string("link.result"))
        XCTAssertEqual(reply["id"], .string("srv-unpair-1"))
        XCTAssertEqual(reply["ok"], .bool(true))
        XCTAssertNil(try store.loadCredentials())
        XCTAssertEqual(store.ownerWipeCount, initialWipes + 1)

        try await waitUntil {
            service.snapshot.state == .unpaired && !service.snapshot.isPaired
        }

        await service.stopAndWait()
    }
}

