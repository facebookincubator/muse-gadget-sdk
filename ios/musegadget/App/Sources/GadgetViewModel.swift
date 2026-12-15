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
import MuseGadgetKit
import Security
import SwiftUI
import UIKit

// MARK: - UI State Types

/// High-level pairing and Link session status displayed by the app.
public enum GadgetAppStatus: Equatable, Sendable {
    case unpaired
    case pairing(bleName: String)
    case connecting
    case connected
    case reconnecting
    case disconnected
    case unpairing
    case error(String)

    public var title: String {
        switch self {
        case .unpaired:
            return "Not Paired"
        case .pairing:
            return "Waiting to Pair"
        case .connecting:
            return "Connecting"
        case .connected:
            return "Connected"
        case .reconnecting:
            return "Reconnecting"
        case .disconnected:
            return "Disconnected"
        case .unpairing:
            return "Unpairing"
        case .error:
            return "Error"
        }
    }

    public var subtitle: String {
        switch self {
        case .unpaired:
            return "Save an SDK token and pair with the Muse app."
        case .pairing(let bleName):
            return "Advertising \(bleName) over Bluetooth."
        case .connecting:
            return "Opening encrypted Link session with Muse."
        case .connected:
            return "Encrypted Link session is active."
        case .reconnecting:
            return "Reconnecting to Muse."
        case .disconnected:
            return "Paired, with the Link session paused."
        case .unpairing:
            return "Clearing stored pairing credentials."
        case .error(let message):
            return message
        }
    }

    public var isBusy: Bool {
        switch self {
        case .pairing, .connecting, .reconnecting, .unpairing:
            return true
        case .unpaired, .connected, .disconnected, .error:
            return false
        }
    }
}

/// Redacted activity log entry shown in the SwiftUI log list.
public struct GadgetLogEntry: Identifiable, Equatable, Sendable {
    public let id: UUID
    public let timestamp: Date
    public let level: GadgetLogLevel
    public let category: String
    public let message: String

    public init(
        id: UUID = UUID(),
        timestamp: Date = Date(),
        level: GadgetLogLevel,
        category: String,
        message: String
    ) {
        self.id = id
        self.timestamp = timestamp
        self.level = level
        self.category = category
        self.message = GadgetViewModel.redactForDisplay(message)
    }
}

// MARK: - SDK Token Persistence

/// Errors returned by Keychain SDK token persistence.
public enum SDKTokenStoreError: Error, Equatable, Sendable {
    case keychainFailure(OSStatus)
    case encodingFailure
}

/// Persists and clears the validated Muse SDK token.
public protocol GadgetTokenStoring: Sendable {
    func loadSDKToken() throws -> SDKToken?
    func saveSDKToken(_ token: SDKToken) throws
    func clearSDKToken() throws
}

/// Stores the Muse SDK token in the iOS Keychain with `AfterFirstUnlockThisDeviceOnly`.
public final class KeychainSDKTokenStore: GadgetTokenStoring, @unchecked Sendable {
    private let service: String
    private let account: String
    private let lock = NSLock()

    public init(
        service: String = "com.meta.musegadget.token",
        account: String = "sdk-token"
    ) {
        self.service = service
        self.account = account
    }

    public func loadSDKToken() throws -> SDKToken? {
        lock.lock()
        defer { lock.unlock() }

        let query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: account,
            kSecReturnData as String: true,
            kSecMatchLimit as String: kSecMatchLimitOne,
        ]
        var item: CFTypeRef?
        let status = SecItemCopyMatching(query as CFDictionary, &item)
        if status == errSecItemNotFound {
            return nil
        }
        guard status == errSecSuccess else {
            throw SDKTokenStoreError.keychainFailure(status)
        }
        guard let data = item as? Data, let raw = String(data: data, encoding: .utf8) else {
            return nil
        }
        return try? SDKToken(rawValue: raw)
    }

    public func saveSDKToken(_ token: SDKToken) throws {
        lock.lock()
        defer { lock.unlock() }

        guard let data = token.rawValue.data(using: .utf8) else {
            throw SDKTokenStoreError.encodingFailure
        }

        let deleteQuery: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: account,
        ]
        SecItemDelete(deleteQuery as CFDictionary)

        let addQuery: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: account,
            kSecAttrAccessible as String: kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly,
            kSecValueData as String: data,
        ]
        let status = SecItemAdd(addQuery as CFDictionary, nil)
        guard status == errSecSuccess else {
            throw SDKTokenStoreError.keychainFailure(status)
        }
    }

    public func clearSDKToken() throws {
        lock.lock()
        defer { lock.unlock() }

        let deleteQuery: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: account,
        ]
        let status = SecItemDelete(deleteQuery as CFDictionary)
        guard status == errSecSuccess || status == errSecItemNotFound else {
            throw SDKTokenStoreError.keychainFailure(status)
        }
    }
}

// MARK: - Forwarding Logger & Delegate Bridge

/// Forwards sanitized `MuseGadgetKit` logs to both OSLog and the UI activity log.
private final class ForwardingGadgetLogger: GadgetLogger, @unchecked Sendable {
    private let downstream: any GadgetLogger
    private let lock = NSLock()
    private var sink: (@Sendable (GadgetLogLevel, String, String) -> Void)?

    init(downstream: any GadgetLogger = DefaultGadgetLogger()) {
        self.downstream = downstream
    }

    func setSink(_ handler: @escaping @Sendable (GadgetLogLevel, String, String) -> Void) {
        lock.lock()
        sink = handler
        lock.unlock()
    }

    func log(_ level: GadgetLogLevel, category: String, message: String) {
        let safeMessage = GadgetViewModel.redactForDisplay(message)
        downstream.log(level, category: category, message: safeMessage)
        lock.lock()
        let currentSink = sink
        lock.unlock()
        currentSink?(level, category, safeMessage)
    }
}

/// Bridges `GadgetServiceDelegate` callbacks onto `@MainActor` without actor-isolation friction.
private final class ServiceDelegateBridge: GadgetServiceDelegate, @unchecked Sendable {
    private let onSnapshot: @Sendable (GadgetServiceSnapshot) -> Void
    private let onPairingOutcome: @Sendable (SetupOutcome) -> Void

    init(
        onSnapshot: @escaping @Sendable (GadgetServiceSnapshot) -> Void,
        onPairingOutcome: @escaping @Sendable (SetupOutcome) -> Void
    ) {
        self.onSnapshot = onSnapshot
        self.onPairingOutcome = onPairingOutcome
    }

    func gadgetService(_ service: any GadgetServiceProtocol, didUpdateSnapshot snapshot: GadgetServiceSnapshot) {
        onSnapshot(snapshot)
    }

    func gadgetService(_ service: any GadgetServiceProtocol, didCompletePairing outcome: SetupOutcome) {
        onPairingOutcome(outcome)
    }
}

// MARK: - Test-Host No-Op Implementations

private struct NoOpTokenStore: GadgetTokenStoring {
    func loadSDKToken() throws -> SDKToken? { nil }
    func saveSDKToken(_ token: SDKToken) throws {}
    func clearSDKToken() throws {}
}

private final class NoOpGadgetService: GadgetServiceProtocol, @unchecked Sendable {
    private let lock = NSLock()
    let identity = GadgetIdentity(mac: "02:00:00:00:00:01")
    private var tokenStorage: SDKToken?
    private var delegateStorage: (any GadgetServiceDelegate)?

    var snapshot: GadgetServiceSnapshot {
        lock.lock()
        defer { lock.unlock() }
        return GadgetServiceSnapshot(
            state: .unpaired,
            isPaired: false,
            nodeID: identity.nodeID,
            bleName: identity.bleName,
            sdkTokenFingerprint: SDKToken.fingerprint(of: tokenStorage)
        )
    }

    var delegate: (any GadgetServiceDelegate)? {
        get { lock.withLock { delegateStorage } }
        set { lock.withLock { delegateStorage = newValue } }
    }

    var sdkToken: SDKToken? {
        lock.withLock { tokenStorage }
    }

    func setSDKToken(_ token: SDKToken?) {
        lock.withLock { tokenStorage = token }
    }

    func start() {}
    func stop() {}
    func stopAndWait() async {}
    func startPairing(force: Bool) async -> SetupOutcome { .cancelled }
    func cancelPairing() {}
    func unpair() async {}
}

// MARK: - GadgetViewModel

/// Main-actor view model for the Muse Gadget iOS app.
@MainActor
public final class GadgetViewModel: ObservableObject {
    public nonisolated static let defaultMaxLogEntries = 200

    @Published public private(set) var status: GadgetAppStatus = .unpaired
    @Published public private(set) var isPaired: Bool = false
    @Published public private(set) var hasSDKToken: Bool = false
    @Published public private(set) var sdkTokenFingerprint: String = "none"
    @Published public var sdkTokenInput: String = ""
    @Published public private(set) var isEditingSDKToken: Bool = false
    @Published public private(set) var tokenValidationError: String?
    @Published public private(set) var bleName: String = "MuseGadget000000"
    @Published public private(set) var nodeID: String = "gadget-000000"
    @Published public private(set) var museDisplayName: String?
    @Published public private(set) var activeVMName: String?
    @Published public private(set) var bluetoothState: BLEPeripheral.RadioState = .unknown
    @Published public private(set) var lastErrorMessage: String?
    @Published public private(set) var logs: [GadgetLogEntry] = []

    public let registeredCommands: [GadgetCommandSpec]
    public let maxLogEntries: Int

    private let service: any GadgetServiceProtocol
    private let tokenStore: any GadgetTokenStoring
    private let nowProvider: @Sendable () -> Date
    private var delegateBridge: ServiceDelegateBridge?
    private var activeTask: Task<Void, Never>?

    public var canStartPairing: Bool {
        hasSDKToken && !status.isBusy
    }

    /// Compact non-truncating fingerprint label (`sha256: <8hex>`) for narrow iPhone screens.
    public var compactSDKTokenFingerprint: String {
        guard hasSDKToken else { return "none" }
        return Self.compactFingerprint(from: sdkTokenFingerprint)
    }

    /// Context-aware subtitle shown below the main connection status title.
    public var statusSubtitle: String {
        if case .unpaired = status {
            if hasSDKToken {
                return "Tap Pair with Muse to enter Bluetooth pairing mode."
            }
            return "Save an SDK token below to enable pairing."
        }
        return status.subtitle
    }

    public var isSessionActive: Bool {
        switch status {
        case .connecting, .connected, .reconnecting:
            return true
        case .unpaired, .pairing, .disconnected, .unpairing, .error:
            return false
        }
    }

    public init(
        service: any GadgetServiceProtocol,
        tokenStore: any GadgetTokenStoring,
        registeredCommands: [GadgetCommandSpec] = PhoneCommands.makeCommandSpecs(),
        maxLogEntries: Int = GadgetViewModel.defaultMaxLogEntries,
        nowProvider: @escaping @Sendable () -> Date = { Date() }
    ) {
        self.service = service
        self.tokenStore = tokenStore
        self.registeredCommands = registeredCommands
        self.maxLogEntries = max(1, maxLogEntries)
        self.nowProvider = nowProvider

        let bridge = ServiceDelegateBridge(
            onSnapshot: { [weak self] snapshot in
                Task { @MainActor [weak self] in
                    self?.applySnapshot(snapshot)
                }
            },
            onPairingOutcome: { [weak self] outcome in
                Task { @MainActor [weak self] in
                    self?.logPairingOutcome(outcome)
                }
            }
        )
        self.delegateBridge = bridge
        self.service.delegate = bridge

        applySnapshot(service.snapshot)
    }

    /// Creates a no-op view model used when Xcode launches the app as a unit test host.
    public static func makeTestHost() -> GadgetViewModel {
        GadgetViewModel(
            service: NoOpGadgetService(),
            tokenStore: NoOpTokenStore()
        )
    }

    /// Creates the live view model wired to Keychain storage, `PhoneCommands`, and `GadgetService`.
    public static func makeLive() -> GadgetViewModel {
        let tokenStore = KeychainSDKTokenStore()
        let initialToken = try? tokenStore.loadSDKToken()
        let forwardingLogger = ForwardingGadgetLogger(downstream: DefaultGadgetLogger())
        let commands = PhoneCommands(
            guideProvider: BundledPhoneGuideProvider(),
            healthProvider: SystemPhoneHealthProvider(),
            hapticPerformer: SystemPhoneHapticPerformer(),
            speechPerformer: SystemPhoneSpeechPerformer()
        )

        let rawDeviceName = UIDevice.current.name.trimmingCharacters(in: .whitespacesAndNewlines)
        let displayName = rawDeviceName.isEmpty ? "iPhone Gadget" : rawDeviceName
        let configuration = GadgetServiceConfiguration(
            displayName: displayName,
            guide: try? DeviceGuide.loadBundledGuide()
        )

        let tlsGuard = TLSGuard(logger: forwardingLogger)
        let apiClient = MuseAPIClient(tlsGuard: tlsGuard, logger: forwardingLogger)
        let service = GadgetService(
            configuration: configuration,
            identityStore: KeychainIdentityStore(),
            credentialStore: KeychainCredentialStore(),
            apiClient: apiClient,
            commandHandler: commands,
            sdkToken: initialToken,
            networkStatus: SystemNetworkStatus(),
            tlsGuard: tlsGuard,
            logger: forwardingLogger
        )

        let viewModel = GadgetViewModel(
            service: service,
            tokenStore: tokenStore,
            registeredCommands: commands.commandSpecs
        )
        forwardingLogger.setSink { [weak viewModel] level, category, message in
            Task { @MainActor [weak viewModel] in
                viewModel?.appendLog(level, category: category, message: message)
            }
        }
        return viewModel
    }

    // MARK: - Lifecycle

    /// Loads the stored SDK token, syncs service state, and starts the session if already paired.
    public func loadInitialState() {
        do {
            let storedToken = try tokenStore.loadSDKToken()
            service.setSDKToken(storedToken)
            hasSDKToken = storedToken != nil
            sdkTokenFingerprint = SDKToken.fingerprint(of: storedToken)
        } catch {
            service.setSDKToken(nil)
            hasSDKToken = false
            sdkTokenFingerprint = "none"
            recordError("Failed to read stored SDK token from Keychain.", category: "token")
        }

        let currentSnapshot = service.snapshot
        applySnapshot(currentSnapshot)

        if currentSnapshot.isPaired {
            appendLog(.info, category: "app", message: "Loaded pairing for \(currentSnapshot.nodeID).")
            service.start()
        } else {
            appendLog(.info, category: "app", message: "Device identity ready: \(currentSnapshot.bleName).")
        }
    }

    /// Handles foreground and background scene transitions.
    public func handleScenePhaseChange(_ phase: ScenePhase) {
        switch phase {
        case .active:
            if isPaired, status == .disconnected {
                appendLog(.info, category: "lifecycle", message: "Returned to foreground; reconnecting to Muse.")
                connect()
            }
        case .background:
            appendLog(.info, category: "lifecycle", message: "App moved to background; iOS may suspend network sockets.")
        case .inactive:
            break
        @unknown default:
            break
        }
    }

    // MARK: - SDK Token Management

    /// Opens the inline token editor to replace a saved SDK token.
    public func beginEditingSDKToken() {
        sdkTokenInput = ""
        tokenValidationError = nil
        isEditingSDKToken = true
    }

    /// Closes the inline token editor and clears any unsaved input.
    public func cancelEditingSDKToken() {
        sdkTokenInput = ""
        tokenValidationError = nil
        isEditingSDKToken = false
    }

    /// Validates, stores, and redacts the pasted SDK token.
    public func saveSDKToken() {
        let candidate = sdkTokenInput.trimmingCharacters(in: .whitespacesAndNewlines)
        do {
            let validated = try SDKToken(rawValue: candidate)
            try tokenStore.saveSDKToken(validated)
            service.setSDKToken(validated)
            hasSDKToken = true
            sdkTokenFingerprint = validated.fingerprint
            sdkTokenInput = ""
            isEditingSDKToken = false
            tokenValidationError = nil
            lastErrorMessage = nil
            appendLog(.info, category: "token", message: "Saved SDK token (\(validated.fingerprint)).")
        } catch is SDKTokenError {
            tokenValidationError = "Enter a valid 48-character Muse SDK token that starts with mgst_."
            appendLog(.warning, category: "token", message: "Rejected invalid SDK token format.")
        } catch {
            tokenValidationError = "Failed to save SDK token to the iOS Keychain."
            appendLog(.error, category: "token", message: "Keychain failed to save SDK token.")
        }
    }

    /// Removes the stored SDK token from the Keychain and active service.
    public func clearSDKToken() {
        do {
            try tokenStore.clearSDKToken()
            service.setSDKToken(nil)
            hasSDKToken = false
            sdkTokenFingerprint = "none"
            sdkTokenInput = ""
            isEditingSDKToken = false
            tokenValidationError = nil
            appendLog(.info, category: "token", message: "Cleared stored SDK token.")
        } catch {
            recordError("Failed to clear SDK token from Keychain.", category: "token")
        }
    }

    // MARK: - Pairing and Session Actions

    /// Starts initial BLE pairing with the Muse app.
    public func startPairing() {
        scheduleOperation { [weak self] in
            await self?.performPairing(forceRepair: false)
        }
    }

    /// Stops any active Link session and opens BLE setup to replace the pairing.
    public func pairAgain() {
        scheduleOperation { [weak self] in
            await self?.performPairing(forceRepair: true)
        }
    }

    /// Cancels an active BLE pairing window.
    public func cancelPairing() {
        service.cancelPairing()
        appendLog(.info, category: "pairing", message: "Requested pairing cancellation.")
    }

    /// Starts the Link session supervision loop using stored credentials.
    public func connect() {
        guard isPaired else {
            appendLog(.warning, category: "session", message: "Cannot connect before pairing.")
            return
        }
        lastErrorMessage = nil
        status = .connecting
        appendLog(.info, category: "session", message: "Starting Link session for \(nodeID).")
        service.start()
    }

    /// Stops the active Link session without clearing stored credentials.
    public func disconnect() {
        scheduleOperation { [weak self] in
            await self?.performDisconnect()
        }
    }

    /// Stops the active Link session and clears all stored pairing credentials.
    public func unpair() {
        scheduleOperation { [weak self] in
            await self?.performUnpair()
        }
    }

    /// Clears the in-memory activity log list.
    public func clearLogs() {
        logs.removeAll()
    }

    // MARK: - Deterministic Async Operations

    @discardableResult
    public func performPairing(forceRepair: Bool) async -> SetupOutcome? {
        let token: SDKToken
        do {
            guard let stored = try tokenStore.loadSDKToken() else {
                recordError("Save an SDK token before you start pairing.", category: "pairing")
                return nil
            }
            token = stored
        } catch {
            recordError("Failed to read stored SDK token.", category: "pairing")
            return nil
        }

        service.setSDKToken(token)
        lastErrorMessage = nil
        status = .pairing(bleName: bleName)

        if forceRepair {
            appendLog(.info, category: "pairing", message: "Starting Pair Again flow as \(bleName).")
        } else {
            appendLog(.info, category: "pairing", message: "Opening Bluetooth pairing as \(bleName).")
        }

        let outcome = await service.startPairing(force: forceRepair)
        applySnapshot(service.snapshot)
        handlePairingOutcome(outcome)
        return outcome
    }

    public func performDisconnect() async {
        await service.stopAndWait()
        applySnapshot(service.snapshot)
        appendLog(.info, category: "session", message: "Stopped Link session.")
    }

    public func performUnpair() async {
        status = .unpairing
        await service.unpair()
        applySnapshot(service.snapshot)
        lastErrorMessage = nil
        appendLog(.info, category: "pairing", message: "Unpaired iPhone and cleared Keychain credentials.")
    }

    /// Maps a `GadgetServiceSnapshot` onto published SwiftUI state with redaction.
    public func applySnapshot(_ snapshot: GadgetServiceSnapshot) {
        isPaired = snapshot.isPaired
        nodeID = snapshot.nodeID
        bleName = snapshot.bleName
        museDisplayName = snapshot.museName?.nonEmptyTrimmed
        activeVMName = snapshot.vmName?.nonEmptyTrimmed
        bluetoothState = snapshot.bluetoothState

        let safeFingerprint = Self.redactForDisplay(snapshot.sdkTokenFingerprint)
        if safeFingerprint != "none" || !hasSDKToken {
            sdkTokenFingerprint = safeFingerprint
            hasSDKToken = safeFingerprint != "none"
        }

        if let rawError = snapshot.lastError?.nonEmptyTrimmed {
            lastErrorMessage = Self.redactForDisplay(rawError)
        } else if case .connected = snapshot.state {
            lastErrorMessage = nil
        }

        switch snapshot.state {
        case .unpaired:
            status = .unpaired
        case .idle:
            status = snapshot.isPaired ? .disconnected : .unpaired
        case .pairing(let advertisedName):
            status = .pairing(bleName: advertisedName)
        case .connecting:
            status = .connecting
        case .connected:
            status = .connected
        case .reconnecting:
            status = .reconnecting
        case .stopping:
            status = snapshot.isPaired ? .disconnected : .unpaired
        }
    }

    // MARK: - Redaction and Logging

    /// Formats `"48 chars, sha256 <8hex>"` as `"sha256: <8hex>"` without exposing token bytes.
    public nonisolated static func compactFingerprint(from fingerprint: String) -> String {
        let safe = redactForDisplay(fingerprint)
        guard safe != "none", !safe.isEmpty else { return "none" }
        if let range = safe.range(of: "sha256 ") {
            let digestPrefix = safe[range.upperBound...].trimmingCharacters(in: .whitespacesAndNewlines)
            if !digestPrefix.isEmpty {
                return "sha256: \(digestPrefix)"
            }
        }
        return safe
    }

    /// Scrubs SDK tokens, bearer headers, and token fields from UI text and logs.
    public nonisolated static func redactForDisplay(_ text: String) -> String {
        var safe = LogRedaction.sanitize(text)
        let extraPatterns = [
            #"mgst_[A-Za-z0-9_-]+"#,
            #"refresh_token["']?\s*[:=]\s*["']?[^\s,"']+"#,
            #"access_token["']?\s*[:=]\s*["']?[^\s,"']+"#,
        ]
        for pattern in extraPatterns {
            if let regex = try? NSRegularExpression(pattern: pattern, options: [.caseInsensitive]) {
                let range = NSRange(safe.startIndex..., in: safe)
                safe = regex.stringByReplacingMatches(
                    in: safe,
                    range: range,
                    withTemplate: "<redacted>"
                )
            }
        }
        return safe
    }

    /// Appends a sanitized log entry while enforcing `maxLogEntries`.
    public func appendLog(_ level: GadgetLogLevel, category: String, message: String) {
        let entry = GadgetLogEntry(
            timestamp: nowProvider(),
            level: level,
            category: category,
            message: message
        )
        logs.insert(entry, at: 0)
        if logs.count > maxLogEntries {
            logs.removeLast(logs.count - maxLogEntries)
        }
    }

    // MARK: - Private Helpers

    private func scheduleOperation(_ operation: @escaping @MainActor () async -> Void) {
        activeTask?.cancel()
        activeTask = Task { @MainActor in
            await operation()
        }
    }

    private func handlePairingOutcome(_ outcome: SetupOutcome) {
        switch outcome {
        case .paired:
            lastErrorMessage = nil
            appendLog(.info, category: "pairing", message: "Paired with Muse as \(nodeID).")
            service.start()
        case .alreadyPaired:
            appendLog(.warning, category: "pairing", message: "Device is already paired. Use Pair Again to replace it.")
        case .invalidSDKToken(let reason):
            let safeReason = Self.redactForDisplay(reason)
            let message = safeReason.isEmpty ? "Muse rejected the SDK token." : "SDK token rejected: \(safeReason)"
            status = .error("SDK token rejected.")
            recordError(message, category: "pairing")
        case .windowClosed:
            appendLog(.info, category: "pairing", message: "Pairing window closed before setup finished.")
        case .cancelled:
            appendLog(.info, category: "pairing", message: "Pairing cancelled.")
        case .failed(let reason):
            let safeReason = Self.redactForDisplay(reason)
            let message = safeReason.isEmpty ? "Pairing failed." : "Pairing failed: \(safeReason)"
            status = .error("Pairing failed.")
            recordError(message, category: "pairing")
        }
    }

    private func logPairingOutcome(_ outcome: SetupOutcome) {
        switch outcome {
        case .paired:
            appendLog(.debug, category: "pairing", message: "Service reported pairing completion.")
        case .alreadyPaired:
            appendLog(.debug, category: "pairing", message: "Service reported existing pairing.")
        case .invalidSDKToken:
            appendLog(.warning, category: "pairing", message: "Service reported invalid SDK token.")
        case .windowClosed:
            appendLog(.debug, category: "pairing", message: "Service reported pairing window timeout.")
        case .cancelled:
            appendLog(.debug, category: "pairing", message: "Service reported pairing cancellation.")
        case .failed(let reason):
            appendLog(.error, category: "pairing", message: "Service pairing error: \(Self.redactForDisplay(reason))")
        }
    }

    private func recordError(_ message: String, category: String) {
        let safe = Self.redactForDisplay(message)
        lastErrorMessage = safe
        appendLog(.error, category: category, message: safe)
    }
}

private extension String {
    var nonEmptyTrimmed: String? {
        let trimmed = trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? nil : trimmed
    }
}
