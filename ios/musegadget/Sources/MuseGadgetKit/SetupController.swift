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
import Network

/// BLE GATT transport abstraction used by `SetupController`.
public protocol BLESetupTransport: AnyObject, Sendable {
    func sendPackets(_ packets: [Data])
    func currentMTU() -> Int
    func disconnect(after delay: TimeInterval)
    func cancelPendingDisconnect()
}

public extension BLESetupTransport {
    func cancelPendingDisconnect() {}
}

/// One network entry returned in a `wifi_scan_result` response.
public struct WiFiScanEntry: Codable, Equatable, Sendable {
    public let ssid: String
    public let rssi: Int
    public let secure: Bool

    public init(ssid: String, rssi: Int, secure: Bool) {
        self.ssid = ssid
        self.rssi = rssi
        self.secure = secure
    }

    public func wireRepresentation() -> JSONValue {
        .object([
            "ssid": .string(ssid),
            "rssi": .int(Int64(rssi)),
            "secure": .bool(secure),
        ])
    }
}

/// Reports host network availability during BLE setup.
public protocol SetupNetworkStatus: Sendable {
    func isOnline() -> Bool
    func currentConnectionEntry() -> WiFiScanEntry?
}

/// Static network status implementation for tests and fixed environments.
public final class StaticNetworkStatus: SetupNetworkStatus, @unchecked Sendable {
    private let lock = NSLock()
    private var online: Bool
    private var entry: WiFiScanEntry?

    public init(
        online: Bool = true,
        entry: WiFiScanEntry? = WiFiScanEntry(ssid: "iOS Network", rssi: -40, secure: true)
    ) {
        self.online = online
        self.entry = entry
    }

    public func setOnline(_ value: Bool) {
        lock.lock()
        online = value
        lock.unlock()
    }

    public func isOnline() -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return online
    }

    public func currentConnectionEntry() -> WiFiScanEntry? {
        lock.lock()
        defer { lock.unlock() }
        return online ? entry : nil
    }
}

/// Live network reachability status backed by Apple Network framework (`NWPathMonitor`).
public final class SystemNetworkStatus: SetupNetworkStatus, @unchecked Sendable {
    private let monitor: NWPathMonitor
    private let queue: DispatchQueue
    private let lock = NSLock()
    private var online = true
    private var isWiFi = false

    public init() {
        self.monitor = NWPathMonitor()
        self.queue = DispatchQueue(label: "com.meta.musegadget.network.monitor")
        monitor.pathUpdateHandler = { [weak self] path in
            guard let self else { return }
            self.lock.lock()
            self.online = (path.status == .satisfied)
            self.isWiFi = path.usesInterfaceType(.wifi)
            self.lock.unlock()
        }
        monitor.start(queue: queue)
    }

    deinit {
        monitor.cancel()
    }

    public func isOnline() -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return online
    }

    public func currentConnectionEntry() -> WiFiScanEntry? {
        lock.lock()
        let currentOnline = online
        let wifi = isWiFi
        lock.unlock()
        guard currentOnline else { return nil }
        return WiFiScanEntry(
            ssid: wifi ? "Wi-Fi" : "Cellular",
            rssi: -45,
            secure: true
        )
    }
}

/// Error thrown by a provisioning handler with the wire status string to return to the app.
public struct ProvisionFailed: Error, Equatable, Sendable {
    public let status: String

    public init(_ status: String) {
        self.status = status
    }
}

/// Handles the Muse Gadget BLE setup protocol over a chunked GATT transport.
public final class SetupController: @unchecked Sendable {
    public typealias CommitBlock = @Sendable (@escaping () -> Bool) -> Bool
    public typealias ProvisionHandler = @Sendable (PairingCredentials, @escaping CommitBlock) throws -> Void
    public typealias CompletionHandler = @Sendable () -> Void

    public static let sensitiveActions: Set<String> = [
        "provision", "provision_v2", "wifi_scan", "ota", "device.ota",
        "unpair", "set_wifi", "set_auth",
    ]

    public static let plaintextStatuses: Set<String> = [
        "error_encryption_required",
        "error_pairing_invalid_hello",
        "error_pairing_unavailable",
        "error_pairing_decrypt",
    ]

    public static let disconnectAfterErrorSeconds: TimeInterval = 0.3
    public static let disconnectAfterProvisionErrorSeconds: TimeInterval = 0.5
    public static let maxPreferredVMIDLength = 64

    private let pairing: PairingSession
    private let identity: GadgetIdentity
    private let version: String
    private let transport: BLESetupTransport
    private let network: SetupNetworkStatus
    private let allowCustomHosts: Bool
    private let logger: GadgetLogger
    private let provision: ProvisionHandler
    private let onComplete: CompletionHandler

    private let txLock = NSLock()
    private let stateLock = NSLock()
    private let inboxLock = NSLock()
    private let workerQueue = DispatchQueue(label: "com.meta.musegadget.ble.setup.worker")
    private let provisionQueue = DispatchQueue(
        label: "com.meta.musegadget.ble.setup.provision",
        attributes: .concurrent
    )

    private var assembler = BLEChunkAssembler()
    private var inbox: [Data] = []
    private var isDrainingInbox = false
    private var isStarted = false
    private var isStopped = false
    private var plaintextBlocked = false
    private var isProvisioning = false
    private var connectionEpoch: UInt64 = 1

    public init(
        pairing: PairingSession,
        identity: GadgetIdentity,
        version: String = MuseGadgetConstants.sdkVersion,
        transport: BLESetupTransport,
        network: SetupNetworkStatus,
        allowCustomHosts: Bool = false,
        logger: GadgetLogger = DefaultGadgetLogger(),
        provision: @escaping ProvisionHandler,
        onComplete: @escaping CompletionHandler = {}
    ) {
        self.pairing = pairing
        self.identity = identity
        self.version = version
        self.transport = transport
        self.network = network
        self.allowCustomHosts = allowCustomHosts
        self.logger = logger
        self.provision = provision
        self.onComplete = onComplete
    }

    /// Validates `preferred_vm_id` as 1 to 64 printable ASCII characters without spaces, else `""`.
    public static func sanitizedPreferredVMID(
        _ value: JSONValue?,
        logger: GadgetLogger? = nil
    ) -> String {
        guard let value else { return "" }
        switch value {
        case .null:
            return ""
        case .string(let text):
            if text.isEmpty { return "" }
            let bytes = Array(text.utf8)
            if bytes.count <= maxPreferredVMIDLength && bytes.allSatisfy({ $0 >= 0x21 && $0 <= 0x7E }) {
                return text
            }
            logger?.warning("SetupController", "Ignored invalid preferred_vm_id in provision_v2.")
            return ""
        default:
            logger?.warning("SetupController", "Ignored non-string preferred_vm_id in provision_v2.")
            return ""
        }
    }

    // MARK: - Lifecycle

    /// Starts asynchronous inbox processing for incoming BLE writes.
    public func start() {
        stateLock.lock()
        isStarted = true
        isStopped = false
        stateLock.unlock()
        scheduleInboxDrain()
    }

    /// Stops setup, cancels delayed disconnects, drains the inbox, and resets all pairing state.
    public func stop() {
        transport.cancelPendingDisconnect()

        inboxLock.lock()
        assembler.reset()
        inbox.removeAll(keepingCapacity: false)
        inboxLock.unlock()

        stateLock.lock()
        isStarted = false
        isStopped = true
        plaintextBlocked = false
        isProvisioning = false
        connectionEpoch &+= 1
        stateLock.unlock()

        pairing.reset()
    }

    // MARK: - Transport Callbacks

    /// Feeds one incoming BLE packet into the chunk assembler and queues complete messages.
    public func onWrite(_ packet: Data) {
        stateLock.lock()
        let stopped = isStopped
        stateLock.unlock()
        guard !stopped else { return }

        inboxLock.lock()
        let assembled = assembler.feed(packet)
        if let assembled {
            inbox.append(assembled)
        }
        let shouldDrain = assembled != nil
        inboxLock.unlock()

        if shouldDrain {
            scheduleInboxDrain()
        }
    }

    /// Handles BLE client disconnect by draining queued writes and resetting the pairing session.
    public func onDisconnect() {
        logger.info("SetupController", "BLE client disconnected; clearing pairing session.")
        transport.cancelPendingDisconnect()

        inboxLock.lock()
        assembler.reset()
        inbox.removeAll(keepingCapacity: false)
        inboxLock.unlock()

        stateLock.lock()
        plaintextBlocked = false
        connectionEpoch &+= 1
        stateLock.unlock()

        pairing.reset()
    }

    // MARK: - Message Dispatch

    /// Processes one complete UTF-8 JSON command message.
    public func handleMessage(_ raw: Data, decrypted: Bool = false) {
        guard let command = CompactJSON.decodeObject(raw) else {
            logger.warning("SetupController", "Rejected malformed JSON command (\(raw.count) bytes).")
            sendStatus("error_invalid_command")
            return
        }

        let action = ServerHosts.coerceText(command["action"])
        logger.info("SetupController", "RX action: \(action.isEmpty ? "?" : action)\(decrypted ? " (encrypted)" : "")")

        stateLock.lock()
        let blocked = plaintextBlocked
        let epoch = connectionEpoch
        stateLock.unlock()

        if !decrypted && action == "pairing_client_hello" {
            handleHello(command)
        } else if !decrypted && action == "pairing_encrypted" {
            handleRecord(command, epoch: epoch)
        } else if action == "get_device_info" {
            sendJSON(deviceInfo())
        } else if !decrypted && blocked {
            logger.warning("SetupController", "Ignored plaintext command after pairing started: \(action)")
        } else if !decrypted && Self.sensitiveActions.contains(action) {
            sendStatus("error_encryption_required")
        } else if decrypted && action == "pairing_client_finished" {
            handleClientFinished(command, epoch: epoch)
        } else if decrypted && Self.sensitiveActions.contains(action) && !pairing.confirmed {
            sendStatus("error_pairing_confirm_required")
        } else if decrypted && action == "wifi_scan" {
            handleWiFiScan()
        } else if decrypted && action == "provision_v2" {
            handleProvision(command, epoch: epoch)
        } else {
            sendStatus("error_unknown_action")
        }
    }

    /// Builds the `device_info` response dictionary matching the pairing transcript fields.
    public func deviceInfo() -> [String: JSONValue] {
        var info = pairing.deviceInfo()
        info["type"] = .string("device_info")
        info["node_id"] = .string(identity.setupNodeID)
        info["version"] = .string(version)
        info["build_sha"] = .string("")
        info["network_ready"] = .bool(network.isOnline())
        return info
    }

    // MARK: - Command Handlers

    private func handleHello(_ command: [String: JSONValue]) {
        do {
            let ready = try pairing.handleHello(command)
            stateLock.lock()
            plaintextBlocked = true
            stateLock.unlock()
            sendJSON(ready)
        } catch let error as PairingError {
            sendStatus(error.status)
        } catch {
            sendStatus(PairingV5.errorInvalidHello)
        }
    }

    private func handleRecord(_ envelope: [String: JSONValue], epoch: UInt64) {
        do {
            let plaintext = try pairing.decrypt(envelope)
            handleMessage(Data(plaintext.utf8), decrypted: true)
        } catch let error as PairingError {
            sendStatus(error.status)
            disconnectIfEpochCurrent(epoch: epoch, delay: Self.disconnectAfterErrorSeconds)
        } catch {
            sendStatus(PairingV5.errorDecrypt)
            disconnectIfEpochCurrent(epoch: epoch, delay: Self.disconnectAfterErrorSeconds)
        }
    }

    private func handleClientFinished(_ command: [String: JSONValue], epoch: UInt64) {
        let generation = pairing.handleClientFinished(command)
        guard generation != 0 else {
            sendStatus(PairingV5.errorDecrypt)
            disconnectIfEpochCurrent(epoch: epoch, delay: Self.disconnectAfterErrorSeconds)
            return
        }
        logger.info("SetupController", "Pairing confirmed by app consent.")
        sendStatus("pairing_confirmed", generation: generation)
    }

    private func handleWiFiScan() {
        var networks: [JSONValue] = []
        if network.isOnline(), let entry = network.currentConnectionEntry() {
            networks.append(entry.wireRepresentation())
        }
        sendEncryptedJSON([
            "type": .string("wifi_scan_result"),
            "networks": .array(networks),
        ])
    }

    private func handleProvision(_ command: [String: JSONValue], epoch: UInt64) {
        guard case .string = command["ssid"],
              case .string = command["password"]
        else {
            sendStatus("error_missing_credentials")
            return
        }

        let accessToken = ServerHosts.coerceText(command["access_token"])
        let refreshToken = ServerHosts.coerceText(command["refresh_token"])
        let tokenType = ServerHosts.coerceText(command["token_type"])
        guard !accessToken.isEmpty, !refreshToken.isEmpty, tokenType == "device" else {
            sendStatus("error_missing_credentials")
            return
        }

        let apiURL = ServerHosts.coerceText(command["api_url"])
        let apiURLV2 = ServerHosts.coerceText(command["api_url_v2"])
        let noiseHost = ServerHosts.coerceText(command["noise_host"])

        guard ServerHosts.isAPIAllowed(apiURL, allowCustomHosts: allowCustomHosts),
              ServerHosts.isAPIAllowed(apiURLV2, allowCustomHosts: allowCustomHosts),
              ServerHosts.isNoiseAllowed(noiseHost, allowCustomHosts: allowCustomHosts)
        else {
            logger.warning("SetupController", "Setup named a server host that is not allowed.")
            sendStatus("error_invalid_host")
            return
        }

        var generation: UInt64 = 0
        var refusal: String?

        stateLock.lock()
        if isProvisioning {
            refusal = "error_operation_in_progress"
        } else {
            generation = pairing.markProvisioning()
            if generation == 0 {
                refusal = "error_pairing_confirm_required"
            } else {
                isProvisioning = true
            }
        }
        stateLock.unlock()

        // Send refusal after releasing stateLock because sendStatus acquires stateLock when unkeyed.
        if let refusal {
            sendStatus(refusal)
            return
        }

        let credentials = PairingCredentials(
            accessToken: accessToken,
            refreshToken: refreshToken,
            tokenType: "device",
            username: ServerHosts.coerceText(command["username"]),
            apiURL: apiURL,
            apiURLV2: apiURLV2,
            noiseHost: noiseHost,
            nodeID: identity.setupNodeID,
            preferredVMID: Self.sanitizedPreferredVMID(command["preferred_vm_id"], logger: logger)
        )

        provisionQueue.async { [weak self] in
            self?.runProvision(credentials: credentials, generation: generation, epoch: epoch)
        }
    }

    private func runProvision(credentials: PairingCredentials, generation: UInt64, epoch: UInt64) {
        defer {
            stateLock.lock()
            isProvisioning = false
            stateLock.unlock()
        }

        sendStatus("wifi_connecting", generation: generation)
        guard network.isOnline() else {
            pairing.extendProvisioning(generation: generation)
            sendStatus("wifi_failed", generation: generation)
            return
        }
        sendStatus("wifi_connected", generation: generation)

        let commit: CommitBlock = { [pairing] save in
            pairing.commitProvisioning(generation: generation, commit: save)
        }

        do {
            try provision(credentials, commit)
        } catch let error as ProvisionFailed {
            logger.warning("SetupController", "Provisioning failed with status: \(error.status)")
            sendStatus(error.status, generation: generation)
            disconnectIfCurrent(
                generation: generation,
                epoch: epoch,
                delay: Self.disconnectAfterProvisionErrorSeconds
            )
            return
        } catch {
            logger.warning("SetupController", "Provisioning failed with unexpected error.")
            sendStatus("auth_failed", generation: generation)
            disconnectIfCurrent(
                generation: generation,
                epoch: epoch,
                delay: Self.disconnectAfterProvisionErrorSeconds
            )
            return
        }

        sendStatus("auth_ok", generation: generation)
        if isGenerationAndEpochCurrent(generation: generation, epoch: epoch) {
            logger.info("SetupController", "BLE setup complete.")
            onComplete()
        }
    }

    // MARK: - Sending & Scoped Disconnects

    /// Sends a status message encrypted when keyed, or as bare unchunked UTF-8 bytes when unblocked.
    public func sendStatus(_ status: String, generation: UInt64 = 0) {
        txLock.lock()
        defer { txLock.unlock() }

        if let envelope = pairing.encryptStatus(status, generation: generation),
           let compact = CompactJSON.encodeObject(envelope)
        {
            sendLocked(compact)
            let counterText = ServerHosts.coerceText(envelope["counter"])
            logger.info("SetupController", "TX status (encrypted #\(counterText)): \(status)")
            return
        }

        stateLock.lock()
        let blocked = plaintextBlocked
        stateLock.unlock()

        if generation != 0 || blocked || !Self.plaintextStatuses.contains(status) {
            logger.info("SetupController", "TX status suppressed: \(status)")
            return
        }

        transport.sendPackets([Data(status.utf8)])
        logger.info("SetupController", "TX status: \(status)")
    }

    /// Sends a plaintext JSON object framed into `0xFE` BLE chunks.
    public func sendJSON(_ object: [String: JSONValue]) {
        guard let compact = CompactJSON.encodeObject(object) else { return }
        txLock.lock()
        defer { txLock.unlock() }
        sendLocked(compact)
        logger.info("SetupController", "TX \(ServerHosts.coerceText(object["type"]))")
    }

    /// Encrypts and sends a JSON object framed into `0xFE` BLE chunks.
    public func sendEncryptedJSON(_ object: [String: JSONValue], generation: UInt64 = 0) {
        guard let compact = CompactJSON.encodeObject(object) else { return }
        txLock.lock()
        defer { txLock.unlock() }

        guard let envelope = pairing.encryptJSON(compact, generation: generation),
              let wire = CompactJSON.encodeObject(envelope)
        else {
            logger.info("SetupController", "TX \(ServerHosts.coerceText(object["type"])) suppressed: no session.")
            return
        }
        sendLocked(wire)
        let counterText = ServerHosts.coerceText(envelope["counter"])
        logger.info("SetupController", "TX \(ServerHosts.coerceText(object["type"])) (encrypted #\(counterText))")
    }

    private func sendLocked(_ text: String) {
        let mtu = transport.currentMTU()
        do {
            let packets = try BLEFraming.encodeChunks(Data(text.utf8), mtu: mtu)
            logger.debug("SetupController", "TX \(text.utf8.count) bytes in \(packets.count) packets (mtu \(mtu))")
            transport.sendPackets(packets)
        } catch {
            logger.error("SetupController", "Failed to frame BLE payload.")
        }
    }

    private func disconnectIfEpochCurrent(epoch: UInt64, delay: TimeInterval) {
        stateLock.lock()
        let active = !isStopped && connectionEpoch == epoch
        stateLock.unlock()
        if active {
            transport.disconnect(after: delay)
        }
    }

    private func disconnectIfCurrent(generation: UInt64, epoch: UInt64, delay: TimeInterval) {
        if isGenerationAndEpochCurrent(generation: generation, epoch: epoch) {
            transport.disconnect(after: delay)
        }
    }

    private func isGenerationAndEpochCurrent(generation: UInt64, epoch: UInt64) -> Bool {
        stateLock.lock()
        let active = !isStopped && connectionEpoch == epoch
        stateLock.unlock()
        return active && pairing.isCurrent(generation: generation)
    }

    private func scheduleInboxDrain() {
        stateLock.lock()
        let running = isStarted && !isStopped
        stateLock.unlock()
        guard running else { return }

        inboxLock.lock()
        if isDrainingInbox || inbox.isEmpty {
            inboxLock.unlock()
            return
        }
        isDrainingInbox = true
        inboxLock.unlock()

        workerQueue.async { [weak self] in
            self?.drainInboxLoop()
        }
    }

    private func drainInboxLoop() {
        while true {
            stateLock.lock()
            let stopped = isStopped || !isStarted
            stateLock.unlock()

            inboxLock.lock()
            if stopped || inbox.isEmpty {
                isDrainingInbox = false
                inboxLock.unlock()
                return
            }
            let nextMessage = inbox.removeFirst()
            inboxLock.unlock()

            handleMessage(nextMessage)
        }
    }
}
