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

private final class RecordingLogger: GadgetLogger, @unchecked Sendable {
    private let lock = NSLock()
    private var entries: [String] = []

    func log(_ level: GadgetLogLevel, category: String, message: String) {
        lock.lock()
        entries.append(message)
        lock.unlock()
    }

    var messages: [String] {
        lock.lock()
        defer { lock.unlock() }
        return entries
    }
}

final class ServerHostsTests: XCTestCase {
    private static func repoRootURL() -> URL {
        URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
    }

    private let refusedAPIURLs = [
        "http://api.muse.ai",
        "HTTPS://api.muse.ai",
        "https://API.MUSE.AI",
        "api.muse.ai",
        "//api.muse.ai",
        "https://api.muse.ai/",
        "https://api.muse.ai/hatch",
        "https://api.muse.ai?x=1",
        "https://api.muse.ai#x",
        "https://api.muse.ai.",
        "https://api.muse.ai:443",
        "https://api.muse.ai:8443",
        "https://user@api.muse.ai",
        "https://api.muse.ai@evil.example",
        "https://api.muse.ai\\@evil.example",
        "https://evil.example/https://api.muse.ai",
        "https://api.muse.ai.evil.example",
        "https://evilapi.muse.ai",
        "https://evil.api.muse.ai",
        "https://muse.ai",
        "https://evilmuse.ai",
        "https://meta.ai",
        "https://evil.meta.ai",
        "https://www.meta.ai",
        "https://hatch-api.meta.ai.evil.example",
        "https://hatch.metaaivm.com",
        "https://vm-1.metaaivm.com",
        " https://api.muse.ai",
        "https://api.muse.ai ",
        "https://api.muse.ai\r\nX-Injected: 1",
        "wss://api.muse.ai",
    ]

    private let refusedNoiseHosts = [
        "evilmetaaivm.com",
        "metaaivm.com",
        "metaaivm.com.evil.com",
        "hatch.metaaivm.com.evil.com",
        "evil.hatch.metaaivm.com",
        "hatchmetaaivm.com",
        "vm-1.metaaivm.com",
        "0123abcd-0000-4000-8000-000000000000.metaaivm.com",
        "HATCH.METAAIVM.COM",
        "hatch.metaaivm.com.",
        "hatch.metaaivm.com:443",
        "hatch.metaaivm.com:8443",
        "user@hatch.metaaivm.com",
        "hatch.metaaivm.com@evil.com",
        "https://hatch.metaaivm.com",
        "wss://hatch.metaaivm.com",
        "hatch.metaaivm.com/",
        "hatch.metaaivm.com/v1/noise",
        "hatch.metaaivm.com?vm_id=x",
        "hatch.metaaivm.com\r\nX-Injected: 1",
        " hatch.metaaivm.com",
        "hatch.metaaivm.com ",
        "api.muse.ai",
        "evil.example",
    ]

    func testStrictAllowlistAndNonStringCoercion() {
        XCTAssertTrue(ServerHosts.isAPIAllowed("https://api.muse.ai"))
        XCTAssertTrue(ServerHosts.isAPIAllowed("https://hatch-api.meta.ai"))
        XCTAssertTrue(ServerHosts.isAPIAllowed(""))
        XCTAssertTrue(ServerHosts.isAPIAllowed(nil))

        XCTAssertTrue(ServerHosts.isNoiseAllowed("hatch.metaaivm.com"))
        XCTAssertTrue(ServerHosts.isNoiseAllowed(""))
        XCTAssertTrue(ServerHosts.isNoiseAllowed(nil))

        for bad in refusedAPIURLs {
            XCTAssertFalse(ServerHosts.isAPIAllowed(bad), "Expected refused API URL: \(bad)")
            XCTAssertTrue(ServerHosts.isAPIAllowed(bad, allowCustomHosts: true))
        }
        for bad in refusedNoiseHosts {
            XCTAssertFalse(ServerHosts.isNoiseAllowed(bad), "Expected refused Noise host: \(bad)")
            XCTAssertTrue(ServerHosts.isNoiseAllowed(bad, allowCustomHosts: true))
        }

        // JSON non-string values are rejected by is*Allowed(json:) and coerced to "" by coerceText.
        XCTAssertFalse(ServerHosts.isAPIAllowed(json: .int(1)))
        XCTAssertFalse(ServerHosts.isNoiseAllowed(json: .array([.string("hatch.metaaivm.com")])))
        XCTAssertTrue(ServerHosts.isAPIAllowed(json: .null))
        XCTAssertTrue(ServerHosts.isNoiseAllowed(json: nil))

        XCTAssertEqual(ServerHosts.coerceText(JSONValue.int(7)), "")
        XCTAssertEqual(ServerHosts.coerceText(JSONValue.bool(true)), "")
        XCTAssertEqual(ServerHosts.coerceText(JSONValue.array([.string("x")])), "")
        XCTAssertEqual(ServerHosts.coerceText(JSONValue.null), "")
        XCTAssertEqual(ServerHosts.coerceText(JSONValue.string("ok")), "ok")
        XCTAssertEqual(ServerHosts.coerceText(123 as Any), "")
    }

    func testSavedHostFallbackDoesNotLogDisallowedValue() throws {
        let logger = RecordingLogger()
        let badAPI = "https://api.muse.ai.evil.example"
        let badNoise = "hatch.metaaivm.com.evil.com"

        XCTAssertEqual(ServerHosts.resolvedAPIRoot(badAPI, logger: logger), "https://api.muse.ai")
        XCTAssertEqual(ServerHosts.resolvedNoiseHost(badNoise, logger: logger), "hatch.metaaivm.com")
        for line in logger.messages {
            XCTAssertFalse(line.contains(badAPI))
            XCTAssertFalse(line.contains(badNoise))
        }

        let fetchURL = try ServerHosts.fetchVMsURL(apiURLV2: badAPI)
        XCTAssertEqual(fetchURL.absoluteString, "https://api.muse.ai/fetch_vms")

        let refreshURL = try ServerHosts.tokenRefreshURL(apiURLV2: "https://api.muse.ai")
        XCTAssertEqual(refreshURL.absoluteString, "https://api.muse.ai/device_token/refresh")

        let wsURL = try ServerHosts.noiseWebSocketURL(noiseHost: badNoise, vmID: "vm-1")
        XCTAssertEqual(wsURL.absoluteString, "wss://hatch.metaaivm.com/v1/noise?vm_id=vm-1")

        XCTAssertThrowsError(try ServerHosts.noiseWebSocketURL(vmID: "")) { error in
            XCTAssertEqual(error as? MuseAPIError, .invalidURL("VM identifier must not be empty"))
        }
    }

    func testSameOriginAndTLSGuardRedirectPolicy() throws {
        let originA = try XCTUnwrap(URL(string: "https://api.muse.ai/fetch_vms"))
        let originA443 = try XCTUnwrap(URL(string: "https://API.MUSE.AI:443/v2/fetch_vms"))
        let originHTTP = try XCTUnwrap(URL(string: "http://api.muse.ai/fetch_vms"))
        let originEvil = try XCTUnwrap(URL(string: "https://evil.example/fetch_vms"))
        let originPort = try XCTUnwrap(URL(string: "https://api.muse.ai:8443/fetch_vms"))
        let originUser = try XCTUnwrap(URL(string: "https://user@api.muse.ai/fetch_vms"))

        XCTAssertTrue(ServerHosts.sameOrigin(originA, originA443))
        XCTAssertFalse(ServerHosts.sameOrigin(originA, originHTTP))
        XCTAssertFalse(ServerHosts.sameOrigin(originA, originEvil))
        XCTAssertFalse(ServerHosts.sameOrigin(originA, originPort))
        XCTAssertFalse(ServerHosts.sameOrigin(originA, originUser))

        let guardObj = TLSGuard(maxRedirects: 5)

        // GET same-origin allows up to 5 redirects and blocks the 6th.
        var getReq = URLRequest(url: originA)
        getReq.httpMethod = "GET"
        getReq.setValue("Bearer secret-token", forHTTPHeaderField: "Authorization")
        getReq.setValue("Basic proxy-cred", forHTTPHeaderField: "Proxy-Authorization")

        let response302 = try XCTUnwrap(HTTPURLResponse(
            url: originA,
            statusCode: 302,
            httpVersion: "HTTP/1.1",
            headerFields: nil
        ))

        for hop in 1...5 {
            let next = try XCTUnwrap(guardObj.evaluateRedirect(
                taskID: 10,
                originalRequest: getReq,
                currentRequest: getReq,
                response: response302,
                proposedRequest: URLRequest(url: originA443)
            ), "Expected hop \(hop) to be allowed")
            XCTAssertNil(next.value(forHTTPHeaderField: "Proxy-Authorization"))
            XCTAssertEqual(next.value(forHTTPHeaderField: "Authorization"), "Bearer secret-token")
        }
        // 6th hop blocked.
        XCTAssertNil(guardObj.evaluateRedirect(
            taskID: 10,
            originalRequest: getReq,
            currentRequest: getReq,
            response: response302,
            proposedRequest: URLRequest(url: originA443)
        ))

        // Cross-origin redirect blocked immediately.
        XCTAssertNil(guardObj.evaluateRedirect(
            taskID: 11,
            originalRequest: getReq,
            currentRequest: getReq,
            response: response302,
            proposedRequest: URLRequest(url: originEvil)
        ))

        // POST allows 307 and 308 only; rejects 301/302/303.
        var postReq = URLRequest(url: originA)
        postReq.httpMethod = "POST"
        postReq.httpBody = Data(#"{"device_id":"gadget-000001"}"#.utf8)

        for status in [301, 302, 303] {
            let resp = try XCTUnwrap(HTTPURLResponse(url: originA, statusCode: status, httpVersion: nil, headerFields: nil))
            XCTAssertNil(guardObj.evaluateRedirect(
                taskID: 20 + status,
                originalRequest: postReq,
                currentRequest: postReq,
                response: resp,
                proposedRequest: URLRequest(url: originA443)
            ))
        }
        for status in [307, 308] {
            let resp = try XCTUnwrap(HTTPURLResponse(url: originA, statusCode: status, httpVersion: nil, headerFields: nil))
            let allowed = try XCTUnwrap(guardObj.evaluateRedirect(
                taskID: 30 + status,
                originalRequest: postReq,
                currentRequest: postReq,
                response: resp,
                proposedRequest: URLRequest(url: originA443)
            ))
            XCTAssertEqual(allowed.httpMethod, "POST")
            XCTAssertEqual(allowed.httpBody, postReq.httpBody)
        }
    }

    func testDistrustedRootsMatchPublishedPEMVectors() throws {
        let pemURL = Self.repoRootURL().appendingPathComponent("linux/tests/vectors/distrusted_roots.pem")
        let pemText = try String(contentsOf: pemURL, encoding: .utf8)
        let parsed = parsePublishedPEMRoots(pemText)
        XCTAssertEqual(parsed.count, 4)

        for (index, (name, der)) in parsed.enumerated() {
            let expected = CertificatePinPolicy.distrustedRoots[index]
            XCTAssertEqual(name, expected.name)
            XCTAssertEqual(CertificatePinPolicy.certificateSHA256Hex(der), expected.certificateSHA256, name)
            XCTAssertEqual(CertificatePinPolicy.spkiSHA256Hex(der), expected.spkiSHA256, name)

            let matched = try XCTUnwrap(CertificatePinPolicy.matchDistrustedRoot(in: der), name)
            XCTAssertEqual(matched.name, name)

            if expected.isCompromised {
                XCTAssertEqual(CertificatePinPolicy.compromisedRoot(inChain: [der])?.name, name)
            } else {
                XCTAssertNil(CertificatePinPolicy.compromisedRoot(inChain: [der]))
                XCTAssertEqual(CertificatePinPolicy.retiredRoots(inChain: [der]).map(\.name), [name])
            }
        }
    }

    private func parsePublishedPEMRoots(_ text: String) -> [(String, Data)] {
        var results: [(String, Data)] = []
        let lines = text.split(separator: "\n", omittingEmptySubsequences: false).map(String.init)
        var currentName = ""
        var inBlock = false
        var base64Lines: [String] = []

        for line in lines {
            if line.hasPrefix("# ") && !inBlock {
                currentName = String(line.dropFirst(2)).trimmingCharacters(in: .whitespaces)
            } else if line.contains("-----BEGIN CERTIFICATE-----") {
                inBlock = true
                base64Lines.removeAll(keepingCapacity: true)
            } else if line.contains("-----END CERTIFICATE-----") {
                inBlock = false
                if let der = Data(base64Encoded: base64Lines.joined(), options: .ignoreUnknownCharacters) {
                    results.append((currentName, der))
                }
            } else if inBlock {
                base64Lines.append(line.trimmingCharacters(in: .whitespacesAndNewlines))
            }
        }
        return results
    }
}
