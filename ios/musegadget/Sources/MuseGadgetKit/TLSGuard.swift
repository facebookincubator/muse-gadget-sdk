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
import Security

/// Metadata for a root CA that is compromised or retired.
public struct DistrustedRootCA: Equatable, Hashable, Sendable {
    public let name: String
    public let certificateSHA256: String
    public let spkiSHA256: String
    public let isCompromised: Bool

    public init(name: String, certificateSHA256: String, spkiSHA256: String, isCompromised: Bool) {
        self.name = name
        self.certificateSHA256 = certificateSHA256.lowercased()
        self.spkiSHA256 = spkiSHA256.lowercased()
        self.isCompromised = isCompromised
    }
}

/// Evaluates X.509 certificate DER data against compromised and retired root CA hashes.
public enum CertificatePinPolicy {
    /// Compromised roots that must never anchor a TLS connection (matching `linux/src/musegadget/tls.py`).
    public static let compromisedRoots: [DistrustedRootCA] = [
        DistrustedRootCA(
            name: "emSign ECC Root CA - G3",
            certificateSHA256: "86a1ecba089c4a8d3bbe2734c612ba341d813e043cf9e8a862cd5c57a36bbe6b",
            spkiSHA256: "8d417db2dd8bf5e3084d1e3f196d583849d81bdd4c00c70b9d39369e96b8c782",
            isCompromised: true
        ),
        DistrustedRootCA(
            name: "Comodo AAA Services root",
            certificateSHA256: "d7a7a0fb5d7e2731d771e9484ebcdef71d5f0c3e0a2948782bc83ee0ea699ef4",
            spkiSHA256: "bd153ed7b0434f6886b17bce8bbe84ed340c7132d702a8f4fa318f756ecbd6f3",
            isCompromised: true
        ),
    ]

    /// Retired roots that trigger a warning without rejecting the connection.
    public static let retiredRoots: [DistrustedRootCA] = [
        DistrustedRootCA(
            name: "emSign Root CA - C1",
            certificateSHA256: "125609aa301da0a249b97a8239cb6a34216f44dcac9f3954b14292f2e8c8608f",
            spkiSHA256: "b7408b4d2be0238ba37004dd34e276c6019bd2f24c9db7d4980f5f6c359a4bcc",
            isCompromised: false
        ),
        DistrustedRootCA(
            name: "emSign ECC Root CA - C3",
            certificateSHA256: "bc4d809b15189d78db3e1d8cf4f9726a795da1643ca5f1358e1ddb0edc0d7eb3",
            spkiSHA256: "eabc185c4e82d942b1a5978ba3c0181487d6b3b9974e5c49f72f6d0bd9637150",
            isCompromised: false
        ),
    ]

    public static let distrustedRoots: [DistrustedRootCA] = compromisedRoots + retiredRoots

    /// Returns the SHA-256 hex digest of raw certificate DER bytes.
    public static func certificateSHA256Hex(_ der: Data) -> String {
        sha256Hex(der)
    }

    /// Extracts the DER-encoded SubjectPublicKeyInfo (SPKI) from an X.509 certificate.
    public static func extractSPKIDER(from certificateDER: Data) -> Data? {
        let bytes = Array(certificateDER)
        var outerCursor = 0
        guard let cert = readDERElement(bytes, offset: &outerCursor),
              cert.tag == 0x30
        else {
            return nil
        }

        var certCursor = cert.contentRange.lowerBound
        guard let tbs = readDERElement(bytes, offset: &certCursor),
              tbs.tag == 0x30,
              tbs.fullRange.upperBound <= cert.contentRange.upperBound
        else {
            return nil
        }

        var tbsCursor = tbs.contentRange.lowerBound
        let tbsEnd = tbs.contentRange.upperBound

        // Optional explicit [0] version tag for X.509 v2/v3 certificates.
        if tbsCursor < tbsEnd, bytes[tbsCursor] == 0xA0 {
            guard readDERElement(bytes, offset: &tbsCursor) != nil,
                  tbsCursor <= tbsEnd
            else {
                return nil
            }
        }

        // Skip serialNumber, signature, issuer, validity, and subject.
        let skippedTags: [UInt8] = [0x02, 0x30, 0x30, 0x30, 0x30]
        for expectedTag in skippedTags {
            guard let element = readDERElement(bytes, offset: &tbsCursor),
                  element.tag == expectedTag,
                  tbsCursor <= tbsEnd
            else {
                return nil
            }
        }

        // The next element is SubjectPublicKeyInfo (SEQUENCE).
        guard let spki = readDERElement(bytes, offset: &tbsCursor),
              spki.tag == 0x30,
              spki.fullRange.upperBound <= tbsEnd
        else {
            return nil
        }
        return Data(bytes[spki.fullRange])
    }

    /// Returns the SHA-256 hex digest of the SubjectPublicKeyInfo in a DER certificate.
    public static func spkiSHA256Hex(_ certificateDER: Data) -> String? {
        guard let spki = extractSPKIDER(from: certificateDER) else {
            return nil
        }
        return sha256Hex(spki)
    }

    /// Matches a DER certificate against the distrusted root table by certificate or SPKI hash.
    public static func matchDistrustedRoot(
        in certificateDER: Data,
        table: [DistrustedRootCA] = distrustedRoots
    ) -> DistrustedRootCA? {
        let certHash = certificateSHA256Hex(certificateDER)
        if let hit = table.first(where: { $0.certificateSHA256 == certHash }) {
            return hit
        }
        if let spkiHash = spkiSHA256Hex(certificateDER) {
            if let hit = table.first(where: { $0.spkiSHA256 == spkiHash }) {
                return hit
            }
        }
        return nil
    }

    /// Evaluates a verified certificate chain and returns any compromised root match.
    public static func compromisedRoot(
        inChain derChain: [Data],
        table: [DistrustedRootCA] = compromisedRoots
    ) -> DistrustedRootCA? {
        for der in derChain {
            if let hit = matchDistrustedRoot(in: der, table: table), hit.isCompromised {
                return hit
            }
        }
        return nil
    }

    /// Evaluates a verified certificate chain and returns any retired root matches.
    public static func retiredRoots(
        inChain derChain: [Data],
        table: [DistrustedRootCA] = retiredRoots
    ) -> [DistrustedRootCA] {
        var found: [DistrustedRootCA] = []
        for der in derChain {
            if let hit = matchDistrustedRoot(in: der, table: table), !hit.isCompromised {
                found.append(hit)
            }
        }
        return found
    }

    private struct DERElement {
        let tag: UInt8
        let fullRange: Range<Int>
        let contentRange: Range<Int>
    }

    private static func readDERElement(_ bytes: [UInt8], offset: inout Int) -> DERElement? {
        guard offset < bytes.count else { return nil }
        let start = offset
        let tag = bytes[offset]
        offset += 1

        guard offset < bytes.count else { return nil }
        let lenByte = bytes[offset]
        offset += 1

        let length: Int
        if lenByte < 0x80 {
            length = Int(lenByte)
        } else {
            let count = Int(lenByte & 0x7F)
            guard count >= 1 && count <= 4 && offset + count <= bytes.count else {
                return nil
            }
            var value = 0
            for _ in 0..<count {
                value = (value << 8) | Int(bytes[offset])
                offset += 1
            }
            length = value
        }

        guard length >= 0 && offset + length <= bytes.count else {
            return nil
        }
        let contentStart = offset
        let contentEnd = offset + length
        offset = contentEnd
        return DERElement(
            tag: tag,
            fullRange: start..<contentEnd,
            contentRange: contentStart..<contentEnd
        )
    }

    private static func sha256Hex(_ data: Data) -> String {
        SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    }
}

/// URLSession delegate that rejects compromised root CAs and enforces same-origin redirects.
public final class TLSGuard: NSObject, URLSessionDelegate, URLSessionTaskDelegate, @unchecked Sendable {
    public static let defaultMaxRedirects = 5

    private let maxRedirects: Int
    private let compromisedRoots: [DistrustedRootCA]
    private let retiredRoots: [DistrustedRootCA]
    private let logger: GadgetLogger
    private let lock = NSLock()
    private var redirectCounts: [Int: Int] = [:]
    private var warnedRetiredNames: Set<String> = []

    public init(
        maxRedirects: Int = TLSGuard.defaultMaxRedirects,
        compromisedRoots: [DistrustedRootCA] = CertificatePinPolicy.compromisedRoots,
        retiredRoots: [DistrustedRootCA] = CertificatePinPolicy.retiredRoots,
        logger: GadgetLogger = DefaultGadgetLogger()
    ) {
        self.maxRedirects = maxRedirects
        self.compromisedRoots = compromisedRoots
        self.retiredRoots = retiredRoots
        self.logger = logger
        super.init()
    }

    /// Evaluates a server trust object and returns an error description if rejected.
    public func evaluateServerTrust(_ serverTrust: SecTrust) -> String? {
        var cfError: CFError?
        guard SecTrustEvaluateWithError(serverTrust, &cfError) else {
            let detail = (cfError as Error?)?.localizedDescription ?? "TLS trust evaluation failed"
            return detail
        }

        guard let certificates = SecTrustCopyCertificateChain(serverTrust) as? [SecCertificate],
              !certificates.isEmpty
        else {
            return "Empty TLS certificate chain"
        }

        let derChain = certificates.map { SecCertificateCopyData($0) as Data }

        if let compromised = CertificatePinPolicy.compromisedRoot(inChain: derChain, table: compromisedRoots) {
            logger.error("TLSGuard", "Rejected TLS chain anchored at compromised root: \(compromised.name)")
            return "Compromised root CA rejected: \(compromised.name)"
        }

        let retired = CertificatePinPolicy.retiredRoots(inChain: derChain, table: retiredRoots)
        if !retired.isEmpty {
            lock.lock()
            let freshWarnings = retired.filter { warnedRetiredNames.insert($0.name).inserted }
            lock.unlock()
            for root in freshWarnings {
                logger.warning("TLSGuard", "TLS chain uses retired root CA: \(root.name)")
            }
        }

        return nil
    }

    /// Validates whether an HTTP redirect is permitted under same-origin and method rules.
    public func evaluateRedirect(
        taskID: Int,
        originalRequest: URLRequest?,
        currentRequest: URLRequest?,
        response: HTTPURLResponse,
        proposedRequest: URLRequest
    ) -> URLRequest? {
        guard let sourceURL = currentRequest?.url ?? originalRequest?.url,
              let targetURL = proposedRequest.url
        else {
            logger.warning("TLSGuard", "Blocked HTTP \(response.statusCode) redirect with missing URL")
            return nil
        }

        guard ServerHosts.sameOrigin(sourceURL, targetURL) else {
            logger.warning("TLSGuard", "HTTP \(response.statusCode): blocked redirect to another origin")
            return nil
        }

        let originalMethod = (originalRequest?.httpMethod ?? currentRequest?.httpMethod ?? "GET").uppercased()
        if originalMethod != "GET" && response.statusCode != 307 && response.statusCode != 308 {
            logger.warning("TLSGuard", "HTTP \(response.statusCode): blocked redirect of \(originalMethod)")
            return nil
        }

        lock.lock()
        let count = redirectCounts[taskID] ?? 0
        if count >= maxRedirects {
            lock.unlock()
            logger.warning("TLSGuard", "HTTP \(response.statusCode): blocked redirect exceeding limit \(maxRedirects)")
            return nil
        }
        redirectCounts[taskID] = count + 1
        lock.unlock()

        var forwarded = URLRequest(url: targetURL)
        forwarded.httpMethod = originalMethod
        forwarded.timeoutInterval = originalRequest?.timeoutInterval ?? proposedRequest.timeoutInterval
        if originalMethod != "GET" {
            forwarded.httpBody = originalRequest?.httpBody ?? proposedRequest.httpBody
        }
        let headerSource = currentRequest?.allHTTPHeaderFields ?? originalRequest?.allHTTPHeaderFields ?? [:]
        for (key, value) in headerSource {
            if key.lowercased() == "proxy-authorization" {
                continue
            }
            forwarded.setValue(value, forHTTPHeaderField: key)
        }
        return forwarded
    }

    // MARK: - URLSessionDelegate

    public func urlSession(
        _ session: URLSession,
        didReceive challenge: URLAuthenticationChallenge,
        completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void
    ) {
        guard challenge.protectionSpace.authenticationMethod == NSURLAuthenticationMethodServerTrust else {
            completionHandler(.performDefaultHandling, nil)
            return
        }
        guard let serverTrust = challenge.protectionSpace.serverTrust else {
            completionHandler(.cancelAuthenticationChallenge, nil)
            return
        }
        if evaluateServerTrust(serverTrust) != nil {
            completionHandler(.cancelAuthenticationChallenge, nil)
            return
        }
        completionHandler(.useCredential, URLCredential(trust: serverTrust))
    }

    // MARK: - URLSessionTaskDelegate

    public func urlSession(
        _ session: URLSession,
        task: URLSessionTask,
        willPerformHTTPRedirection response: HTTPURLResponse,
        newRequest request: URLRequest,
        completionHandler: @escaping (URLRequest?) -> Void
    ) {
        let allowed = evaluateRedirect(
            taskID: task.taskIdentifier,
            originalRequest: task.originalRequest,
            currentRequest: task.currentRequest,
            response: response,
            proposedRequest: request
        )
        completionHandler(allowed)
    }

    public func urlSession(
        _ session: URLSession,
        task: URLSessionTask,
        didCompleteWithError error: Error?
    ) {
        lock.lock()
        redirectCounts.removeValue(forKey: task.taskIdentifier)
        lock.unlock()
    }
}
