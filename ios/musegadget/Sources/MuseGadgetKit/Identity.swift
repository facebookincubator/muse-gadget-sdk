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

/// Errors returned by device identity persistence and generation.
public enum IdentityStoreError: Error, Equatable, Sendable {
    case randomGenerationFailed(OSStatus)
    case keychainFailure(OSStatus)
    case encodingFailure
}

/// Persists the stable MAC address of the device across upgrades and unpairing.
public protocol IdentityStore: Sendable {
    func loadMAC() throws -> String?
    func saveMAC(_ mac: String) throws
}

public extension GadgetIdentity {
    /// Generates a random, locally-administered, unicast MAC address in lowercase hex.
    static func generateMAC(
        randomBytes: (Int) throws -> Data = GadgetIdentity.secureRandomBytes
    ) throws -> String {
        let raw = try randomBytes(6)
        guard raw.count == 6 else {
            throw IdentityStoreError.randomGenerationFailed(errSecParam)
        }
        var octets = Array(raw)
        // Clear the multicast bit (bit 0) and set the locally-administered bit (bit 1).
        octets[0] = (octets[0] & 0xFC) | 0x02
        return octets.map { String(format: "%02x", $0) }.joined(separator: ":")
    }

    /// Generates cryptographically secure random bytes.
    static func secureRandomBytes(_ count: Int) throws -> Data {
        guard count > 0 else { return Data() }
        var bytes = [UInt8](repeating: 0, count: count)
        let status = SecRandomCopyBytes(kSecRandomDefault, count, &bytes)
        guard status == errSecSuccess else {
            throw IdentityStoreError.randomGenerationFailed(status)
        }
        return Data(bytes)
    }

    /// Checks whether a string is a lowercase six-octet colon-separated MAC address.
    static func isValidMAC(_ value: String) -> Bool {
        let bytes = Array(value.utf8)
        guard bytes.count == 17 else { return false }
        for index in 0..<17 {
            let b = bytes[index]
            if index % 3 == 2 {
                if b != 0x3A { return false } // ':'
            } else {
                let isDigit = b >= 0x30 && b <= 0x39
                let isLowerHex = b >= 0x61 && b <= 0x66
                if !(isDigit || isLowerHex) { return false }
            }
        }
        return true
    }

    /// Checks whether a string matches a valid paired node identifier (`[a-z]+-[0-9a-f]{6}`).
    static func isValidNodeID(_ value: String) -> Bool {
        guard let hyphen = value.lastIndex(of: "-") else { return false }
        let prefix = value[..<hyphen]
        let suffix = value[value.index(after: hyphen)...]
        guard !prefix.isEmpty, suffix.count == 6 else { return false }
        for b in prefix.utf8 {
            if !(b >= 0x61 && b <= 0x7A) { return false }
        }
        for b in suffix.utf8 {
            let isDigit = b >= 0x30 && b <= 0x39
            let isLowerHex = b >= 0x61 && b <= 0x66
            if !(isDigit || isLowerHex) { return false }
        }
        return true
    }

    /// Loads the persisted device identity or creates and persists a new random identity.
    static func loadOrCreate(
        store: IdentityStore,
        pairedNodeID: String? = nil,
        randomBytes: (Int) throws -> Data = GadgetIdentity.secureRandomBytes
    ) throws -> GadgetIdentity {
        let validatedPaired: String? = pairedNodeID.flatMap { isValidNodeID($0) ? $0 : nil }
        if let existing = try store.loadMAC(), isValidMAC(existing) {
            return GadgetIdentity(mac: existing, pairedNodeID: validatedPaired)
        }
        let mac = try generateMAC(randomBytes: randomBytes)
        try store.saveMAC(mac)
        return GadgetIdentity(mac: mac, pairedNodeID: validatedPaired)
    }
}

/// Persists the device MAC address in UserDefaults.
public final class UserDefaultsIdentityStore: IdentityStore, @unchecked Sendable {
    private let suiteName: String?
    private let key: String
    private let lock = NSLock()

    public init(suiteName: String? = nil, key: String = "com.meta.musegadget.identity.mac") {
        self.suiteName = suiteName
        self.key = key
    }

    private func resolveDefaults() -> UserDefaults {
        if let suiteName, let suite = UserDefaults(suiteName: suiteName) {
            return suite
        }
        return UserDefaults.standard
    }

    public func loadMAC() throws -> String? {
        lock.lock()
        defer { lock.unlock() }
        return resolveDefaults().string(forKey: key)
    }

    public func saveMAC(_ mac: String) throws {
        lock.lock()
        defer { lock.unlock() }
        resolveDefaults().set(mac, forKey: key)
    }
}

/// Persists the device MAC address in the iOS or macOS Keychain.
public final class KeychainIdentityStore: IdentityStore, @unchecked Sendable {
    private let service: String
    private let account: String
    private let lock = NSLock()

    public init(
        service: String = "com.meta.musegadget.identity",
        account: String = "device-mac"
    ) {
        self.service = service
        self.account = account
    }

    public func loadMAC() throws -> String? {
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
            throw IdentityStoreError.keychainFailure(status)
        }
        guard let data = item as? Data, let mac = String(data: data, encoding: .utf8) else {
            return nil
        }
        return mac
    }

    public func saveMAC(_ mac: String) throws {
        lock.lock()
        defer { lock.unlock() }
        guard let data = mac.data(using: .utf8) else {
            throw IdentityStoreError.encodingFailure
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
            throw IdentityStoreError.keychainFailure(status)
        }
    }
}
