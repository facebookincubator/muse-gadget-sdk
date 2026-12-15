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
import Security

/// Rotated device access and refresh tokens returned by `POST /device_token/refresh`.
public struct TokenPair: Codable, Equatable, Sendable, CustomStringConvertible, CustomDebugStringConvertible {
    public let accessToken: String
    public let refreshToken: String

    public init(accessToken: String, refreshToken: String) {
        self.accessToken = accessToken
        self.refreshToken = refreshToken
    }

    public var description: String {
        "TokenPair(accessToken: <redacted>, refreshToken: <redacted>)"
    }

    public var debugDescription: String { description }
}

/// REST API client interface for Muse VM lookup and device token refresh.
public protocol MuseAPIClientProtocol: Sendable {
    func fetchVMs(accessToken: String, apiURLV2: String?) async throws -> [VMInfo]
    func refreshDeviceToken(
        refreshToken: String,
        deviceID: String,
        apiURLV2: String?,
        sdkToken: SDKToken?
    ) async throws -> TokenPair
}

public extension VMInfo {
    /// Returns the session VM identifier derived from `vmID` or the first label of `vmURL`.
    var sessionID: String? {
        MuseAPIClient.vmSessionID(for: self)
    }
}

/// Client for Muse device REST endpoints (`GET /fetch_vms` and `POST /device_token/refresh`).
public final class MuseAPIClient: MuseAPIClientProtocol, @unchecked Sendable {
    public static let requestTimeoutSeconds: TimeInterval = 15

    private let session: URLSession
    private let ownsSession: Bool
    private let allowCustomHosts: Bool
    private let userAgent: String
    private let logger: GadgetLogger

    public init(
        session: URLSession? = nil,
        tlsGuard: TLSGuard = TLSGuard(),
        allowCustomHosts: Bool = false,
        userAgent: String = MuseAPIClient.defaultUserAgent(),
        logger: GadgetLogger = DefaultGadgetLogger()
    ) {
        self.allowCustomHosts = allowCustomHosts
        self.userAgent = userAgent
        self.logger = logger
        if let session {
            self.session = session
            self.ownsSession = false
        } else {
            let configuration = URLSessionConfiguration.ephemeral
            configuration.timeoutIntervalForRequest = Self.requestTimeoutSeconds
            configuration.timeoutIntervalForResource = Self.requestTimeoutSeconds * 2
            configuration.httpShouldSetCookies = false
            configuration.urlCache = nil
            self.session = URLSession(
                configuration: configuration,
                delegate: tlsGuard,
                delegateQueue: nil
            )
            self.ownsSession = true
        }
    }

    deinit {
        if ownsSession {
            session.finishTasksAndInvalidate()
        }
    }

    /// Builds a platform User-Agent string matching the SDK convention.
    public static func defaultUserAgent() -> String {
        let osVersion = ProcessInfo.processInfo.operatingSystemVersionString
        #if os(iOS)
        let platform = "iOS"
        #elseif os(macOS)
        let platform = "macOS"
        #else
        let platform = "Apple"
        #endif
        return "musegadget/\(MuseGadgetConstants.sdkVersion) (\(platform); \(osVersion))"
    }

    /// Derives the VM session identifier: explicit `vmID`, else first hostname label of `vmURL`.
    public static func vmSessionID(for vm: VMInfo) -> String? {
        if !vm.vmID.isEmpty {
            return vm.vmID
        }
        guard let sep = vm.vmURL.range(of: "://") else {
            return nil
        }
        let hostAndRest = vm.vmURL[sep.upperBound...]
        guard let dot = hostAndRest.firstIndex(of: ".") else {
            return nil
        }
        let label = String(hostAndRest[..<dot])
        guard isValidVMLabel(label) else {
            return nil
        }
        return label
    }

    /// Selects a VM matching `protocols/test-vectors/vm-select-v1.json`.
    ///
    /// Explicit `vmID` matches take priority over an earlier entry whose URL label matches.
    public static func selectVM(from vms: [VMInfo], preferredVMID: String? = nil) -> VMInfo? {
        if let preferred = preferredVMID, !preferred.isEmpty {
            if let explicitMatch = vms.first(where: { !$0.vmID.isEmpty && $0.vmID == preferred }) {
                return explicitMatch
            }
            if let urlLabelMatch = vms.first(where: { $0.vmID.isEmpty && vmSessionID(for: $0) == preferred }) {
                return urlLabelMatch
            }
        }
        if let defaultVM = vms.first(where: { $0.isDefault }) {
            return defaultVM
        }
        return vms.first
    }

    /// Formats the refresh Authorization header using the token suffix after the last colon.
    public static func refreshAuthorizationHeader(for refreshToken: String) -> String {
        let rawRefresh = refreshToken
            .split(separator: ":", omittingEmptySubsequences: false)
            .last
            .map(String.init) ?? refreshToken
        return "Bearer hatch_refresh:\(rawRefresh)"
    }

    /// Parses a `GET /fetch_vms` JSON response body.
    public static func parseFetchVMsResponse(_ data: Data) throws -> [VMInfo] {
        guard let root = CompactJSON.decodeObject(data) else {
            throw MuseAPIError.invalidResponse("Response is not a JSON object")
        }

        let errorTitle = extractNonEmptyString(root["error_title"])
        let errorCode = extractNonEmptyScalar(root["backend_error_code"])
        if !errorTitle.isEmpty || !errorCode.isEmpty {
            throw MuseAPIError.backendError(title: errorTitle, code: errorCode)
        }

        guard case .array(let vmList) = root["vm_list"] else {
            throw MuseAPIError.invalidResponse("Missing vm_list array")
        }

        var vms: [VMInfo] = []
        vms.reserveCapacity(vmList.count)
        for item in vmList {
            guard case .object(let entry) = item else { continue }
            let wsURL = ServerHosts.coerceText(entry["vm_ws_url"])
            let fallbackURL = ServerHosts.coerceText(entry["vm_url"])
            let vmURL = wsURL.isEmpty ? fallbackURL : wsURL
            let vmAuthToken = ServerHosts.coerceText(entry["vm_auth_token"])
            guard !vmURL.isEmpty, !vmAuthToken.isEmpty else { continue }

            let vmName = ServerHosts.coerceText(entry["vm_name"])
            let vmID = ServerHosts.coerceText(entry["vm_id"])
            let isDefault = entry["default"]?.boolValue ?? false

            vms.append(VMInfo(
                vmURL: vmURL,
                vmAuthToken: vmAuthToken,
                vmName: vmName,
                vmID: vmID,
                isDefault: isDefault
            ))
        }
        return vms
    }

    /// Parses a `POST /device_token/refresh` JSON response body, unwrapping optional `payload`.
    public static func parseRefreshResponse(_ data: Data) throws -> TokenPair {
        guard var root = CompactJSON.decodeObject(data) else {
            throw MuseAPIError.invalidResponse("Refresh response is not a JSON object")
        }
        if case .object(let payload) = root["payload"] {
            root = payload
        }
        let accessToken = ServerHosts.coerceText(root["access_token"])
        let refreshToken = ServerHosts.coerceText(root["refresh_token"])
        guard !accessToken.isEmpty, !refreshToken.isEmpty else {
            throw MuseAPIError.missingTokens
        }
        return TokenPair(accessToken: accessToken, refreshToken: refreshToken)
    }

    /// Fetches the list of leased VMs for the paired device token.
    public func fetchVMs(accessToken: String, apiURLV2: String? = nil) async throws -> [VMInfo] {
        let url = try ServerHosts.fetchVMsURL(
            apiURLV2: apiURLV2,
            allowCustomHosts: allowCustomHosts,
            logger: logger
        )
        var request = URLRequest(url: url)
        request.httpMethod = "GET"
        request.timeoutInterval = Self.requestTimeoutSeconds
        request.setValue("Bearer \(accessToken)", forHTTPHeaderField: "Authorization")
        request.setValue(MuseGadgetConstants.apiVersion, forHTTPHeaderField: "X-API-Version")
        request.setValue(userAgent, forHTTPHeaderField: "User-Agent")

        let (data, status) = try await performRequest(request)
        try validateHTTPStatus(status)
        let vms = try Self.parseFetchVMsResponse(data)
        logger.info("MuseAPI", "Fetched \(vms.count) leased VMs.")
        return vms
    }

    /// Rotates the device access and refresh tokens using only the refresh token.
    public func refreshDeviceToken(
        refreshToken: String,
        deviceID: String,
        apiURLV2: String? = nil,
        sdkToken: SDKToken? = nil
    ) async throws -> TokenPair {
        let url = try ServerHosts.tokenRefreshURL(
            apiURLV2: apiURLV2,
            allowCustomHosts: allowCustomHosts,
            logger: logger
        )
        var bodyObject: [String: JSONValue] = [
            "device_id": .string(deviceID),
        ]
        if let sdkToken {
            bodyObject["sdk_token"] = .string(sdkToken.rawValue)
        }
        guard let bodyString = CompactJSON.encodeObject(bodyObject) else {
            throw MuseAPIError.invalidResponse("Cannot encode refresh request body")
        }

        var request = URLRequest(url: url)
        request.httpMethod = "POST"
        request.timeoutInterval = Self.requestTimeoutSeconds
        request.setValue(Self.refreshAuthorizationHeader(for: refreshToken), forHTTPHeaderField: "Authorization")
        request.setValue("application/json", forHTTPHeaderField: "Content-Type")
        request.setValue(userAgent, forHTTPHeaderField: "User-Agent")
        request.httpBody = Data(bodyString.utf8)

        let (data, status) = try await performRequest(request)
        try validateHTTPStatus(status)
        return try Self.parseRefreshResponse(data)
    }

    // MARK: - Private Helpers

    private func performRequest(_ request: URLRequest) async throws -> (Data, Int) {
        do {
            let (data, response) = try await session.data(for: request)
            guard let http = response as? HTTPURLResponse else {
                throw MuseAPIError.invalidResponse("Missing HTTP response")
            }
            return (data, http.statusCode)
        } catch let error as MuseAPIError {
            throw error
        } catch let urlError as URLError {
            if urlError.code == .serverCertificateUntrusted
                || urlError.code == .serverCertificateHasBadDate
                || urlError.code == .serverCertificateHasUnknownRoot
                || urlError.code == .serverCertificateNotYetValid
                || urlError.code == .secureConnectionFailed
                || urlError.code == .cancelled
            {
                throw MuseAPIError.untrustedCertificate(urlError.localizedDescription)
            }
            throw MuseAPIError.transportError(urlError.localizedDescription)
        } catch {
            throw MuseAPIError.transportError(error.localizedDescription)
        }
    }

    private func validateHTTPStatus(_ status: Int) throws {
        switch status {
        case 200..<300:
            return
        case 300..<400:
            throw MuseAPIError.redirectBlocked(status: status, reason: "Redirect not followed")
        case 401:
            throw MuseAPIError.unauthorized
        case 403:
            throw MuseAPIError.forbidden
        default:
            throw MuseAPIError.httpStatus(status)
        }
    }

    private static func isValidVMLabel(_ label: String) -> Bool {
        let bytes = Array(label.utf8)
        guard !bytes.isEmpty else { return false }
        for b in bytes {
            let isUpper = b >= 0x41 && b <= 0x5A
            let isLower = b >= 0x61 && b <= 0x7A
            let isDigit = b >= 0x30 && b <= 0x39
            let isDash = b == 0x2D
            if !(isUpper || isLower || isDigit || isDash) {
                return false
            }
        }
        return true
    }

    private static func extractNonEmptyString(_ value: JSONValue?) -> String {
        guard case .string(let s) = value, !s.isEmpty else { return "" }
        return s
    }

    private static func extractNonEmptyScalar(_ value: JSONValue?) -> String {
        guard let value else { return "" }
        switch value {
        case .string(let s):
            return s
        case .int(let i):
            return i == 0 ? "" : String(i)
        case .double(let d):
            return d == 0 ? "" : String(d)
        case .bool(let b):
            return b ? "true" : ""
        default:
            return ""
        }
    }
}

// MARK: - CredentialStore & KeychainCredentialStore

/// Errors returned by credential storage operations.
public enum CredentialStoreError: Error, Equatable, Sendable {
    case keychainFailure(OSStatus)
    case encodingFailure
    case decodingFailure
    case randomGenerationFailed(OSStatus)
}

/// Persists pairing credentials with owner-scoped isolation (`pairingID`) and full owner wipe.
public protocol CredentialStore: Sendable {
    func loadCredentials() throws -> PairingCredentials?
    @discardableResult
    func saveNewPairing(_ credentials: PairingCredentials) throws -> PairingCredentials
    @discardableResult
    func updateRotatedTokens(
        accessToken: String,
        refreshToken: String,
        savedAt: TimeInterval,
        expectedOwnerID: String
    ) throws -> PairingCredentials?
    @discardableResult
    func forgetOwner(expectedOwnerID: String?) throws -> Bool
    func isCurrentOwner(_ ownerID: String) -> Bool
}

public extension CredentialStore {
    func isCurrentOwner(_ ownerID: String) -> Bool {
        guard !ownerID.isEmpty, let current = try? loadCredentials() else {
            return false
        }
        return current.ownerID == ownerID
    }
}

/// Keychain-backed credential store using `kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly`.
public final class KeychainCredentialStore: CredentialStore, @unchecked Sendable {
    public static let deviceKeepFileNames: Set<String> = [
        "identity.json",
        "sdk_token",
    ]

    private let service: String
    private let account: String
    private let ownerStateDirectory: URL?
    private let onOwnerWipe: (@Sendable () -> Void)?
    private let lock = NSLock()

    public init(
        service: String = "com.meta.musegadget.credentials",
        account: String = "pairing-credentials",
        ownerStateDirectory: URL? = nil,
        onOwnerWipe: (@Sendable () -> Void)? = nil
    ) {
        self.service = service
        self.account = account
        self.ownerStateDirectory = ownerStateDirectory
        self.onOwnerWipe = onOwnerWipe
    }

    public func loadCredentials() throws -> PairingCredentials? {
        lock.lock()
        defer { lock.unlock() }
        return try loadLocked()
    }

    @discardableResult
    public func saveNewPairing(_ credentials: PairingCredentials) throws -> PairingCredentials {
        lock.lock()
        defer { lock.unlock() }

        var record = credentials
        record.pairingID = try Self.generatePairingID()
        let encoded = try encodeCredentials(record)

        // Wipe prior owner state before storing the new owner's credentials.
        wipeOwnerStateLocked()
        try storeLocked(encoded)
        return record
    }

    @discardableResult
    public func updateRotatedTokens(
        accessToken: String,
        refreshToken: String,
        savedAt: TimeInterval,
        expectedOwnerID: String
    ) throws -> PairingCredentials? {
        lock.lock()
        defer { lock.unlock() }

        guard var current = try loadLocked(), current.ownerID == expectedOwnerID else {
            return nil
        }
        current.accessToken = accessToken
        current.refreshToken = refreshToken
        current.accessTokenSavedAt = savedAt
        if current.pairingID.isEmpty {
            current.pairingID = expectedOwnerID
        }
        let encoded = try encodeCredentials(current)
        try storeLocked(encoded)
        return current
    }

    @discardableResult
    public func forgetOwner(expectedOwnerID: String? = nil) throws -> Bool {
        lock.lock()
        defer { lock.unlock() }

        if let expectedOwnerID {
            guard let current = try loadLocked(), current.ownerID == expectedOwnerID else {
                return false
            }
        }
        wipeOwnerStateLocked()
        try deleteLocked()
        return true
    }

    public static func generatePairingID() throws -> String {
        let bytes = try GadgetIdentity.secureRandomBytes(16)
        return bytes.map { String(format: "%02x", $0) }.joined()
    }

    private func loadLocked() throws -> PairingCredentials? {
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
            throw CredentialStoreError.keychainFailure(status)
        }
        guard let data = item as? Data else {
            throw CredentialStoreError.decodingFailure
        }
        do {
            return try JSONDecoder().decode(PairingCredentials.self, from: data)
        } catch {
            throw CredentialStoreError.decodingFailure
        }
    }

    private func storeLocked(_ data: Data) throws {
        try deleteLocked()
        let addQuery: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: account,
            kSecAttrAccessible as String: kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly,
            kSecValueData as String: data,
        ]
        let status = SecItemAdd(addQuery as CFDictionary, nil)
        guard status == errSecSuccess else {
            throw CredentialStoreError.keychainFailure(status)
        }
    }

    private func deleteLocked() throws {
        let query: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: account,
        ]
        let status = SecItemDelete(query as CFDictionary)
        guard status == errSecSuccess || status == errSecItemNotFound else {
            throw CredentialStoreError.keychainFailure(status)
        }
    }

    private func encodeCredentials(_ credentials: PairingCredentials) throws -> Data {
        do {
            return try JSONEncoder().encode(credentials)
        } catch {
            throw CredentialStoreError.encodingFailure
        }
    }

    private func wipeOwnerStateLocked() {
        if let directory = ownerStateDirectory {
            let fm = FileManager.default
            if let contents = try? fm.contentsOfDirectory(at: directory, includingPropertiesForKeys: nil) {
                for url in contents where !Self.deviceKeepFileNames.contains(url.lastPathComponent) {
                    try? fm.removeItem(at: url)
                }
            }
        }
        onOwnerWipe?()
    }
}

/// Thread-safe in-memory credential store for unit tests.
public final class InMemoryCredentialStore: CredentialStore, @unchecked Sendable {
    private let lock = NSLock()
    private var stored: PairingCredentials?
    private let onOwnerWipe: (@Sendable () -> Void)?
    private var wipeCount = 0

    public init(
        initial: PairingCredentials? = nil,
        onOwnerWipe: (@Sendable () -> Void)? = nil
    ) {
        self.stored = initial
        self.onOwnerWipe = onOwnerWipe
    }

    public var ownerWipeCount: Int {
        lock.lock()
        defer { lock.unlock() }
        return wipeCount
    }

    public func loadCredentials() throws -> PairingCredentials? {
        lock.lock()
        defer { lock.unlock() }
        return stored
    }

    @discardableResult
    public func saveNewPairing(_ credentials: PairingCredentials) throws -> PairingCredentials {
        lock.lock()
        var record = credentials
        record.pairingID = try KeychainCredentialStore.generatePairingID()
        wipeCount += 1
        stored = record
        let callback = onOwnerWipe
        lock.unlock()
        callback?()
        return record
    }

    @discardableResult
    public func updateRotatedTokens(
        accessToken: String,
        refreshToken: String,
        savedAt: TimeInterval,
        expectedOwnerID: String
    ) throws -> PairingCredentials? {
        lock.lock()
        defer { lock.unlock() }
        guard var current = stored, current.ownerID == expectedOwnerID else {
            return nil
        }
        current.accessToken = accessToken
        current.refreshToken = refreshToken
        current.accessTokenSavedAt = savedAt
        if current.pairingID.isEmpty {
            current.pairingID = expectedOwnerID
        }
        stored = current
        return current
    }

    @discardableResult
    public func forgetOwner(expectedOwnerID: String? = nil) throws -> Bool {
        lock.lock()
        if let expectedOwnerID {
            guard let current = stored, current.ownerID == expectedOwnerID else {
                lock.unlock()
                return false
            }
        }
        stored = nil
        wipeCount += 1
        let callback = onOwnerWipe
        lock.unlock()
        callback?()
        return true
    }
}
