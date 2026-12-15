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

/// Allowlist and fallible URL builders for Muse API and Noise hosts.
public enum ServerHosts {
    public static let allowedAPIURLs: Set<String> = [
        MuseGadgetConstants.defaultAPIURL,
        MuseGadgetConstants.legacyAPIURL,
    ]

    public static let allowedNoiseHosts: Set<String> = [
        MuseGadgetConstants.defaultNoiseHost,
    ]

    private static let defaultPorts: [String: Int] = [
        "http": 80,
        "ws": 80,
        "https": 443,
        "wss": 443,
    ]

    /// Coerces a JSONValue to text; non-string values become an empty string.
    public static func coerceText(_ value: JSONValue?) -> String {
        guard let value, case .string(let text) = value else {
            return ""
        }
        return text
    }

    /// Coerces an untyped value to text; non-string values become an empty string.
    public static func coerceText(_ value: Any?) -> String {
        guard let text = value as? String else {
            return ""
        }
        return text
    }

    /// Checks whether an optional API base string is empty or listed in the allowlist.
    public static func isAPIAllowed(_ url: String?, allowCustomHosts: Bool = false) -> Bool {
        guard let url, !url.isEmpty else { return true }
        return allowCustomHosts || allowedAPIURLs.contains(url)
    }

    /// Checks whether a JSON API base field is nil/empty or an allowed string.
    public static func isAPIAllowed(json value: JSONValue?, allowCustomHosts: Bool = false) -> Bool {
        guard let value else { return true }
        switch value {
        case .null:
            return true
        case .string(let text):
            return isAPIAllowed(text, allowCustomHosts: allowCustomHosts)
        default:
            return false
        }
    }

    /// Checks whether an optional Noise host string is empty or listed in the allowlist.
    public static func isNoiseAllowed(_ host: String?, allowCustomHosts: Bool = false) -> Bool {
        guard let host, !host.isEmpty else { return true }
        return allowCustomHosts || allowedNoiseHosts.contains(host)
    }

    /// Checks whether a JSON Noise host field is nil/empty or an allowed string.
    public static func isNoiseAllowed(json value: JSONValue?, allowCustomHosts: Bool = false) -> Bool {
        guard let value else { return true }
        switch value {
        case .null:
            return true
        case .string(let text):
            return isNoiseAllowed(text, allowCustomHosts: allowCustomHosts)
        default:
            return false
        }
    }

    /// Resolves the API base string from saved credentials, falling back to the default host.
    public static func resolvedAPIRoot(
        _ saved: String?,
        allowCustomHosts: Bool = false,
        logger: GadgetLogger? = nil
    ) -> String {
        guard isAPIAllowed(saved, allowCustomHosts: allowCustomHosts) else {
            logger?.warning("ServerHosts", "Saved Muse API server is not allowed; using the default.")
            return MuseGadgetConstants.defaultAPIURL
        }
        let chosen = (saved?.isEmpty == false ? saved : nil) ?? MuseGadgetConstants.defaultAPIURL
        return trimTrailingSlashes(chosen)
    }

    /// Resolves the Noise host from saved credentials, falling back to the default host.
    public static func resolvedNoiseHost(
        _ saved: String?,
        allowCustomHosts: Bool = false,
        logger: GadgetLogger? = nil
    ) -> String {
        guard isNoiseAllowed(saved, allowCustomHosts: allowCustomHosts) else {
            logger?.warning("ServerHosts", "Saved Noise host is not allowed; using the default.")
            return MuseGadgetConstants.defaultNoiseHost
        }
        if let saved, !saved.isEmpty {
            return saved
        }
        return MuseGadgetConstants.defaultNoiseHost
    }

    /// Builds an API endpoint URL without force-unwraps.
    public static func apiEndpointURL(
        apiURLV2: String?,
        path: String,
        allowCustomHosts: Bool = false,
        logger: GadgetLogger? = nil
    ) throws -> URL {
        let root = resolvedAPIRoot(apiURLV2, allowCustomHosts: allowCustomHosts, logger: logger)
        guard isAPIAllowed(root, allowCustomHosts: allowCustomHosts) else {
            throw MuseAPIError.disallowedHost("API base is not allowed")
        }
        let normalizedPath = path.hasPrefix("/") ? path : "/" + path
        guard let url = URL(string: root + normalizedPath),
              let scheme = url.scheme?.lowercased(),
              scheme == "https" || (allowCustomHosts && scheme == "http"),
              let host = url.host,
              !host.isEmpty
        else {
            throw MuseAPIError.invalidURL("Cannot construct API URL for path \(normalizedPath)")
        }
        return url
    }

    /// Builds the `GET /fetch_vms` URL.
    public static func fetchVMsURL(
        apiURLV2: String? = nil,
        allowCustomHosts: Bool = false,
        logger: GadgetLogger? = nil
    ) throws -> URL {
        try apiEndpointURL(
            apiURLV2: apiURLV2,
            path: "/fetch_vms",
            allowCustomHosts: allowCustomHosts,
            logger: logger
        )
    }

    /// Builds the `POST /device_token/refresh` URL.
    public static func tokenRefreshURL(
        apiURLV2: String? = nil,
        allowCustomHosts: Bool = false,
        logger: GadgetLogger? = nil
    ) throws -> URL {
        try apiEndpointURL(
            apiURLV2: apiURLV2,
            path: "/device_token/refresh",
            allowCustomHosts: allowCustomHosts,
            logger: logger
        )
    }

    /// Encodes a query component matching JavaScript `encodeURIComponent` (`A-Za-z0-9-_.!~*'()`).
    public static func encodeURIComponent(_ value: String) -> String {
        var out = ""
        out.reserveCapacity(value.utf8.count)
        for byte in value.utf8 {
            let isUpper = byte >= 0x41 && byte <= 0x5A
            let isLower = byte >= 0x61 && byte <= 0x7A
            let isDigit = byte >= 0x30 && byte <= 0x39
            let isSafePunct = byte == 0x2D // -
                || byte == 0x5F // _
                || byte == 0x2E // .
                || byte == 0x21 // !
                || byte == 0x7E // ~
                || byte == 0x2A // *
                || byte == 0x27 // '
                || byte == 0x28 // (
                || byte == 0x29 // )
            if isUpper || isLower || isDigit || isSafePunct {
                out.append(Character(UnicodeScalar(byte)))
            } else {
                out.append(String(format: "%%%02X", byte))
            }
        }
        return out
    }

    /// Builds the `wss://<noiseHost>/v1/noise?vm_id=<id>` URL without force-unwraps.
    public static func noiseWebSocketURL(
        noiseHost: String? = nil,
        vmID: String,
        allowCustomHosts: Bool = false,
        logger: GadgetLogger? = nil
    ) throws -> URL {
        guard !vmID.isEmpty else {
            throw MuseAPIError.invalidURL("VM identifier must not be empty")
        }
        let host = resolvedNoiseHost(noiseHost, allowCustomHosts: allowCustomHosts, logger: logger)
        guard isNoiseAllowed(host, allowCustomHosts: allowCustomHosts) else {
            throw MuseAPIError.disallowedHost("Noise host is not allowed")
        }
        var components = URLComponents()
        components.scheme = "wss"
        components.host = host
        components.path = "/v1/noise"
        components.percentEncodedQuery = "vm_id=" + encodeURIComponent(vmID)
        guard let url = components.url, let resolvedHost = url.host, !resolvedHost.isEmpty else {
            throw MuseAPIError.invalidURL("Cannot construct Noise WebSocket URL")
        }
        return url
    }

    /// Normalized network origin `(scheme, host, port)` used for same-origin redirect checks.
    public struct Origin: Equatable, Hashable, Sendable {
        public let scheme: String
        public let host: String
        public let port: Int

        public init(scheme: String, host: String, port: Int) {
            self.scheme = scheme
            self.host = host
            self.port = port
        }
    }

    /// Extracts a normalized origin, rejecting URLs with userinfo, unknown schemes, or malformed hosts.
    public static func origin(of url: URL) -> Origin? {
        guard let components = URLComponents(url: url, resolvingAgainstBaseURL: true) else {
            return nil
        }
        guard components.user == nil, components.password == nil else {
            return nil
        }
        guard let rawScheme = components.scheme?.lowercased(),
              let defaultPort = defaultPorts[rawScheme]
        else {
            return nil
        }
        guard let rawHost = components.host, !rawHost.isEmpty else {
            return nil
        }
        // Reject bracketed host tricks in the raw URL authority.
        let abs = url.absoluteString
        if let schemeSep = abs.range(of: "://") {
            let afterScheme = abs[schemeSep.upperBound...]
            let authorityEnd = afterScheme.firstIndex(where: { $0 == "/" || $0 == "?" || $0 == "#" }) ?? afterScheme.endIndex
            let authority = String(afterScheme[..<authorityEnd])
            if authority.contains("@") {
                return nil
            }
            if authority.contains("[") || authority.contains("]") {
                guard authority.hasPrefix("["), let closeBracket = authority.firstIndex(of: "]") else {
                    return nil
                }
                let literal = String(authority[authority.index(after: authority.startIndex)..<closeBracket])
                guard isValidIPv6Literal(literal) else {
                    return nil
                }
                let remainder = authority[authority.index(after: closeBracket)...]
                if !remainder.isEmpty {
                    guard remainder.hasPrefix(":"),
                          remainder.dropFirst().allSatisfy({ $0.isASCII && $0.isNumber })
                    else {
                        return nil
                    }
                }
            }
        }

        let normalizedHost = rawHost.lowercased()
        let port = components.port ?? defaultPort
        guard port > 0 && port <= 65535 else { return nil }
        return Origin(scheme: rawScheme, host: normalizedHost, port: port)
    }

    /// Returns true when both URLs have the same normalized scheme, host, and port.
    public static func sameOrigin(_ lhs: URL, _ rhs: URL) -> Bool {
        guard let left = origin(of: lhs), let right = origin(of: rhs) else {
            return false
        }
        return left == right
    }

    private static func trimTrailingSlashes(_ value: String) -> String {
        var result = value
        while result.hasSuffix("/") {
            result.removeLast()
        }
        return result
    }

    private static func isValidIPv6Literal(_ literal: String) -> Bool {
        var addr = in6_addr()
        return literal.withCString { inet_pton(AF_INET6, $0, &addr) == 1 }
    }
}
