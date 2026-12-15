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

// MARK: - Service State & Snapshot

/// High-level runtime state of `GadgetService`.
public enum GadgetServiceState: Equatable, Sendable {
    case idle
    case unpaired
    case pairing(bleName: String)
    case connecting(vmName: String?)
    case connected(museName: String?, vmName: String?)
    case reconnecting(delaySeconds: TimeInterval, reason: String)
    case stopping
}

/// Immutable snapshot of observable `GadgetService` state for UI and diagnostics.
public struct GadgetServiceSnapshot: Equatable, Sendable {
    public let state: GadgetServiceState
    public let isPaired: Bool
    public let nodeID: String
    public let bleName: String
    public let museName: String?
    public let vmName: String?
    public let sdkTokenFingerprint: String
    public let bluetoothState: BLEPeripheral.RadioState
    public let lastError: String?

    public init(
        state: GadgetServiceState,
        isPaired: Bool,
        nodeID: String,
        bleName: String,
        museName: String? = nil,
        vmName: String? = nil,
        sdkTokenFingerprint: String = "none",
        bluetoothState: BLEPeripheral.RadioState = .unknown,
        lastError: String? = nil
    ) {
        self.state = state
        self.isPaired = isPaired
        self.nodeID = nodeID
        self.bleName = bleName
        self.museName = museName
        self.vmName = vmName
        self.sdkTokenFingerprint = sdkTokenFingerprint
        self.bluetoothState = bluetoothState
        self.lastError = lastError
    }
}

/// Control interface for `GadgetService`, enabling protocol-based UI view models and tests.
public protocol GadgetServiceProtocol: AnyObject, Sendable {
    var snapshot: GadgetServiceSnapshot { get }
    var delegate: (any GadgetServiceDelegate)? { get set }
    var identity: GadgetIdentity { get }
    var sdkToken: SDKToken? { get }

    func setSDKToken(_ token: SDKToken?)
    func start()
    func stop()
    func stopAndWait() async
    func startPairing(force: Bool) async -> SetupOutcome
    func cancelPairing()
    func unpair() async
}

/// Receives snapshot updates and pairing outcomes from a `GadgetServiceProtocol`.
public protocol GadgetServiceDelegate: AnyObject, Sendable {
    func gadgetService(_ service: any GadgetServiceProtocol, didUpdateSnapshot snapshot: GadgetServiceSnapshot)
    func gadgetService(_ service: any GadgetServiceProtocol, didCompletePairing outcome: SetupOutcome)
}

public extension GadgetServiceDelegate {
    func gadgetService(_ service: any GadgetServiceProtocol, didUpdateSnapshot snapshot: GadgetServiceSnapshot) {}
    func gadgetService(_ service: any GadgetServiceProtocol, didCompletePairing outcome: SetupOutcome) {}
}

// MARK: - Configuration & Backoff

/// Configuration and timing policy for `GadgetService`.
public struct GadgetServiceConfiguration: Equatable, Sendable {
    public var displayName: String
    public var platform: String
    public var version: String
    public var deviceFamily: String
    public var modelID: String
    public var modelName: String
    public var guide: String?
    public var allowCustomHosts: Bool

    public var backoffBaseSeconds: TimeInterval
    public var backoffMaxSeconds: TimeInterval
    public var authBackoffMinSeconds: TimeInterval
    public var healthySessionSeconds: TimeInterval
    public var healthyReconnectSeconds: TimeInterval
    public var unpairedPollSeconds: TimeInterval
    public var ownerPollSeconds: TimeInterval
    public var tokenRefreshAgeSeconds: TimeInterval
    public var tokenRetrySeconds: TimeInterval
    public var pairingWindowSeconds: TimeInterval
    public var bleShutdownDelaySeconds: TimeInterval
    public var handshakeTimeoutSeconds: TimeInterval

    public init(
        displayName: String = "iOS Gadget",
        platform: String = MuseGadgetConstants.defaultPlatform,
        version: String = MuseGadgetConstants.sdkVersion,
        deviceFamily: String = MuseGadgetConstants.defaultDeviceFamily,
        modelID: String = MuseGadgetConstants.defaultModelID,
        modelName: String = MuseGadgetConstants.defaultModelName,
        guide: String? = try? DeviceGuide.loadBundledGuide(),
        allowCustomHosts: Bool = false,
        backoffBaseSeconds: TimeInterval = 2.0,
        backoffMaxSeconds: TimeInterval = 60.0,
        authBackoffMinSeconds: TimeInterval = 15.0,
        healthySessionSeconds: TimeInterval = 30.0,
        healthyReconnectSeconds: TimeInterval = 1.0,
        unpairedPollSeconds: TimeInterval = 30.0,
        ownerPollSeconds: TimeInterval = 1.0,
        tokenRefreshAgeSeconds: TimeInterval = 3 * 3600,
        tokenRetrySeconds: TimeInterval = 300,
        pairingWindowSeconds: TimeInterval = 600,
        bleShutdownDelaySeconds: TimeInterval = 1.5,
        handshakeTimeoutSeconds: TimeInterval = LinkSessionConstants.handshakeTimeoutSeconds
    ) {
        self.displayName = displayName
        self.platform = platform
        self.version = version
        self.deviceFamily = deviceFamily
        self.modelID = modelID
        self.modelName = modelName
        self.guide = guide
        self.allowCustomHosts = allowCustomHosts
        self.backoffBaseSeconds = backoffBaseSeconds
        self.backoffMaxSeconds = backoffMaxSeconds
        self.authBackoffMinSeconds = authBackoffMinSeconds
        self.healthySessionSeconds = healthySessionSeconds
        self.healthyReconnectSeconds = healthyReconnectSeconds
        self.unpairedPollSeconds = unpairedPollSeconds
        self.ownerPollSeconds = ownerPollSeconds
        self.tokenRefreshAgeSeconds = tokenRefreshAgeSeconds
        self.tokenRetrySeconds = tokenRetrySeconds
        self.pairingWindowSeconds = pairingWindowSeconds
        self.bleShutdownDelaySeconds = bleShutdownDelaySeconds
        self.handshakeTimeoutSeconds = handshakeTimeoutSeconds
    }
}

/// Exponential reconnect backoff with a configurable auth-rejection floor.
public struct GadgetBackoff: Equatable, Sendable {
    public var failures: Int
    public var floor: TimeInterval

    public init(failures: Int = 0, floor: TimeInterval = 0) {
        self.failures = failures
        self.floor = floor
    }

    /// Computes and advances the next reconnect delay.
    public mutating func nextDelay(base: TimeInterval = 2.0, maxDelay: TimeInterval = 60.0) -> TimeInterval {
        let clampedExp = min(max(failures, 0), 16)
        let scaled = min(base * pow(2.0, Double(clampedExp)), maxDelay)
        failures += 1
        return max(scaled, floor)
    }

    /// Resets the backoff counter and floor after a healthy session.
    public mutating func reset() {
        failures = 0
        floor = 0
    }
}

// MARK: - Injectable BLE Handle

/// Handle controlling one BLE advertising and GATT session during setup.
public struct BLESetupHandle: Sendable {
    public let transport: any BLESetupTransport
    public let start: @Sendable () -> Void
    public let stop: @Sendable () -> Void

    public init(
        transport: any BLESetupTransport,
        start: @escaping @Sendable () -> Void,
        stop: @escaping @Sendable () -> Void
    ) {
        self.transport = transport
        self.start = start
        self.stop = stop
    }
}

/// Factory that creates a `BLESetupHandle` wired to `SetupController` callbacks.
public typealias BLESetupTransportFactory = @Sendable (
    _ localName: String,
    _ onWrite: @escaping @Sendable (Data) -> Void,
    _ onDisconnect: @escaping @Sendable () -> Void,
    _ onStateChange: @escaping @Sendable (BLEPeripheral.RadioState) -> Void
) -> BLESetupHandle

// MARK: - Internal Wake Signal

private final class AsyncWakeSignal: @unchecked Sendable {
    private let lock = NSLock()
    private var generation: UInt64 = 0
    private var waiters: [UUID: CheckedContinuation<Void, Never>] = [:]

    func currentGeneration() -> UInt64 {
        lock.withLock { generation }
    }

    func signal() {
        let toWake: [CheckedContinuation<Void, Never>] = lock.withLock {
            generation &+= 1
            let current = Array(waiters.values)
            waiters.removeAll()
            return current
        }
        for waiter in toWake {
            waiter.resume()
        }
    }

    func wait(since seenGeneration: UInt64, timeout: TimeInterval) async {
        let alreadySignaled: Bool = lock.withLock {
            generation != seenGeneration
        }
        if alreadySignaled || timeout <= 0 {
            return
        }

        let waiterID = UUID()
        let timer = Task {
            let nanos = UInt64(max(0.001, timeout) * 1_000_000_000)
            try? await Task.sleep(nanoseconds: nanos)
            let timedOut: CheckedContinuation<Void, Never>? = self.lock.withLock {
                self.waiters.removeValue(forKey: waiterID)
            }
            timedOut?.resume()
        }

        await withTaskCancellationHandler {
            await withCheckedContinuation { (continuation: CheckedContinuation<Void, Never>) in
                let wakeNow: Bool = self.lock.withLock {
                    if self.generation != seenGeneration {
                        return true
                    }
                    self.waiters[waiterID] = continuation
                    return false
                }
                if wakeNow {
                    continuation.resume()
                }
            }
        } onCancel: {
            let cancelled: CheckedContinuation<Void, Never>? = self.lock.withLock {
                self.waiters.removeValue(forKey: waiterID)
            }
            cancelled?.resume()
        }
        timer.cancel()
    }
}

// MARK: - GadgetService

/// Orchestrates BLE pairing, token rotation, VM selection, and Noise Link sessions with owner isolation.
public final class GadgetService: GadgetServiceProtocol, @unchecked Sendable {
    private final class ActivePairingAttempt: @unchecked Sendable {
        private let lock = NSLock()
        private var finished = false
        private var continuation: CheckedContinuation<SetupOutcome, Never>?
        private var result: SetupOutcome?
        private var savedCredentials: PairingCredentials?
        var controller: SetupController?
        var handle: BLESetupHandle?

        func recordSavedCredentials(_ credentials: PairingCredentials) {
            lock.withLock {
                savedCredentials = credentials
            }
        }

        func loadedSavedCredentials() -> PairingCredentials? {
            lock.withLock { savedCredentials }
        }

        func finish(_ outcome: SetupOutcome) {
            let cont: CheckedContinuation<SetupOutcome, Never>? = lock.withLock {
                guard !finished else { return nil }
                finished = true
                result = outcome
                let saved = continuation
                continuation = nil
                return saved
            }
            cont?.resume(returning: outcome)
        }

        func wait() async -> SetupOutcome {
            await withCheckedContinuation { continuation in
                let existing: SetupOutcome? = lock.withLock {
                    if let result {
                        return result
                    }
                    self.continuation = continuation
                    return nil
                }
                if let existing {
                    continuation.resume(returning: existing)
                }
            }
        }
    }

    private let configuration: GadgetServiceConfiguration
    private let identityStore: any IdentityStore
    private let credentialStore: any CredentialStore
    private let apiClient: any MuseAPIClientProtocol
    private let commandHandler: (any GadgetCommandHandler)?
    private let networkStatus: any SetupNetworkStatus
    private let tlsGuard: TLSGuard
    private let webSocketConnector: WebSocketConnector?
    private let bleTransportFactory: BLESetupTransportFactory
    private let wallClock: @Sendable () -> TimeInterval
    private let monotonicClock: @Sendable () -> TimeInterval
    private let logger: any GadgetLogger

    private let invokeSlots = AsyncSemaphore(value: LinkSessionConstants.maxConcurrentInvokes)
    private let wakeSignal = AsyncWakeSignal()
    private let stateLock = NSLock()

    private weak var delegateStorage: (any GadgetServiceDelegate)?
    private var identityStorage: GadgetIdentity
    private var sdkTokenStorage: SDKToken?
    private var sdkTokenChangeWarned = false
    private var lastRefreshAttempt: TimeInterval = -.infinity

    private var running = false
    private var stopRequested = false
    private var pairingActive = false
    private var activePairing: ActivePairingAttempt?
    private var activeSession: LinkSession?
    private var activeOwnerID: String?
    private var supervisionTask: Task<Void, Never>?

    private var snapshotStorage: GadgetServiceSnapshot

    /// Creates a `GadgetService` with injectable stores, API client, transport, and clocks.
    public init(
        configuration: GadgetServiceConfiguration = GadgetServiceConfiguration(),
        identity: GadgetIdentity? = nil,
        identityStore: any IdentityStore = KeychainIdentityStore(),
        credentialStore: any CredentialStore = KeychainCredentialStore(),
        apiClient: any MuseAPIClientProtocol = MuseAPIClient(),
        commandHandler: (any GadgetCommandHandler)? = nil,
        sdkToken: SDKToken? = nil,
        networkStatus: any SetupNetworkStatus = SystemNetworkStatus(),
        tlsGuard: TLSGuard = TLSGuard(),
        webSocketConnector: WebSocketConnector? = nil,
        bleTransportFactory: BLESetupTransportFactory? = nil,
        wallClock: @escaping @Sendable () -> TimeInterval = { Date().timeIntervalSince1970 },
        monotonicClock: @escaping @Sendable () -> TimeInterval = { ProcessInfo.processInfo.systemUptime },
        logger: any GadgetLogger = DefaultGadgetLogger(),
        delegate: (any GadgetServiceDelegate)? = nil
    ) {
        self.configuration = configuration
        self.identityStore = identityStore
        self.credentialStore = credentialStore
        self.apiClient = apiClient
        self.commandHandler = commandHandler
        self.sdkTokenStorage = sdkToken
        self.networkStatus = networkStatus
        self.tlsGuard = tlsGuard
        self.webSocketConnector = webSocketConnector
        self.bleTransportFactory = bleTransportFactory ?? Self.defaultBLETransportFactory(logger: logger)
        self.wallClock = wallClock
        self.monotonicClock = monotonicClock
        self.logger = logger
        self.delegateStorage = delegate

        let initialCredentials = try? credentialStore.loadCredentials()
        let resolvedIdentity: GadgetIdentity
        if let identity {
            resolvedIdentity = identity.withPairedNodeID(initialCredentials?.nodeID)
        } else if let loaded = try? GadgetIdentity.loadOrCreate(
            store: identityStore,
            pairedNodeID: initialCredentials?.nodeID
        ) {
            resolvedIdentity = loaded
        } else {
            let fallbackMAC = (try? GadgetIdentity.generateMAC()) ?? "02:00:00:00:00:01"
            resolvedIdentity = GadgetIdentity(mac: fallbackMAC, pairedNodeID: initialCredentials?.nodeID)
            logger.warning("service", "Could not access identity store during initialization; using temporary MAC")
        }
        self.identityStorage = resolvedIdentity

        let isPaired = initialCredentials != nil
        self.snapshotStorage = GadgetServiceSnapshot(
            state: isPaired ? .idle : .unpaired,
            isPaired: isPaired,
            nodeID: resolvedIdentity.nodeID,
            bleName: resolvedIdentity.bleName,
            museName: nil,
            vmName: nil,
            sdkTokenFingerprint: SDKToken.fingerprint(of: sdkToken),
            bluetoothState: .unknown,
            lastError: nil
        )
    }

    /// Delegate receiving service snapshots and pairing outcomes.
    public var delegate: (any GadgetServiceDelegate)? {
        get { stateLock.withLock { delegateStorage } }
        set { stateLock.withLock { delegateStorage = newValue } }
    }

    /// Latest immutable snapshot of service state.
    public var snapshot: GadgetServiceSnapshot {
        stateLock.withLock { snapshotStorage }
    }

    /// Active device identity bound to the current pairing when paired.
    public var identity: GadgetIdentity {
        stateLock.withLock { identityStorage }
    }

    /// Current SDK token configured for BLE pairing and token refresh.
    public var sdkToken: SDKToken? {
        stateLock.withLock { sdkTokenStorage }
    }

    /// Updates the SDK token used for future pairing and token refreshes.
    public func setSDKToken(_ token: SDKToken?) {
        stateLock.withLock {
            sdkTokenStorage = token
            sdkTokenChangeWarned = false
        }
        updateSnapshot { current in
            GadgetServiceSnapshot(
                state: current.state,
                isPaired: current.isPaired,
                nodeID: current.nodeID,
                bleName: current.bleName,
                museName: current.museName,
                vmName: current.vmName,
                sdkTokenFingerprint: SDKToken.fingerprint(of: token),
                bluetoothState: current.bluetoothState,
                lastError: current.lastError
            )
        }
    }

    // MARK: - Lifecycle

    /// Starts the background supervision loop that maintains the VM connection.
    public func start() {
        let shouldStart: Bool = stateLock.withLock {
            guard !running else { return false }
            running = true
            stopRequested = false
            return true
        }
        guard shouldStart else { return }

        let task = Task<Void, Never> { [weak self] in
            guard let self else { return }
            await self.supervisionLoop()
        }
        stateLock.withLock {
            supervisionTask = task
        }
    }

    /// Requests shutdown of any active pairing session, Link session, and supervision loop.
    public func stop() {
        let (session, pairingAttempt, loopTask): (LinkSession?, ActivePairingAttempt?, Task<Void, Never>?) = stateLock.withLock {
            stopRequested = true
            running = false
            let currentSession = activeSession
            activeSession = nil
            activeOwnerID = nil
            let currentPairing = activePairing
            let currentLoop = supervisionTask
            return (currentSession, currentPairing, currentLoop)
        }

        updateSnapshot { current in
            GadgetServiceSnapshot(
                state: .stopping,
                isPaired: current.isPaired,
                nodeID: current.nodeID,
                bleName: current.bleName,
                museName: current.museName,
                vmName: current.vmName,
                sdkTokenFingerprint: current.sdkTokenFingerprint,
                bluetoothState: current.bluetoothState,
                lastError: current.lastError
            )
        }

        pairingAttempt?.finish(.cancelled)
        session?.stop()
        wakeSignal.signal()
        loopTask?.cancel()
    }

    /// Stops the service and awaits completion of the supervision loop.
    public func stopAndWait() async {
        stop()
        let task = stateLock.withLock { supervisionTask }
        await task?.value
        stateLock.withLock {
            supervisionTask = nil
        }
        updateSnapshot { current in
            GadgetServiceSnapshot(
                state: current.isPaired ? .idle : .unpaired,
                isPaired: current.isPaired,
                nodeID: current.nodeID,
                bleName: current.bleName,
                museName: nil,
                vmName: nil,
                sdkTokenFingerprint: current.sdkTokenFingerprint,
                bluetoothState: current.bluetoothState,
                lastError: current.lastError
            )
        }
    }

    // MARK: - Pairing & Unpairing

    /// Opens BLE setup to pair this device with the Muse app.
    ///
    /// When `force` is true ("Pair again"), any active Link session stops immediately before BLE opens.
    public func startPairing(force: Bool = false) async -> SetupOutcome {
        if !force, (try? credentialStore.loadCredentials()) != nil {
            let outcome = SetupOutcome.alreadyPaired
            notifyPairingCompleted(outcome)
            return outcome
        }

        let (alreadyPairing, sessionToStop, baseIdentity, currentSDKToken): (Bool, LinkSession?, GadgetIdentity, SDKToken?) = stateLock.withLock {
            if pairingActive {
                return (true, nil, identityStorage, sdkTokenStorage)
            }
            pairingActive = true
            let oldSession = activeSession
            activeSession = nil
            activeOwnerID = nil
            return (false, oldSession, identityStorage, sdkTokenStorage)
        }

        if alreadyPairing {
            let outcome = SetupOutcome.failed(status: "error_operation_in_progress")
            notifyPairingCompleted(outcome)
            return outcome
        }

        // Stop any existing session immediately so no further frames go to the old owner.
        sessionToStop?.stop()
        wakeSignal.signal()

        let attempt = ActivePairingAttempt()
        stateLock.withLock {
            activePairing = attempt
        }

        let pairingSession = PairingSession(
            nodeID: baseIdentity.setupNodeID,
            deviceID: baseIdentity.deviceID,
            mac: baseIdentity.mac,
            firmwareVersion: configuration.version,
            sdkToken: currentSDKToken?.rawValue
        )

        let controllerBox = UncheckedBox<SetupController?>(nil)
        let handle = bleTransportFactory(
            baseIdentity.bleName,
            { packet in
                controllerBox.value?.onWrite(packet)
            },
            {
                controllerBox.value?.onDisconnect()
            },
            { [weak self] radioState in
                self?.updateBluetoothState(radioState)
            }
        )

        let controller = SetupController(
            pairing: pairingSession,
            identity: baseIdentity,
            version: configuration.version,
            transport: handle.transport,
            network: networkStatus,
            allowCustomHosts: configuration.allowCustomHosts,
            logger: logger,
            provision: { [weak self] credentials, commit in
                guard let self else {
                    throw ProvisionFailed("auth_failed")
                }
                let saved = try self.verifyAndSavePairing(
                    credentials: credentials,
                    commit: commit,
                    setupNodeID: baseIdentity.setupNodeID,
                    sdkToken: currentSDKToken
                )
                attempt.recordSavedCredentials(saved)
            },
            onComplete: {
                if let saved = attempt.loadedSavedCredentials() {
                    attempt.finish(.paired(saved))
                } else {
                    attempt.finish(.failed(status: "error_storage"))
                }
            }
        )
        controllerBox.value = controller
        attempt.controller = controller
        attempt.handle = handle

        updateSnapshot { current in
            GadgetServiceSnapshot(
                state: .pairing(bleName: baseIdentity.bleName),
                isPaired: (try? self.credentialStore.loadCredentials()) != nil,
                nodeID: baseIdentity.setupNodeID,
                bleName: baseIdentity.bleName,
                museName: nil,
                vmName: nil,
                sdkTokenFingerprint: SDKToken.fingerprint(of: currentSDKToken),
                bluetoothState: current.bluetoothState,
                lastError: nil
            )
        }

        controller.start()
        handle.start()

        let windowSeconds = configuration.pairingWindowSeconds
        let windowTask = Task {
            let nanos = UInt64(max(0.01, windowSeconds) * 1_000_000_000)
            try? await Task.sleep(nanoseconds: nanos)
            if !Task.isCancelled {
                attempt.finish(.windowClosed)
            }
        }

        let outcome = await attempt.wait()
        windowTask.cancel()

        if case .paired = outcome, configuration.bleShutdownDelaySeconds > 0 {
            let delayNanos = UInt64(configuration.bleShutdownDelaySeconds * 1_000_000_000)
            try? await Task.sleep(nanoseconds: delayNanos)
        }

        handle.stop()
        controller.stop()

        stateLock.withLock {
            pairingActive = false
            if activePairing === attempt {
                activePairing = nil
            }
            if case .paired(let saved) = outcome {
                identityStorage = identityStorage.withPairedNodeID(saved.nodeID)
                sdkTokenChangeWarned = false
                lastRefreshAttempt = -.infinity
            }
        }

        if case .paired(let saved) = outcome {
            updateSnapshot { current in
                GadgetServiceSnapshot(
                    state: .connecting(vmName: nil),
                    isPaired: true,
                    nodeID: saved.nodeID,
                    bleName: baseIdentity.bleName,
                    museName: nil,
                    vmName: nil,
                    sdkTokenFingerprint: current.sdkTokenFingerprint,
                    bluetoothState: current.bluetoothState,
                    lastError: nil
                )
            }
        } else {
            let stillPaired = (try? credentialStore.loadCredentials()) != nil
            let currentNodeID = stateLock.withLock { identityStorage.nodeID }
            updateSnapshot { current in
                GadgetServiceSnapshot(
                    state: stillPaired ? .idle : .unpaired,
                    isPaired: stillPaired,
                    nodeID: currentNodeID,
                    bleName: baseIdentity.bleName,
                    museName: nil,
                    vmName: nil,
                    sdkTokenFingerprint: current.sdkTokenFingerprint,
                    bluetoothState: current.bluetoothState,
                    lastError: nil
                )
            }
        }

        wakeSignal.signal()
        notifyPairingCompleted(outcome)
        return outcome
    }

    /// Cancels an active BLE pairing window immediately.
    public func cancelPairing() {
        let attempt = stateLock.withLock { activePairing }
        attempt?.finish(.cancelled)
    }

    /// Unpairs the device locally, stops any active Link session, and wipes owner credentials.
    public func unpair() async {
        let (session, attempt): (LinkSession?, ActivePairingAttempt?) = stateLock.withLock {
            let s = activeSession
            activeSession = nil
            activeOwnerID = nil
            return (s, activePairing)
        }

        attempt?.finish(.cancelled)
        session?.stop()

        do {
            _ = try credentialStore.forgetOwner(expectedOwnerID: nil)
        } catch {
            logger.error("service", "Failed to wipe pairing credentials: \(error)")
        }

        let nextIdentity: GadgetIdentity = stateLock.withLock {
            identityStorage = identityStorage.withPairedNodeID(nil)
            sdkTokenChangeWarned = false
            lastRefreshAttempt = -.infinity
            return identityStorage
        }

        updateSnapshot { current in
            GadgetServiceSnapshot(
                state: .unpaired,
                isPaired: false,
                nodeID: nextIdentity.nodeID,
                bleName: nextIdentity.bleName,
                museName: nil,
                vmName: nil,
                sdkTokenFingerprint: current.sdkTokenFingerprint,
                bluetoothState: current.bluetoothState,
                lastError: nil
            )
        }
        wakeSignal.signal()
    }

    /// Notifies the service that persisted credentials changed externally.
    public func notifyCredentialsChanged() {
        let (session, ownerID) = stateLock.withLock { (activeSession, activeOwnerID) }
        if let ownerID, !credentialStore.isCurrentOwner(ownerID) {
            session?.stop()
        }
        wakeSignal.signal()
    }

    // MARK: - Supervision Loop

    private func supervisionLoop() async {
        var backoff = GadgetBackoff()
        var tokenRejected = false

        while !isStopping() && !Task.isCancelled {
            let genBeforeRead = wakeSignal.currentGeneration()

            if isPairingActive() {
                await wakeSignal.wait(since: genBeforeRead, timeout: configuration.ownerPollSeconds)
                continue
            }

            let loadedPairing: PairingCredentials?
            do {
                loadedPairing = try credentialStore.loadCredentials()
            } catch {
                logger.warning("service", "Could not load pairing credentials: \(error)")
                await wakeSignal.wait(since: genBeforeRead, timeout: configuration.unpairedPollSeconds)
                continue
            }

            guard var pairing = loadedPairing else {
                tokenRejected = false
                backoff.reset()
                let currentIdentity: GadgetIdentity = stateLock.withLock {
                    identityStorage = identityStorage.withPairedNodeID(nil)
                    return identityStorage
                }
                updateSnapshot { current in
                    GadgetServiceSnapshot(
                        state: .unpaired,
                        isPaired: false,
                        nodeID: currentIdentity.nodeID,
                        bleName: currentIdentity.bleName,
                        museName: nil,
                        vmName: nil,
                        sdkTokenFingerprint: current.sdkTokenFingerprint,
                        bluetoothState: current.bluetoothState,
                        lastError: nil
                    )
                }
                await wakeSignal.wait(since: genBeforeRead, timeout: configuration.unpairedPollSeconds)
                continue
            }

            if let problem = Self.validateStoredPairing(pairing) {
                logger.warning("service", "\(problem) Pair again to replace credentials.")
                updateSnapshot { current in
                    GadgetServiceSnapshot(
                        state: .unpaired,
                        isPaired: false,
                        nodeID: current.nodeID,
                        bleName: current.bleName,
                        museName: nil,
                        vmName: nil,
                        sdkTokenFingerprint: current.sdkTokenFingerprint,
                        bluetoothState: current.bluetoothState,
                        lastError: problem
                    )
                }
                await wakeSignal.wait(since: genBeforeRead, timeout: configuration.unpairedPollSeconds)
                continue
            }

            let activeIdentity: GadgetIdentity = stateLock.withLock {
                identityStorage = identityStorage.withPairedNodeID(pairing.nodeID)
                return identityStorage
            }
            warnIfSDKTokenChanged(pairing: pairing)

            guard let refreshed = await maybeRefresh(pairing: pairing, identity: activeIdentity, force: false) else {
                if credentialStore.isCurrentOwner(pairing.ownerID) {
                    await wakeSignal.wait(since: genBeforeRead, timeout: configuration.tokenRetrySeconds)
                }
                continue
            }
            pairing = refreshed

            if isStopping() || isPairingActive() || !credentialStore.isCurrentOwner(pairing.ownerID) {
                continue
            }

            let vms: [VMInfo]
            do {
                vms = try await apiClient.fetchVMs(
                    accessToken: pairing.accessToken,
                    apiURLV2: pairing.apiURLV2
                )
            } catch MuseAPIError.unauthorized {
                logger.warning("service", "Device token rejected by Muse API; forcing refresh")
                let forced = await maybeRefresh(pairing: pairing, identity: activeIdentity, force: true)
                if forced == nil {
                    if credentialStore.isCurrentOwner(pairing.ownerID) {
                        await wakeSignal.wait(since: genBeforeRead, timeout: configuration.tokenRetrySeconds)
                    }
                } else if tokenRejected {
                    backoff.floor = configuration.authBackoffMinSeconds
                    let delay = backoff.nextDelay(
                        base: configuration.backoffBaseSeconds,
                        maxDelay: configuration.backoffMaxSeconds
                    )
                    updateReconnectingState(delay: delay, reason: "unauthorized")
                    await wakeSignal.wait(since: genBeforeRead, timeout: delay)
                }
                tokenRejected = true
                continue
            } catch {
                logger.warning("service", "VM lookup failed: \(error)")
                let delay = backoff.nextDelay(
                    base: configuration.backoffBaseSeconds,
                    maxDelay: configuration.backoffMaxSeconds
                )
                updateReconnectingState(delay: delay, reason: "vm_lookup_failed")
                await wakeSignal.wait(since: genBeforeRead, timeout: delay)
                continue
            }

            tokenRejected = false

            guard let selectedVM = MuseAPIClient.selectVM(from: vms, preferredVMID: pairing.preferredVMID),
                  let vmSessionID = MuseAPIClient.vmSessionID(for: selectedVM)
            else {
                logger.warning("service", "No connectable VM found in VM list")
                let delay = backoff.nextDelay(
                    base: configuration.backoffBaseSeconds,
                    maxDelay: configuration.backoffMaxSeconds
                )
                updateReconnectingState(delay: delay, reason: "no_vm")
                await wakeSignal.wait(since: genBeforeRead, timeout: delay)
                continue
            }

            if isStopping() || isPairingActive() || !credentialStore.isCurrentOwner(pairing.ownerID) {
                continue
            }

            let (outcome, lasted, ownerGone) = await runOneSession(
                vm: selectedVM,
                vmSessionID: vmSessionID,
                pairing: pairing,
                identity: activeIdentity
            )

            if isStopping() || Task.isCancelled {
                return
            }

            if ownerGone || !credentialStore.isCurrentOwner(pairing.ownerID) {
                // Ownership changed while this session ran; re-read current state immediately.
                backoff.reset()
                continue
            }

            if outcome == .stopped {
                if isPairingActive() {
                    continue
                }
                return
            }

            if outcome == .unpaired {
                let removed = (try? credentialStore.forgetOwner(expectedOwnerID: pairing.ownerID)) ?? false
                if removed {
                    logger.warning("service", "Pairing removed by Muse; waiting for new pairing")
                } else {
                    logger.warning("service", "Stale unpair ignored because a newer pairing exists")
                }
                backoff.reset()
                continue
            }

            let healthy = lasted >= configuration.healthySessionSeconds
            if healthy {
                backoff.reset()
            }
            if outcome == .authRejected || outcome == .forbidden {
                backoff.floor = configuration.authBackoffMinSeconds
            }
            let delay = (healthy && outcome == .closed)
                ? configuration.healthyReconnectSeconds
                : backoff.nextDelay(
                    base: configuration.backoffBaseSeconds,
                    maxDelay: configuration.backoffMaxSeconds
                )
            logger.info("service", "Reconnecting in \(Int(delay))s after \(outcome.rawValue)")
            updateReconnectingState(delay: delay, reason: outcome.rawValue)
            await wakeSignal.wait(since: wakeSignal.currentGeneration(), timeout: delay)
        }
    }

    // MARK: - Single LinkSession Execution

    private func runOneSession(
        vm: VMInfo,
        vmSessionID: String,
        pairing: PairingCredentials,
        identity: GadgetIdentity
    ) async -> (outcome: ControlOutcome, lasted: TimeInterval, ownerGone: Bool) {
        let ownerID = pairing.ownerID
        let store = credentialStore
        let ownerGuard: @Sendable () -> Bool = {
            store.isCurrentOwner(ownerID)
        }

        let resolvedNoiseHost = ServerHosts.resolvedNoiseHost(
            pairing.noiseHost,
            allowCustomHosts: configuration.allowCustomHosts,
            logger: logger
        )
        let vmDisplayName = vm.vmName.isEmpty ? vmSessionID : vm.vmName
        let descriptor = buildDeviceDescriptor(identity: identity)

        let sessionBox = UncheckedBox<LinkSession?>(nil)
        let remoteUnpairInProgress = UncheckedBox(false)
        let session = LinkSession(
            noiseHost: resolvedNoiseHost,
            vmID: vmSessionID,
            vmAuthToken: vm.vmAuthToken,
            device: descriptor,
            commandHandler: commandHandler,
            invokeSlots: invokeSlots,
            ownerGuard: ownerGuard,
            tlsDelegate: tlsGuard,
            connector: webSocketConnector,
            logger: logger,
            handshakeTimeout: configuration.handshakeTimeoutSeconds,
            onMuseName: { [weak self] name in
                guard let self, store.isCurrentOwner(ownerID) else { return }
                let isCurrentSession = self.stateLock.withLock { self.activeSession === sessionBox.value }
                guard isCurrentSession else { return }
                self.updateSnapshot { current in
                    GadgetServiceSnapshot(
                        state: .connected(museName: name, vmName: vmDisplayName),
                        isPaired: true,
                        nodeID: identity.nodeID,
                        bleName: identity.bleName,
                        museName: name,
                        vmName: vmDisplayName,
                        sdkTokenFingerprint: current.sdkTokenFingerprint,
                        bluetoothState: current.bluetoothState,
                        lastError: nil
                    )
                }
            },
            onRemoteUnpair: { [weak self] in
                guard store.isCurrentOwner(ownerID) else { return false }
                remoteUnpairInProgress.value = true
                do {
                    let removed = try store.forgetOwner(expectedOwnerID: ownerID)
                    if removed {
                        self?.logger.warning("service", "Cleared pairing credentials for device.unpair")
                    } else {
                        remoteUnpairInProgress.value = false
                    }
                    return removed
                } catch {
                    remoteUnpairInProgress.value = false
                    self?.logger.error("service", "Failed to clear credentials for device.unpair: \(error)")
                    return false
                }
            }
        )
        sessionBox.value = session

        let delegateBridge = SessionStateBridge { [weak self] newState in
            guard let self, store.isCurrentOwner(ownerID) else { return }
            let isCurrentSession = self.stateLock.withLock { self.activeSession === session }
            guard isCurrentSession else { return }
            switch newState {
            case .connecting, .handshaking, .registering:
                self.updateSnapshot { current in
                    GadgetServiceSnapshot(
                        state: .connecting(vmName: vmDisplayName),
                        isPaired: true,
                        nodeID: identity.nodeID,
                        bleName: identity.bleName,
                        museName: current.museName,
                        vmName: vmDisplayName,
                        sdkTokenFingerprint: current.sdkTokenFingerprint,
                        bluetoothState: current.bluetoothState,
                        lastError: nil
                    )
                }
            case .connected:
                self.updateSnapshot { current in
                    GadgetServiceSnapshot(
                        state: .connected(museName: current.museName, vmName: vmDisplayName),
                        isPaired: true,
                        nodeID: identity.nodeID,
                        bleName: identity.bleName,
                        museName: current.museName,
                        vmName: vmDisplayName,
                        sdkTokenFingerprint: current.sdkTokenFingerprint,
                        bluetoothState: current.bluetoothState,
                        lastError: nil
                    )
                }
            case .stopping, .disconnected:
                break
            }
        }
        session.delegate = delegateBridge

        let canAttach: Bool = stateLock.withLock {
            guard !stopRequested, !pairingActive, store.isCurrentOwner(ownerID) else {
                return false
            }
            activeSession = session
            activeOwnerID = ownerID
            return true
        }
        guard canAttach else {
            return (.stopped, 0, !store.isCurrentOwner(ownerID))
        }

        logger.info("service", "Connecting to VM \(vmDisplayName)")
        updateSnapshot { current in
            GadgetServiceSnapshot(
                state: .connecting(vmName: vmDisplayName),
                isPaired: true,
                nodeID: identity.nodeID,
                bleName: identity.bleName,
                museName: nil,
                vmName: vmDisplayName,
                sdkTokenFingerprint: current.sdkTokenFingerprint,
                bluetoothState: current.bluetoothState,
                lastError: nil
            )
        }

        let ownerGoneFlag = UncheckedBox(false)
        let pollInterval = configuration.ownerPollSeconds
        let watcher = Task { [weak self] in
            while !Task.isCancelled {
                guard let self else { return }
                if self.isStopping() || self.isPairingActive() {
                    session.stop()
                    return
                }
                if !store.isCurrentOwner(ownerID) {
                    // Let device.unpair finish flushing its link.result ACK unless a new owner replaced it.
                    let replacedByNewOwner = (try? store.loadCredentials()) != nil
                    if remoteUnpairInProgress.value && !replacedByNewOwner {
                        let gen = self.wakeSignal.currentGeneration()
                        await self.wakeSignal.wait(since: gen, timeout: pollInterval)
                        continue
                    }
                    ownerGoneFlag.value = true
                    self.stateLock.withLock {
                        if self.activeSession === session {
                            self.activeSession = nil
                            self.activeOwnerID = nil
                        }
                    }
                    self.logger.warning("service", "Pairing removed or replaced; stopping active session")
                    session.stop()
                    return
                }
                let gen = self.wakeSignal.currentGeneration()
                await self.wakeSignal.wait(since: gen, timeout: pollInterval)
            }
        }

        let outcome = await session.run()
        watcher.cancel()
        _ = delegateBridge // Keep strong reference alive until session.run() returns.

        stateLock.withLock {
            if activeSession === session {
                activeSession = nil
                activeOwnerID = nil
            }
        }

        let lasted: TimeInterval
        if let registeredAt = session.registeredAt {
            lasted = max(0, monotonicClock() - registeredAt)
        } else {
            lasted = 0
        }
        let ownerGone = ownerGoneFlag.value || (!remoteUnpairInProgress.value && !store.isCurrentOwner(ownerID))
        return (outcome, lasted, ownerGone)
    }

    // MARK: - Token Rotation

    private func maybeRefresh(
        pairing: PairingCredentials,
        identity: GadgetIdentity,
        force: Bool
    ) async -> PairingCredentials? {
        let nowWall = wallClock()
        let nowMono = monotonicClock()

        if !force && pairing.accessTokenSavedAt > nowWall - configuration.tokenRefreshAgeSeconds {
            return pairing
        }
        let lastAttempt = stateLock.withLock { lastRefreshAttempt }
        if !force && (nowMono - lastAttempt) < configuration.tokenRetrySeconds {
            return pairing
        }
        stateLock.withLock {
            lastRefreshAttempt = nowMono
        }

        let currentSDKToken = stateLock.withLock { sdkTokenStorage }
        do {
            let rotatedPair = try await apiClient.refreshDeviceToken(
                refreshToken: pairing.refreshToken,
                deviceID: identity.nodeID,
                apiURLV2: pairing.apiURLV2,
                sdkToken: currentSDKToken
            )
            let updated = try credentialStore.updateRotatedTokens(
                accessToken: rotatedPair.accessToken,
                refreshToken: rotatedPair.refreshToken,
                savedAt: wallClock(),
                expectedOwnerID: pairing.ownerID
            )
            guard let updated else {
                logger.warning("service", "Pairing changed during token rotation; discarding rotated tokens")
                return nil
            }
            logger.info("service", "Device token rotated")
            return updated
        } catch MuseAPIError.unauthorized {
            let removed = (try? credentialStore.forgetOwner(expectedOwnerID: pairing.ownerID)) ?? false
            if removed {
                logger.error("service", "Refresh rejected with HTTP 401; wiped pairing credentials")
            } else {
                logger.warning("service", "Stale refresh HTTP 401 ignored because pairing changed")
            }
            return nil
        } catch {
            logger.warning("service", "Device token refresh failed transiently: \(error)")
            return force ? nil : pairing
        }
    }

    // MARK: - BLE Provisioning Verification

    private func verifyAndSavePairing(
        credentials: PairingCredentials,
        commit: @escaping SetupController.CommitBlock,
        setupNodeID: String,
        sdkToken: SDKToken?
    ) throws -> PairingCredentials {
        let apiURL = Self.sanitizedAPIURL(credentials.apiURL, allowCustomHosts: configuration.allowCustomHosts)
        let apiURLV2 = Self.sanitizedAPIURL(credentials.apiURLV2, allowCustomHosts: configuration.allowCustomHosts)

        let vmsResult = UncheckedBox<Result<[VMInfo], Error>>(.failure(ProvisionFailed("auth_failed")))
        let semaphore = DispatchSemaphore(value: 0)
        let client = apiClient
        let accessToken = credentials.accessToken
        Task {
            do {
                let vms = try await client.fetchVMs(accessToken: accessToken, apiURLV2: apiURLV2)
                vmsResult.value = .success(vms)
            } catch {
                vmsResult.value = .failure(error)
            }
            semaphore.signal()
        }
        semaphore.wait()

        switch vmsResult.value {
        case .success(let vms) where !vms.isEmpty:
            break
        case .success:
            logger.warning("service", "Provisioned device token returned zero VMs")
            throw ProvisionFailed("auth_failed")
        case .failure(let error):
            logger.warning("service", "Provisioned device token verification failed: \(error)")
            throw ProvisionFailed("auth_failed")
        }

        let record = PairingCredentials(
            accessToken: credentials.accessToken,
            refreshToken: credentials.refreshToken,
            tokenType: "device",
            username: credentials.username,
            apiURL: apiURL,
            apiURLV2: apiURLV2,
            noiseHost: credentials.noiseHost,
            nodeID: setupNodeID,
            preferredVMID: credentials.preferredVMID,
            accessTokenSavedAt: wallClock(),
            sdkTokenHint: sdkToken?.hint ?? "none",
            pairingID: ""
        )

        let savedBox = UncheckedBox<PairingCredentials?>(nil)
        let committed = commit {
            do {
                savedBox.value = try self.credentialStore.saveNewPairing(record)
                return true
            } catch {
                self.logger.error("service", "Failed to save new pairing credentials: \(error)")
                return false
            }
        }
        guard committed, let saved = savedBox.value else {
            throw ProvisionFailed("error_storage")
        }
        return saved
    }

    // MARK: - Helpers

    private func buildDeviceDescriptor(identity: GadgetIdentity) -> DeviceDescriptor {
        DeviceDescriptor(
            nodeID: identity.nodeID,
            displayName: configuration.displayName,
            platform: configuration.platform,
            version: configuration.version,
            deviceFamily: configuration.deviceFamily,
            modelID: configuration.modelID,
            modelName: configuration.modelName,
            guide: configuration.guide,
            isWakeupSupported: false,
            commands: commandHandler?.commandSpecs ?? []
        )
    }

    private func warnIfSDKTokenChanged(pairing: PairingCredentials) {
        let shouldWarn: Bool = stateLock.withLock {
            guard !sdkTokenChangeWarned else { return false }
            let currentHint = sdkTokenStorage?.hint ?? "none"
            guard pairing.sdkTokenHint != currentHint else { return false }
            sdkTokenChangeWarned = true
            return true
        }
        if shouldWarn {
            logger.warning("service", "Paired with a different SDK token; pair again to apply the current token")
        }
    }

    private func isStopping() -> Bool {
        stateLock.withLock { stopRequested }
    }

    private func isPairingActive() -> Bool {
        stateLock.withLock { pairingActive }
    }

    private func updateBluetoothState(_ radioState: BLEPeripheral.RadioState) {
        updateSnapshot { current in
            GadgetServiceSnapshot(
                state: current.state,
                isPaired: current.isPaired,
                nodeID: current.nodeID,
                bleName: current.bleName,
                museName: current.museName,
                vmName: current.vmName,
                sdkTokenFingerprint: current.sdkTokenFingerprint,
                bluetoothState: radioState,
                lastError: current.lastError
            )
        }
    }

    private func updateReconnectingState(delay: TimeInterval, reason: String) {
        updateSnapshot { current in
            GadgetServiceSnapshot(
                state: .reconnecting(delaySeconds: delay, reason: reason),
                isPaired: current.isPaired,
                nodeID: current.nodeID,
                bleName: current.bleName,
                museName: nil,
                vmName: current.vmName,
                sdkTokenFingerprint: current.sdkTokenFingerprint,
                bluetoothState: current.bluetoothState,
                lastError: reason
            )
        }
    }

    private func updateSnapshot(_ transform: (GadgetServiceSnapshot) -> GadgetServiceSnapshot) {
        let (next, delegateToNotify): (GadgetServiceSnapshot, (any GadgetServiceDelegate)?) = stateLock.withLock {
            let updated = transform(snapshotStorage)
            snapshotStorage = updated
            return (updated, delegateStorage)
        }
        delegateToNotify?.gadgetService(self, didUpdateSnapshot: next)
    }

    private func notifyPairingCompleted(_ outcome: SetupOutcome) {
        let delegateToNotify = stateLock.withLock { delegateStorage }
        delegateToNotify?.gadgetService(self, didCompletePairing: outcome)
    }

    private static func validateStoredPairing(_ pairing: PairingCredentials) -> String? {
        if pairing.accessToken.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            || pairing.refreshToken.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        {
            return "Saved pairing lacks device tokens."
        }
        if !pairing.accessTokenSavedAt.isFinite || pairing.accessTokenSavedAt < 0 {
            return "Saved pairing has an invalid token timestamp."
        }
        if !GadgetIdentity.isValidNodeID(pairing.nodeID) {
            return "Saved pairing has no valid node identifier."
        }
        return nil
    }

    private static func sanitizedAPIURL(_ raw: String, allowCustomHosts: Bool) -> String {
        if raw.hasPrefix("https://") {
            return raw
        }
        if allowCustomHosts && raw.hasPrefix("http://") {
            return raw
        }
        return ""
    }

    private static func defaultBLETransportFactory(logger: any GadgetLogger) -> BLESetupTransportFactory {
        { localName, onWrite, onDisconnect, onStateChange in
            let peripheral = BLEPeripheral(
                localName: localName,
                logger: logger,
                onWrite: onWrite,
                onDisconnect: onDisconnect,
                onStateChange: onStateChange
            )
            return BLESetupHandle(
                transport: peripheral,
                start: { peripheral.start() },
                stop: { peripheral.stop() }
            )
        }
    }
}

// MARK: - Internal Helpers

private final class UncheckedBox<T>: @unchecked Sendable {
    private let lock = NSLock()
    private var storage: T

    init(_ initial: T) {
        self.storage = initial
    }

    var value: T {
        get { lock.withLock { storage } }
        set { lock.withLock { storage = newValue } }
    }
}

private final class SessionStateBridge: LinkSessionDelegate, @unchecked Sendable {
    private let onStateChange: @Sendable (LinkSessionState) -> Void

    init(onStateChange: @escaping @Sendable (LinkSessionState) -> Void) {
        self.onStateChange = onStateChange
    }

    func linkSession(_ sessionID: String, didChangeState state: LinkSessionState) {
        onStateChange(state)
    }
}
