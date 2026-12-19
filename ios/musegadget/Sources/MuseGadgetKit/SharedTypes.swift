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

import CryptoKit
import Foundation
import os

// MARK: - Protocol Constants

/// Shared protocol and default values for Muse Gadget on iOS.
public enum MuseGadgetConstants {
    public static let bleServiceUUID = "7fdd3d1c-38ea-46cf-8b46-314ecf5f240c"
    public static let bleRxCharacteristicUUID = "4d593029-28a2-4a6e-a1f0-3c2d5e8f9b01"
    public static let bleTxCharacteristicUUID = "d75dc4ca-7b2b-4e9c-8f0a-1d2e3f4a5b6c"

    public static let defaultAPIURL = "https://api.muse.ai"
    public static let legacyAPIURL = "https://hatch-api.meta.ai"
    public static let defaultNoiseHost = "hatch.metaaivm.com"

    public static let apiVersion = "1.0.0"
    public static let sdkVersion = "0.1.0"
    public static let defaultPlatform = "ios"
    public static let defaultDeviceFamily = "gadget"
    public static let defaultModelID = "muse-gadget-ios"
    public static let defaultModelName = "iOS gadget"

    public static let nodeIDPrefix = "gadget-"
    public static let bleNamePrefix = "MuseGadget"
    public static let deviceIDPrefix = "hatch-link:"
}

// MARK: - JSONValue

/// Type-safe, Sendable JSON value used across Link control and command APIs.
public enum JSONValue: Codable, Equatable, Hashable, Sendable {
    case null
    case bool(Bool)
    case int(Int64)
    case double(Double)
    case string(String)
    case array([JSONValue])
    case object([String: JSONValue])

    public var boolValue: Bool? {
        if case .bool(let v) = self { return v }
        return nil
    }

    public var intValue: Int? {
        switch self {
        case .int(let v):
            return Int(exactly: v)
        default:
            return nil
        }
    }

    public var int64Value: Int64? {
        if case .int(let v) = self { return v }
        return nil
    }

    public var doubleValue: Double? {
        switch self {
        case .double(let v): return v
        case .int(let v): return Double(v)
        default: return nil
        }
    }

    public var stringValue: String? {
        if case .string(let v) = self { return v }
        return nil
    }

    public var arrayValue: [JSONValue]? {
        if case .array(let v) = self { return v }
        return nil
    }

    public var objectValue: [String: JSONValue]? {
        if case .object(let v) = self { return v }
        return nil
    }

    public init(from decoder: Decoder) throws {
        let container = try decoder.singleValueContainer()
        if container.decodeNil() {
            self = .null
        } else if let b = try? container.decode(Bool.self) {
            self = .bool(b)
        } else if let i = try? container.decode(Int64.self) {
            self = .int(i)
        } else if let d = try? container.decode(Double.self) {
            self = .double(d)
        } else if let s = try? container.decode(String.self) {
            self = .string(s)
        } else if let a = try? container.decode([JSONValue].self) {
            self = .array(a)
        } else if let o = try? container.decode([String: JSONValue].self) {
            self = .object(o)
        } else {
            throw DecodingError.dataCorruptedError(
                in: container,
                debugDescription: "Unsupported JSON value"
            )
        }
    }

    public func encode(to encoder: Encoder) throws {
        var container = encoder.singleValueContainer()
        switch self {
        case .null:
            try container.encodeNil()
        case .bool(let b):
            try container.encode(b)
        case .int(let i):
            try container.encode(i)
        case .double(let d):
            try container.encode(d)
        case .string(let s):
            try container.encode(s)
        case .array(let a):
            try container.encode(a)
        case .object(let o):
            try container.encode(o)
        }
    }

    /// Converts a Foundation JSON object produced by JSONSerialization into JSONValue.
    public init?(foundationObject: Any) {
        if foundationObject is NSNull {
            self = .null
        } else if let num = foundationObject as? NSNumber {
            if CFGetTypeID(num) == CFBooleanGetTypeID() {
                self = .bool(num.boolValue)
            } else if CFNumberIsFloatType(num) {
                self = .double(num.doubleValue)
            } else {
                self = .int(num.int64Value)
            }
        } else if let str = foundationObject as? String {
            self = .string(str)
        } else if let arr = foundationObject as? [Any] {
            var out: [JSONValue] = []
            out.reserveCapacity(arr.count)
            for item in arr {
                guard let converted = JSONValue(foundationObject: item) else { return nil }
                out.append(converted)
            }
            self = .array(out)
        } else if let dict = foundationObject as? [String: Any] {
            var out: [String: JSONValue] = [:]
            out.reserveCapacity(dict.count)
            for (k, v) in dict {
                guard let converted = JSONValue(foundationObject: v) else { return nil }
                out[k] = converted
            }
            self = .object(out)
        } else {
            return nil
        }
    }

    /// Converts this value into a Foundation object compatible with JSONSerialization.
    public func toFoundationObject() -> Any {
        switch self {
        case .null:
            return NSNull()
        case .bool(let b):
            return b
        case .int(let i):
            return NSNumber(value: i)
        case .double(let d):
            return NSNumber(value: d)
        case .string(let s):
            return s
        case .array(let a):
            return a.map { $0.toFoundationObject() }
        case .object(let o):
            var out: [String: Any] = [:]
            out.reserveCapacity(o.count)
            for (k, v) in o {
                out[k] = v.toFoundationObject()
            }
            return out
        }
    }
}

extension JSONValue: ExpressibleByNilLiteral {
    public init(nilLiteral: ()) { self = .null }
}

extension JSONValue: ExpressibleByBooleanLiteral {
    public init(booleanLiteral value: Bool) { self = .bool(value) }
}

extension JSONValue: ExpressibleByIntegerLiteral {
    public init(integerLiteral value: Int64) { self = .int(value) }
}

extension JSONValue: ExpressibleByFloatLiteral {
    public init(floatLiteral value: Double) { self = .double(value) }
}

extension JSONValue: ExpressibleByStringLiteral {
    public init(stringLiteral value: String) { self = .string(value) }
}

extension JSONValue: ExpressibleByArrayLiteral {
    public init(arrayLiteral elements: JSONValue...) { self = .array(elements) }
}

extension JSONValue: ExpressibleByDictionaryLiteral {
    public init(dictionaryLiteral elements: (String, JSONValue)...) {
        var dict: [String: JSONValue] = [:]
        dict.reserveCapacity(elements.count)
        for (k, v) in elements {
            dict[k] = v
        }
        self = .object(dict)
    }
}

// MARK: - GadgetIdentity

/// Stable device identity derived from a persisted locally-administered unicast MAC address.
public struct GadgetIdentity: Codable, Equatable, Hashable, Sendable {
    public let mac: String
    public let pairedNodeID: String?

    public init(mac: String, pairedNodeID: String? = nil) {
        self.mac = mac.lowercased()
        self.pairedNodeID = pairedNodeID
    }

    /// The last six lowercase hex digits of the MAC address without colons.
    public var suffix: String {
        let stripped = mac.replacingOccurrences(of: ":", with: "").lowercased()
        return String(stripped.suffix(6))
    }

    /// The node identifier offered during a new BLE setup.
    public var setupNodeID: String {
        MuseGadgetConstants.nodeIDPrefix + suffix
    }

    /// The active node identifier: the paired identifier if stored, else the setup identifier.
    public var nodeID: String {
        pairedNodeID ?? setupNodeID
    }

    /// The wire device identifier sent in BLE pairing transcripts.
    public var deviceID: String {
        MuseGadgetConstants.deviceIDPrefix + mac
    }

    /// The BLE advertised local name (`MuseGadget<6HEX>`, with no hyphen).
    public var bleName: String {
        MuseGadgetConstants.bleNamePrefix + suffix.uppercased()
    }

    /// Returns a copy bound to a stored paired node identifier.
    public func withPairedNodeID(_ nodeID: String?) -> GadgetIdentity {
        GadgetIdentity(mac: mac, pairedNodeID: nodeID)
    }
}

// MARK: - SDKToken

/// Validation errors for an SDK token.
public enum SDKTokenError: Error, Equatable, Sendable {
    case invalidFormat
}

/// Validated Muse SDK token with redacted logging representations.
public struct SDKToken: Equatable, Hashable, Sendable, CustomStringConvertible, CustomDebugStringConvertible {
    public let rawValue: String

    /// Validates and constructs an SDK token.
    public init(rawValue: String) throws {
        let trimmed = rawValue.trimmingCharacters(in: .whitespacesAndNewlines)
        guard Self.isValidFormat(trimmed) else {
            throw SDKTokenError.invalidFormat
        }
        self.rawValue = trimmed
    }

    /// Checks whether a candidate string matches `^mgst_[A-Za-z0-9_-]{42}[AEIMQUYcgkosw048]$`.
    public static func isValidFormat(_ value: String) -> Bool {
        let bytes = Array(value.utf8)
        guard bytes.count == 48 else { return false }
        guard bytes[0] == 0x6D, // m
              bytes[1] == 0x67, // g
              bytes[2] == 0x73, // s
              bytes[3] == 0x74, // t
              bytes[4] == 0x5F  // _
        else { return false }

        for i in 5..<47 {
            let b = bytes[i]
            let isUpper = b >= 0x41 && b <= 0x5A
            let isLower = b >= 0x61 && b <= 0x7A
            let isDigit = b >= 0x30 && b <= 0x39
            let isUrlSafe = b == 0x5F || b == 0x2D
            if !(isUpper || isLower || isDigit || isUrlSafe) {
                return false
            }
        }

        let last = bytes[47]
        let validLastBytes: Set<UInt8> = [
            0x41, 0x45, 0x49, 0x4D, 0x51, 0x55, 0x59, // A E I M Q U Y
            0x63, 0x67, 0x6B, 0x6F, 0x73, 0x77,       // c g k o s w
            0x30, 0x34, 0x38,                         // 0 4 8
        ]
        return validLastBytes.contains(last)
    }

    /// First 12 characters stored only in protected credential records, never logged.
    public var hint: String {
        String(rawValue.prefix(12))
    }

    /// Redacted fingerprint safe for logs (`"<len> chars, sha256 <8hex>"`).
    public var fingerprint: String {
        let digest = SHA256.hash(data: Data(rawValue.utf8))
        let prefixHex = digest.prefix(4).map { String(format: "%02x", $0) }.joined()
        return "\(rawValue.count) chars, sha256 \(prefixHex)"
    }

    /// Returns `"none"` when nil, or the redacted SHA-256 fingerprint otherwise.
    public static func fingerprint(of token: SDKToken?) -> String {
        token?.fingerprint ?? "none"
    }

    public var description: String { fingerprint }
    public var debugDescription: String { "SDKToken(\(fingerprint))" }
}

// MARK: - PairingCredentials

/// Device credentials persisted after BLE provisioning and rotated by the Muse API.
public struct PairingCredentials: Codable, Equatable, Sendable, CustomStringConvertible, CustomDebugStringConvertible {
    public var accessToken: String
    public var refreshToken: String
    public var tokenType: String
    public var username: String
    public var apiURL: String
    public var apiURLV2: String
    public var noiseHost: String
    public var nodeID: String
    public var preferredVMID: String
    public var accessTokenSavedAt: TimeInterval
    public var sdkTokenHint: String
    public var pairingID: String

    public init(
        accessToken: String,
        refreshToken: String,
        tokenType: String = "device",
        username: String = "",
        apiURL: String = "",
        apiURLV2: String = "",
        noiseHost: String = "",
        nodeID: String = "",
        preferredVMID: String = "",
        accessTokenSavedAt: TimeInterval = 0,
        sdkTokenHint: String = "none",
        pairingID: String = ""
    ) {
        self.accessToken = accessToken
        self.refreshToken = refreshToken
        self.tokenType = tokenType
        self.username = username
        self.apiURL = apiURL
        self.apiURLV2 = apiURLV2
        self.noiseHost = noiseHost
        self.nodeID = nodeID
        self.preferredVMID = preferredVMID
        self.accessTokenSavedAt = accessTokenSavedAt
        self.sdkTokenHint = sdkTokenHint
        self.pairingID = pairingID
    }

    /// Stable owner identifier that survives token rotation and changes on new pairing.
    public var ownerID: String {
        if !pairingID.isEmpty {
            return pairingID
        }
        guard !refreshToken.isEmpty else { return "" }
        let digest = SHA256.hash(data: Data(refreshToken.utf8))
        let hex = digest.prefix(16).map { String(format: "%02x", $0) }.joined()
        return "token-\(hex)"
    }

    public var description: String {
        "PairingCredentials(nodeID: \(nodeID), pairingID: \(pairingID), accessToken: <redacted>, refreshToken: <redacted>)"
    }

    public var debugDescription: String { description }
}

// MARK: - VMInfo

/// Leased VM entry returned by `GET /fetch_vms`.
public struct VMInfo: Codable, Equatable, Hashable, Sendable, CustomStringConvertible, CustomDebugStringConvertible {
    public let vmURL: String
    public let vmAuthToken: String
    public let vmName: String
    public let vmID: String
    public let isDefault: Bool

    public init(
        vmURL: String,
        vmAuthToken: String,
        vmName: String = "",
        vmID: String = "",
        isDefault: Bool = false
    ) {
        self.vmURL = vmURL
        self.vmAuthToken = vmAuthToken
        self.vmName = vmName
        self.vmID = vmID
        self.isDefault = isDefault
    }

    public var description: String {
        "VMInfo(vmID: \(vmID), vmName: \(vmName), isDefault: \(isDefault), vmAuthToken: <redacted>)"
    }

    public var debugDescription: String { description }
}

// MARK: - MuseAPIError

/// Errors returned by Muse REST API operations, TLS validation, and redirect enforcement.
public enum MuseAPIError: Error, Equatable, Sendable {
    case invalidURL(String)
    case disallowedHost(String)
    case untrustedCertificate(String)
    case unauthorized
    case forbidden
    case httpStatus(Int)
    case backendError(title: String, code: String)
    case invalidResponse(String)
    case transportError(String)
    case missingTokens
    case redirectBlocked(status: Int, reason: String)
}

// MARK: - SetupOutcome

/// Final outcome of a BLE setup session.
public enum SetupOutcome: Equatable, Sendable {
    case paired(PairingCredentials)
    case alreadyPaired
    case invalidSDKToken(String)
    case windowClosed
    case failed(status: String)
    case cancelled
}

// MARK: - Command Specification & Handler

/// JSON parameter types supported in `link.register` `commands_v2`.
public enum GadgetCommandParamType: String, Codable, Equatable, Hashable, Sendable {
    case string
    case integer
    case number
    case boolean
    case object
    case array
}

/// Parameter descriptor inside a command specification.
public struct GadgetCommandParam: Codable, Equatable, Hashable, Sendable {
    public let type: GadgetCommandParamType
    public let description: String

    public init(type: GadgetCommandParamType, description: String) {
        self.type = type
        self.description = description
    }

    public func wireRepresentation() -> JSONValue {
        .object([
            "type": .string(type.rawValue),
            "description": .string(description),
        ])
    }
}

/// Command entry registered under `commands_v2` in `link.register`.
public struct GadgetCommandSpec: Codable, Equatable, Hashable, Sendable {
    public let name: String
    public let description: String
    public let required: [String: GadgetCommandParam]
    public let optional: [String: GadgetCommandParam]
    public let timeoutMs: Int?

    public init(
        name: String,
        description: String,
        required: [String: GadgetCommandParam] = [:],
        optional: [String: GadgetCommandParam] = [:],
        timeoutMs: Int? = nil
    ) {
        self.name = name
        self.description = description
        self.required = required
        self.optional = optional
        self.timeoutMs = timeoutMs
    }

    /// Encodes the command descriptor in the `commands_v2` wire format.
    public func wireRepresentation() -> JSONValue {
        var reqObj: [String: JSONValue] = [:]
        for (k, v) in required { reqObj[k] = v.wireRepresentation() }
        var optObj: [String: JSONValue] = [:]
        for (k, v) in optional { optObj[k] = v.wireRepresentation() }
        var body: [String: JSONValue] = [
            "description": .string(description),
            "required": .object(reqObj),
            "optional": .object(optObj),
        ]
        if let timeoutMs {
            body["timeout_ms"] = .int(Int64(timeoutMs))
        }
        return .object(body)
    }
}

/// Error returned when a gadget command fails.
public struct GadgetCommandError: Error, Equatable, Sendable {
    public let code: String
    public let message: String

    public init(code: String, message: String) {
        self.code = code
        self.message = message
    }
}

/// Result returned by a `GadgetCommandHandler` for a `link.invoke` request.
public struct GadgetCommandResponse: Equatable, Sendable {
    public let ok: Bool
    public let payload: [String: JSONValue]
    public let errorCode: String?
    public let errorMessage: String?

    public init(
        ok: Bool,
        payload: [String: JSONValue] = [:],
        errorCode: String? = nil,
        errorMessage: String? = nil
    ) {
        self.ok = ok
        self.payload = payload
        self.errorCode = errorCode
        self.errorMessage = errorMessage
    }

    public static func success(_ payload: [String: JSONValue] = [:]) -> GadgetCommandResponse {
        GadgetCommandResponse(ok: true, payload: payload)
    }

    public static func failure(code: String, message: String) -> GadgetCommandResponse {
        GadgetCommandResponse(ok: false, payload: [:], errorCode: code, errorMessage: message)
    }
}

/// Executes commands invoked by Muse over the Link control stream.
public protocol GadgetCommandHandler: Sendable {
    var commandSpecs: [GadgetCommandSpec] { get }
    func handleCommand(
        name: String,
        params: [String: JSONValue],
        timeoutMs: Int?
    ) async -> GadgetCommandResponse
}

// MARK: - DeviceDescriptor & Link Session

/// Device metadata registered in `link.register`.
public struct DeviceDescriptor: Equatable, Sendable {
    public let nodeID: String
    public let displayName: String
    public let platform: String
    public let version: String
    public let deviceFamily: String
    public let modelID: String
    public let modelName: String
    public let guide: String?
    public let isWakeupSupported: Bool
    public let commands: [GadgetCommandSpec]

    public init(
        nodeID: String,
        displayName: String,
        platform: String = MuseGadgetConstants.defaultPlatform,
        version: String = MuseGadgetConstants.sdkVersion,
        deviceFamily: String = MuseGadgetConstants.defaultDeviceFamily,
        modelID: String = MuseGadgetConstants.defaultModelID,
        modelName: String = MuseGadgetConstants.defaultModelName,
        guide: String? = nil,
        isWakeupSupported: Bool = false,
        commands: [GadgetCommandSpec] = []
    ) {
        self.nodeID = nodeID
        self.displayName = displayName
        self.platform = platform
        self.version = version
        self.deviceFamily = deviceFamily
        self.modelID = modelID
        self.modelName = modelName
        self.guide = guide
        self.isWakeupSupported = isWakeupSupported
        self.commands = commands
    }
}

/// Terminal outcome of one Link control session.
public enum ControlOutcome: String, Equatable, Hashable, Sendable {
    case closed = "closed"
    case authRejected = "auth_rejected"
    case forbidden = "forbidden"
    case unpaired = "unpaired"
    case stopped = "stopped"
}

/// Lifecycle state of a Link control session.
public enum LinkSessionState: String, Equatable, Hashable, Sendable {
    case disconnected
    case connecting
    case handshaking
    case registering
    case connected
    case stopping
}

/// Receives lifecycle updates and control events from a Link session.
public protocol LinkSessionDelegate: AnyObject, Sendable {
    func linkSession(_ sessionID: String, didChangeState state: LinkSessionState)
    func linkSession(_ sessionID: String, didReceiveEvent name: String, payload: [String: JSONValue])
    func linkSession(_ sessionID: String, didEndWith outcome: ControlOutcome)
}

public extension LinkSessionDelegate {
    func linkSession(_ sessionID: String, didChangeState state: LinkSessionState) {}
    func linkSession(_ sessionID: String, didReceiveEvent name: String, payload: [String: JSONValue]) {}
    func linkSession(_ sessionID: String, didEndWith outcome: ControlOutcome) {}
}

// MARK: - Logging & Redaction

/// Log severity levels for MuseGadgetKit.
public enum GadgetLogLevel: Int, Comparable, Sendable {
    case debug = 0
    case info = 1
    case warning = 2
    case error = 3

    public static func < (lhs: GadgetLogLevel, rhs: GadgetLogLevel) -> Bool {
        lhs.rawValue < rhs.rawValue
    }

    public var label: String {
        switch self {
        case .debug: return "DEBUG"
        case .info: return "INFO"
        case .warning: return "WARN"
        case .error: return "ERROR"
        }
    }
}

/// Redaction helpers that prevent credential disclosure in logs.
public enum LogRedaction {
    /// Returns a redacted token summary without exposing any raw token bytes.
    public static func redactToken(_ token: String?) -> String {
        guard let token, !token.isEmpty else { return "none" }
        let digest = SHA256.hash(data: Data(token.utf8))
        let prefixHex = digest.prefix(4).map { String(format: "%02x", $0) }.joined()
        return "\(token.count) chars, sha256 \(prefixHex)"
    }

    /// Replaces bearer tokens, refresh tokens, and SDK tokens inside a message string.
    public static func sanitize(_ message: String) -> String {
        var result = message
        let patterns = [
            #"mgst_[A-Za-z0-9_-]{43}"#,
            #"Bearer\s+[A-Za-z0-9_.:-]+"#,
            #"hatch_refresh:[A-Za-z0-9_.-]+"#,
        ]
        for pattern in patterns {
            if let regex = try? NSRegularExpression(pattern: pattern) {
                let range = NSRange(result.startIndex..., in: result)
                result = regex.stringByReplacingMatches(
                    in: result,
                    range: range,
                    withTemplate: "<redacted>"
                )
            }
        }
        return result
    }
}

/// Logger interface used by all MuseGadgetKit modules.
public protocol GadgetLogger: Sendable {
    func log(_ level: GadgetLogLevel, category: String, message: String)
}

public extension GadgetLogger {
    func debug(_ category: String, _ message: String) {
        log(.debug, category: category, message: LogRedaction.sanitize(message))
    }

    func info(_ category: String, _ message: String) {
        log(.info, category: category, message: LogRedaction.sanitize(message))
    }

    func warning(_ category: String, _ message: String) {
        log(.warning, category: category, message: LogRedaction.sanitize(message))
    }

    func error(_ category: String, _ message: String) {
        log(.error, category: category, message: LogRedaction.sanitize(message))
    }
}

/// Default logger backed by Apple unified logging with automatic secret redaction.
public struct DefaultGadgetLogger: GadgetLogger {
    private let subsystem: String
    private let minimumLevel: GadgetLogLevel

    public init(subsystem: String = "com.meta.musegadget", minimumLevel: GadgetLogLevel = .info) {
        self.subsystem = subsystem
        self.minimumLevel = minimumLevel
    }

    public func log(_ level: GadgetLogLevel, category: String, message: String) {
        guard level >= minimumLevel else { return }
        let safeMessage = LogRedaction.sanitize(message)
        let logger = Logger(subsystem: subsystem, category: category)
        switch level {
        case .debug:
            logger.debug("\(safeMessage, privacy: .public)")
        case .info:
            logger.info("\(safeMessage, privacy: .public)")
        case .warning:
            logger.warning("\(safeMessage, privacy: .public)")
        case .error:
            logger.error("\(safeMessage, privacy: .public)")
        }
    }
}
