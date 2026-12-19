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

private struct VMSelectVectorFile: Decodable {
    let cases: [VMSelectVectorCase]
}

private struct VMSelectVectorCase: Decodable {
    let name: String
    let vms: [VMSelectVectorEntry]
    let preferred: String
    let expect: VMSelectVectorExpectation
}

private struct VMSelectVectorEntry: Decodable {
    let vm_id: String
    let vm_name: String
    let vm_url: String
    let is_default: Bool
}

private struct VMSelectVectorExpectation: Decodable {
    let vm_name: String
    let session_id: String?
}

final class VMSelectVectorTests: XCTestCase {
    private static func repoRootURL() -> URL {
        URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
    }

    func testAllProtocolVMSelectVectorsPass() throws {
        let vectorURL = Self.repoRootURL().appendingPathComponent("protocols/test-vectors/vm-select-v1.json")
        let data = try Data(contentsOf: vectorURL)
        let suite = try JSONDecoder().decode(VMSelectVectorFile.self, from: data)
        XCTAssertEqual(suite.cases.count, 7)

        for vectorCase in suite.cases {
            let vms = vectorCase.vms.map {
                VMInfo(
                    vmURL: $0.vm_url,
                    vmAuthToken: "synthetic-token",
                    vmName: $0.vm_name,
                    vmID: $0.vm_id,
                    isDefault: $0.is_default
                )
            }
            let selected = try XCTUnwrap(
                MuseAPIClient.selectVM(from: vms, preferredVMID: vectorCase.preferred),
                vectorCase.name
            )
            XCTAssertEqual(selected.vmName, vectorCase.expect.vm_name, vectorCase.name)
            XCTAssertEqual(MuseAPIClient.vmSessionID(for: selected), vectorCase.expect.session_id, vectorCase.name)
            XCTAssertEqual(selected.sessionID, vectorCase.expect.session_id, vectorCase.name)
        }
    }

    func testExplicitVMIDBeatsEarlierURLLabelMatch() throws {
        // Explicit vm_id must win even when an earlier entry matches via its URL host label.
        let vms = [
            VMInfo(
                vmURL: "wss://a1.example/",
                vmAuthToken: "tok-url",
                vmName: "EarlierURLMatch",
                vmID: "",
                isDefault: true
            ),
            VMInfo(
                vmURL: "wss://office.example/",
                vmAuthToken: "tok-explicit",
                vmName: "LaterExplicitID",
                vmID: "a1",
                isDefault: false
            ),
        ]
        let selected = try XCTUnwrap(MuseAPIClient.selectVM(from: vms, preferredVMID: "a1"))
        XCTAssertEqual(selected.vmName, "LaterExplicitID")
        XCTAssertEqual(selected.sessionID, "a1")
    }

    func testRefreshAuthorizationHeaderAndPayloadUnwrap() throws {
        XCTAssertEqual(
            MuseAPIClient.refreshAuthorizationHeader(for: "raw-token"),
            "Bearer hatch_refresh:raw-token"
        )
        XCTAssertEqual(
            MuseAPIClient.refreshAuthorizationHeader(for: "hatch_refresh:raw-token"),
            "Bearer hatch_refresh:raw-token"
        )
        XCTAssertEqual(
            MuseAPIClient.refreshAuthorizationHeader(for: "prefix:nested:raw-token"),
            "Bearer hatch_refresh:raw-token"
        )

        let flat = Data(#"{"access_token":"a1","refresh_token":"r1"}"#.utf8)
        XCTAssertEqual(
            try MuseAPIClient.parseRefreshResponse(flat),
            TokenPair(accessToken: "a1", refreshToken: "r1")
        )

        let wrapped = Data(#"{"payload":{"access_token":"a2","refresh_token":"r2"}}"#.utf8)
        XCTAssertEqual(
            try MuseAPIClient.parseRefreshResponse(wrapped),
            TokenPair(accessToken: "a2", refreshToken: "r2")
        )

        let missing = Data(#"{"access_token":"a3"}"#.utf8)
        XCTAssertThrowsError(try MuseAPIClient.parseRefreshResponse(missing)) { error in
            XCTAssertEqual(error as? MuseAPIError, .missingTokens)
        }
    }

    func testFetchVMsResponseParsingAndBackendErrors() throws {
        let body = Data("""
        {
          "vm_list": [
            {"vm_ws_url": "wss://one.example/", "vm_auth_token": "tok1", "vm_name": "One", "vm_id": "id-1", "default": true},
            {"vm_url": "wss://two.example/", "vm_auth_token": "tok2", "vm_name": "Two"},
            {"vm_url": "wss://skip.example/"}
          ]
        }
        """.utf8)
        let vms = try MuseAPIClient.parseFetchVMsResponse(body)
        XCTAssertEqual(vms.count, 2)
        XCTAssertEqual(vms[0].vmURL, "wss://one.example/")
        XCTAssertEqual(vms[0].vmID, "id-1")
        XCTAssertTrue(vms[0].isDefault)
        XCTAssertEqual(vms[1].vmURL, "wss://two.example/")
        XCTAssertEqual(vms[1].sessionID, "two")

        let errBody = Data(#"{"error_title":"Denied","backend_error_code":"ERR_42"}"#.utf8)
        XCTAssertThrowsError(try MuseAPIClient.parseFetchVMsResponse(errBody)) { error in
            XCTAssertEqual(error as? MuseAPIError, .backendError(title: "Denied", code: "ERR_42"))
        }
    }

    func testIdentityDerivationSDKTokenValidationAndCredentialOwnerIsolation() throws {
        // Locally-administered unicast MAC bit check.
        let mac = try GadgetIdentity.generateMAC(randomBytes: { _ in Data([0xFF, 0x11, 0x22, 0xAB, 0xCD, 0xEF]) })
        XCTAssertEqual(mac, "fe:11:22:ab:cd:ef")
        XCTAssertTrue(GadgetIdentity.isValidMAC(mac))

        let identity = GadgetIdentity(mac: mac)
        XCTAssertEqual(identity.setupNodeID, "gadget-abcdef")
        XCTAssertEqual(identity.nodeID, "gadget-abcdef")
        XCTAssertEqual(identity.deviceID, "hatch-link:fe:11:22:ab:cd:ef")
        XCTAssertEqual(identity.bleName, "MuseGadgetABCDEF")

        let paired = identity.withPairedNodeID("homelink-123456")
        XCTAssertEqual(paired.nodeID, "homelink-123456")
        XCTAssertEqual(paired.setupNodeID, "gadget-abcdef")

        // Valid SDK token ends in canonical base64url last-character set.
        let validRaw = "mgst_" + String(repeating: "A", count: 42) + "0"
        let token = try SDKToken(rawValue: validRaw)
        XCTAssertTrue(token.fingerprint.hasPrefix("48 chars, sha256 "))
        XCTAssertFalse(token.description.contains("mgst_"))
        XCTAssertEqual(SDKToken.fingerprint(of: nil), "none")

        // Invalid last character ('B' not in [AEIMQUYcgkosw048]) rejected.
        XCTAssertThrowsError(try SDKToken(rawValue: "mgst_" + String(repeating: "A", count: 42) + "B"))
        XCTAssertThrowsError(try SDKToken(rawValue: "bad_" + String(repeating: "A", count: 43)))

        // Owner isolation and pairingID rotation.
        let store = InMemoryCredentialStore()
        let first = try store.saveNewPairing(PairingCredentials(
            accessToken: "a1",
            refreshToken: "r1",
            nodeID: "gadget-abcdef"
        ))
        XCTAssertFalse(first.pairingID.isEmpty)
        XCTAssertEqual(store.ownerWipeCount, 1)

        let rotated = try XCTUnwrap(store.updateRotatedTokens(
            accessToken: "a2",
            refreshToken: "r2",
            savedAt: 100,
            expectedOwnerID: first.ownerID
        ))
        XCTAssertEqual(rotated.pairingID, first.pairingID)
        XCTAssertEqual(rotated.accessToken, "a2")

        // New pairing replaces owner and wipes prior owner state.
        let second = try store.saveNewPairing(PairingCredentials(
            accessToken: "b1",
            refreshToken: "r3",
            nodeID: "gadget-abcdef"
        ))
        XCTAssertNotEqual(second.pairingID, first.pairingID)
        XCTAssertEqual(store.ownerWipeCount, 2)

        // Stale rotation and stale forgetOwner must not touch the newer owner.
        XCTAssertNil(try store.updateRotatedTokens(
            accessToken: "stale",
            refreshToken: "stale-r",
            savedAt: 200,
            expectedOwnerID: first.ownerID
        ))
        XCTAssertFalse(try store.forgetOwner(expectedOwnerID: first.ownerID))
        XCTAssertEqual(try store.loadCredentials()?.pairingID, second.pairingID)

        // Current owner forget succeeds and wipes state.
        XCTAssertTrue(try store.forgetOwner(expectedOwnerID: second.ownerID))
        XCTAssertNil(try store.loadCredentials())
        XCTAssertEqual(store.ownerWipeCount, 3)
    }

    func testMuseAPIClientHTTPHeadersPayloadAnd401Handling() async throws {
        let config = URLSessionConfiguration.ephemeral
        config.protocolClasses = [MockAPIURLProtocol.self]
        let session = URLSession(configuration: config)
        defer { session.finishTasksAndInvalidate() }
        let client = MuseAPIClient(session: session)

        // 1. GET /fetch_vms sends X-API-Version: 1.0.0 and Bearer access token.
        MockAPIURLProtocol.setHandler { request in
            XCTAssertEqual(request.httpMethod, "GET")
            XCTAssertEqual(request.url?.absoluteString, "https://api.muse.ai/fetch_vms")
            XCTAssertEqual(request.value(forHTTPHeaderField: "Authorization"), "Bearer dev-access")
            XCTAssertEqual(request.value(forHTTPHeaderField: "X-API-Version"), "1.0.0")
            let body = Data(#"{"vm_list":[{"vm_ws_url":"wss://alpha.example/","vm_auth_token":"vm-tok","vm_id":"alpha","default":true}]}"#.utf8)
            let url = try XCTUnwrap(request.url)
            let response = try XCTUnwrap(HTTPURLResponse(url: url, statusCode: 200, httpVersion: nil, headerFields: nil))
            return (response, body)
        }
        let vms = try await client.fetchVMs(accessToken: "dev-access", apiURLV2: "https://api.muse.ai")
        XCTAssertEqual(vms.count, 1)
        XCTAssertEqual(vms[0].sessionID, "alpha")

        // 2. POST /device_token/refresh sends the refresh prefix with raw token suffix and unwraps payload.
        let sdkToken = try SDKToken(rawValue: "mgst_" + String(repeating: "A", count: 42) + "0")
        MockAPIURLProtocol.setHandler { request in
            XCTAssertEqual(request.httpMethod, "POST")
            XCTAssertEqual(request.url?.absoluteString, "https://api.muse.ai/device_token/refresh")
            XCTAssertEqual(request.value(forHTTPHeaderField: "Authorization"), "Bearer hatch_refresh:raw-r")
            let bodyData = MockAPIURLProtocol.readBody(from: request)
            let parsed = CompactJSON.decodeObject(bodyData)
            XCTAssertEqual(parsed?["device_id"]?.stringValue, "gadget-abcdef")
            XCTAssertEqual(parsed?["sdk_token"]?.stringValue, sdkToken.rawValue)
            let respBody = Data(#"{"payload":{"access_token":"new-a","refresh_token":"new-r"}}"#.utf8)
            let url = try XCTUnwrap(request.url)
            let response = try XCTUnwrap(HTTPURLResponse(url: url, statusCode: 200, httpVersion: nil, headerFields: nil))
            return (response, respBody)
        }
        let rotated = try await client.refreshDeviceToken(
            refreshToken: "hatch_refresh:raw-r",
            deviceID: "gadget-abcdef",
            apiURLV2: nil,
            sdkToken: sdkToken
        )
        XCTAssertEqual(rotated, TokenPair(accessToken: "new-a", refreshToken: "new-r"))

        // 3. HTTP 401 maps to MuseAPIError.unauthorized.
        MockAPIURLProtocol.setHandler { request in
            let url = try XCTUnwrap(request.url)
            let response = try XCTUnwrap(HTTPURLResponse(url: url, statusCode: 401, httpVersion: nil, headerFields: nil))
            return (response, Data())
        }
        do {
            _ = try await client.refreshDeviceToken(
                refreshToken: "raw-r",
                deviceID: "gadget-abcdef",
                apiURLV2: nil,
                sdkToken: nil
            )
            XCTFail("Expected unauthorized error")
        } catch let error as MuseAPIError {
            XCTAssertEqual(error, .unauthorized)
        }
    }
}

private final class MockAPIURLProtocol: URLProtocol {
    private static let lock = NSLock()
    private static var handler: ((URLRequest) throws -> (HTTPURLResponse, Data))?

    static func setHandler(_ block: @escaping (URLRequest) throws -> (HTTPURLResponse, Data)) {
        lock.lock()
        handler = block
        lock.unlock()
    }

    static func readBody(from request: URLRequest) -> Data {
        if let body = request.httpBody { return body }
        guard let stream = request.httpBodyStream else { return Data() }
        stream.open()
        defer { stream.close() }
        var data = Data()
        var buffer = [UInt8](repeating: 0, count: 1024)
        while stream.hasBytesAvailable {
            let count = stream.read(&buffer, maxLength: buffer.count)
            if count <= 0 { break }
            data.append(buffer, count: count)
        }
        return data
    }

    override class func canInit(with request: URLRequest) -> Bool { true }
    override class func canonicalRequest(for request: URLRequest) -> URLRequest { request }

    override func startLoading() {
        Self.lock.lock()
        let activeHandler = Self.handler
        Self.lock.unlock()
        guard let activeHandler else {
            client?.urlProtocol(self, didFailWithError: URLError(.unknown))
            return
        }
        do {
            let (response, data) = try activeHandler(request)
            client?.urlProtocol(self, didReceive: response, cacheStoragePolicy: .notAllowed)
            client?.urlProtocol(self, didLoad: data)
            client?.urlProtocolDidFinishLoading(self)
        } catch {
            client?.urlProtocol(self, didFailWithError: error)
        }
    }

    override func stopLoading() {}
}
