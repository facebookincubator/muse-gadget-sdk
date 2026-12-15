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

final class NoiseTests: XCTestCase {
    // MARK: - Helpers

    private func hex(_ string: String) -> Data {
        let chars = Array(string)
        var bytes: [UInt8] = []
        bytes.reserveCapacity(chars.count / 2)
        var i = 0
        while i + 1 < chars.count {
            let pair = String([chars[i], chars[i + 1]])
            bytes.append(UInt8(pair, radix: 16)!)
            i += 2
        }
        return Data(bytes)
    }

    // MARK: - Cacophony Noise_XX_25519_AESGCM_SHA256 Vector

    func testCacophonyNoiseXXVectorByteForByte() throws {
        // Vector from esp32/tests/noise_xx_vector_harness.cpp (cacophony vectors/cacophony.txt).
        let prologue = hex("4a6f686e2047616c74")
        let initiatorStatic = hex("e61ef9919cde45dd5f82166404bd08e38bceb5dfdfded0a34c8df7ed542214d1")
        let initiatorEphemeral = hex("893e28b9dc6ca8d611ab664754b8ceb7bac5117349a4439a6b0569da977c464a")
        let responderStatic = hex("4a3acbfdb163dec651dfa3194dece676d437029c62a408b4c5ea9114246e4893")
        let responderEphemeral = hex("bbdb4cdbd309f1a1f2e1456967fe288cadd6f712d65dc7b7793d5e63da6b375b")
        let expectedHash = hex("1b7aefb1125762aa21a252890d00af54519638b76437444538f9a52f21e2e0dc")

        let msg0Payload = hex("4c756477696720766f6e204d69736573")
        let msg0Expected = hex(
            "ca35def5ae56cec33dc2036731ab14896bc4c75dbb07a61f879f8e3afa4c7944"
            + "4c756477696720766f6e204d69736573"
        )

        let msg1Payload = hex("4d757272617920526f746862617264")
        let msg1Expected = hex(
            "95ebc60d2b1fa672c1f46a8aa265ef51bfe38e7ccb39ec5be34069f144808843"
            + "757117acceb05bd7a45733bc22015c97a9d0cbaf41b80446d5988ff5127235d7"
            + "6b79eade70f473d6a4ef521fdcbeda5340d01e028ba793fc059f2724a83af05f"
            + "12dda0448a7621a926b379a92477fd"
        )

        let msg2Payload = hex("462e20412e20486179656b")
        let msg2Expected = hex(
            "c90f1cf77eba4e50edb038991565e36c9758943a989229b6051244dc4fbecb69"
            + "46744b401af2ee1a5881b65fbb87fd07cb6a328ececc9ce6ce84c399dc332d4f"
            + "d521fa4bb7f467ce909395"
        )

        let initiator = NoiseXXInitiator(
            staticPrivateKey: initiatorStatic,
            ephemeralPrivateKey: initiatorEphemeral
        )
        let responder = NoiseXXResponder(
            staticPrivateKey: responderStatic,
            ephemeralPrivateKey: responderEphemeral
        )

        try initiator.initialize(prologue: prologue)
        try responder.initialize(prologue: prologue)

        // Message 0: -> e
        let m0 = try initiator.writeMessage1(payload: msg0Payload)
        XCTAssertEqual(m0, msg0Expected)
        let r0 = try responder.readMessage1(m0)
        XCTAssertEqual(r0, msg0Payload)

        // Message 1: <- e, ee, s, es
        let m1 = try responder.writeMessage2(payload: msg1Payload)
        XCTAssertEqual(m1, msg1Expected)
        let r1 = try initiator.readMessage2(m1)
        XCTAssertEqual(r1, msg1Payload)

        // Message 2: -> s, se
        let m2 = try initiator.writeMessage3(payload: msg2Payload)
        XCTAssertEqual(m2, msg2Expected)
        let r2 = try responder.readMessage3(m2)
        XCTAssertEqual(r2, msg2Payload)

        // Handshake hash matches both sides and the reference vector.
        XCTAssertEqual(initiator.handshakeHash, expectedHash)
        XCTAssertEqual(responder.handshakeHash, expectedHash)

        // Split transport ciphers.
        let (initSend, initRecv) = try initiator.split()
        let (respSend, respRecv) = try responder.split()

        // Transport message 3: responder -> initiator (c2, nonce 0)
        let t3Plain = hex("4361726c204d656e676572")
        let t3Expected = hex("bc3fa77f6aca3e8466d7dc6bea10013e88a6a29add5132b461806c")
        let t3Cipher = try respSend.encryptWithAD(Data(), plaintext: t3Plain)
        XCTAssertEqual(t3Cipher, t3Expected)
        XCTAssertEqual(try initRecv.decryptWithAD(Data(), ciphertext: t3Cipher), t3Plain)

        // Transport message 4: initiator -> responder (c1, nonce 0)
        let t4Plain = hex("4a65616e2d426170746973746520536179")
        let t4Expected = hex("250b01074cdfe0df2ecf8ccbf1737b15a2ddb5b52fd9a396604e9c793cee3b3bb9")
        let t4Cipher = try initSend.encryptWithAD(Data(), plaintext: t4Plain)
        XCTAssertEqual(t4Cipher, t4Expected)
        XCTAssertEqual(try respRecv.decryptWithAD(Data(), ciphertext: t4Cipher), t4Plain)

        // Transport message 5: responder -> initiator (c2, nonce 1)
        let t5Plain = hex("457567656e2042f6686d20766f6e2042617765726b")
        let t5Expected = hex("449d4d433b3cdc3d02bf6fc881774b9df54366ebcffb9689bb13f14709822cd7ef42bcdb4d")
        let t5Cipher = try respSend.encryptWithAD(Data(), plaintext: t5Plain)
        XCTAssertEqual(t5Cipher, t5Expected)
        XCTAssertEqual(try initRecv.decryptWithAD(Data(), ciphertext: t5Cipher), t5Plain)
    }

    // MARK: - Loopback & IV Format

    func testInitiatorResponderRandomLoopbackAndTransport() throws {
        let initiator = NoiseXXInitiator()
        let responder = NoiseXXResponder(payload: Data("server-ready".utf8))
        try initiator.initialize()
        try responder.initialize()

        let msg1 = try initiator.writeMessage1()
        XCTAssertEqual(msg1.count, NoiseXXConstants.dhKeyLength)

        let msg2 = try responder.readMessage1AndWriteMessage2(msg1)
        let payload2 = try initiator.readMessage2(msg2)
        XCTAssertEqual(payload2, Data("server-ready".utf8))
        XCTAssertNotNil(initiator.remoteStaticPublicKey)

        let msg3 = try initiator.writeMessage3()
        _ = try responder.readMessage3(msg3)
        XCTAssertEqual(initiator.handshakeHash, responder.handshakeHash)

        let (initSend, initRecv) = try initiator.split()
        let (respSend, respRecv) = try responder.split()

        let transport = NoiseTransport(send: initSend, recv: initRecv)
        let encrypted = try transport.encryptHTTPRequest(
            method: "GET",
            path: "/api/gadget/me",
            body: Data(),
            service: .gadget,
            headers: [NoiseHeader(key: "x-app-id", value: "musegadget")]
        )
        XCTAssertEqual(encrypted.streamID, 1)
        XCTAssertEqual(encrypted.frames.count, 1)

        let serverDecoder = NoiseFrameDecoder()
        let plainFrame = try respRecv.decryptWithAD(Data(), ciphertext: encrypted.frames[0])
        let assembled = try XCTUnwrap(serverDecoder.decode(plainFrame))
        let (service, frame) = try decodeRequestEnvelope(assembled)
        XCTAssertEqual(service, .gadget)
        XCTAssertEqual(frame.streamID, 1)
        if case .request(let req) = frame.payload {
            XCTAssertEqual(req.verb, "GET")
            XCTAssertEqual(req.path, "/api/gadget/me")
            XCTAssertTrue(req.endBody)
            XCTAssertEqual(req.headers, [NoiseHeader(key: "x-app-id", value: "musegadget")])
        } else {
            XCTFail("Expected ApplicationRequest payload")
        }

        // Server responds back through NoiseTransport.
        let replyFrame = ServiceFrame.response(
            streamID: 1,
            ApplicationResponse(status: 200, body: Data("{\"ok\":true}".utf8), endBody: true)
        )
        let responseChunks = try NoiseTransportFrame.encodeFrames(for: encodeResponseEnvelope(replyFrame))
        let responseCipher = try respSend.encryptWithAD(Data(), plaintext: responseChunks[0])
        let decrypted = try XCTUnwrap(transport.decryptFrame(responseCipher))
        XCTAssertEqual(decrypted.streamID, 1)
        if case .response(let appResp) = decrypted.payload {
            XCTAssertEqual(appResp.status, 200)
            XCTAssertEqual(appResp.body, Data("{\"ok\":true}".utf8))
            XCTAssertTrue(appResp.endBody)
        } else {
            XCTFail("Expected ApplicationResponse payload")
        }
    }

    func testNonceIVLayout() {
        XCTAssertEqual(
            CipherState.buildNonceIV(0),
            Data([0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00])
        )
        XCTAssertEqual(
            CipherState.buildNonceIV(0x0102030405060708),
            Data([0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08])
        )
    }

    // MARK: - Low-Order Point Rejection

    func testRejectsAllSevenLowOrderX25519Points() throws {
        let lowOrderPoints: [Data] = [
            Data(repeating: 0x00, count: 32),
            Data([0x01] + [UInt8](repeating: 0x00, count: 31)),
            Data([
                0xE0, 0xEB, 0x7A, 0x7C, 0x3B, 0x41, 0xB8, 0xAE,
                0x16, 0x56, 0xE3, 0xFA, 0xF1, 0x9F, 0xC4, 0x6A,
                0xDA, 0x09, 0x8D, 0xEB, 0x9C, 0x32, 0xB1, 0xFD,
                0x86, 0x62, 0x05, 0x16, 0x5F, 0x49, 0xB8, 0x00,
            ]),
            Data([
                0x5F, 0x9C, 0x95, 0xBC, 0xA3, 0x50, 0x8C, 0x24,
                0xB1, 0xD0, 0xB1, 0x55, 0x9C, 0x83, 0xEF, 0x5B,
                0x04, 0x44, 0x5C, 0xC4, 0x58, 0x1C, 0x8E, 0x86,
                0xD8, 0x22, 0x4E, 0xDD, 0xD0, 0x9F, 0x11, 0x57,
            ]),
            Data([0xEC] + [UInt8](repeating: 0xFF, count: 30) + [0x7F]),
            Data([0xED] + [UInt8](repeating: 0xFF, count: 30) + [0x7F]),
            Data([0xEE] + [UInt8](repeating: 0xFF, count: 30) + [0x7F]),
        ]

        for point in lowOrderPoints {
            // Test rejection on initiator readMessage2.
            let initiator = NoiseXXInitiator()
            try initiator.initialize()
            _ = try initiator.writeMessage1()
            var fakeMsg2 = point
            fakeMsg2.append(Data(repeating: 0xAA, count: NoiseXXConstants.minimumMessage2Length - 32))
            XCTAssertThrowsError(try initiator.readMessage2(fakeMsg2)) { error in
                XCTAssertEqual(error as? NoiseProtocolError, .lowOrderPublicKey)
            }
            // Initiator must now be dead.
            XCTAssertThrowsError(try initiator.writeMessage3()) { error in
                XCTAssertEqual(error as? NoiseProtocolError, .deadHandshake)
            }

            // Test rejection with bit 255 set (RFC 7748 high-bit alias).
            var aliased = point
            aliased[31] |= 0x80
            let responder = NoiseXXResponder()
            try responder.initialize()
            XCTAssertThrowsError(try responder.readMessage1AndWriteMessage2(aliased)) { error in
                XCTAssertEqual(error as? NoiseProtocolError, .lowOrderPublicKey)
            }
        }
    }

    // MARK: - Poisoning & Nonce Exhaustion

    func testCipherStatePoisonsOnDecryptionFailure() throws {
        let key = Data(repeating: 0x42, count: 32)
        let sender = CipherState()
        let receiver = CipherState()
        try sender.initializeKey(key)
        try receiver.initializeKey(key)

        let ct0 = try sender.encryptWithAD(Data(), plaintext: Data("hello".utf8))
        let ct1 = try sender.encryptWithAD(Data(), plaintext: Data("world".utf8))

        var tampered = ct0
        tampered[0] ^= 0xFF
        XCTAssertThrowsError(try receiver.decryptWithAD(Data(), ciphertext: tampered)) { error in
            XCTAssertEqual(error as? NoiseProtocolError, .decryptionFailed)
        }
        XCTAssertTrue(receiver.isPoisoned)

        // Subsequent operations must fail with poisoned even with valid input.
        XCTAssertThrowsError(try receiver.decryptWithAD(Data(), ciphertext: ct1)) { error in
            XCTAssertEqual(error as? NoiseProtocolError, .poisoned)
        }
        XCTAssertThrowsError(try receiver.encryptWithAD(Data(), plaintext: Data())) { error in
            XCTAssertEqual(error as? NoiseProtocolError, .poisoned)
        }
    }

    func testCipherStatePoisonsAtMaxSafeNonce() throws {
        let cipher = CipherState()
        try cipher.initializeKey(Data(repeating: 0x11, count: 32))
        cipher.setNonceForTesting(NoiseXXConstants.maxSafeNonce)

        XCTAssertThrowsError(try cipher.encryptWithAD(Data(), plaintext: Data("x".utf8))) { error in
            XCTAssertEqual(error as? NoiseProtocolError, .nonceExhausted)
        }
        XCTAssertTrue(cipher.isPoisoned)
        XCTAssertThrowsError(try cipher.encryptWithAD(Data(), plaintext: Data("y".utf8))) { error in
            XCTAssertEqual(error as? NoiseProtocolError, .poisoned)
        }
    }

    func testNoiseTransportPoisonsOnDecryptError() throws {
        let initiator = NoiseXXInitiator()
        let responder = NoiseXXResponder()
        try initiator.initialize()
        try responder.initialize()
        let m1 = try initiator.writeMessage1()
        let m2 = try responder.readMessage1AndWriteMessage2(m1)
        _ = try initiator.readMessage2(m2)
        let m3 = try initiator.writeMessage3()
        _ = try responder.readMessage3(m3)

        let (sendCipher, recvCipher) = try initiator.split()
        let transport = NoiseTransport(send: sendCipher, recv: recvCipher)

        XCTAssertThrowsError(try transport.decryptFrame(Data(repeating: 0x00, count: 32)))
        XCTAssertTrue(transport.isDead)
        XCTAssertTrue(sendCipher.isPoisoned)
        XCTAssertTrue(recvCipher.isPoisoned)
        XCTAssertThrowsError(try transport.encryptHTTPRequest(method: "GET", path: "/")) { error in
            XCTAssertEqual(error as? NoiseProtocolError, .poisoned)
        }
    }

    // MARK: - Proto3 Safety & Guards

    func testProto3RejectsDelimitedLengthAboveIntMaxWithoutTrap() throws {
        // Field 1, wire type delimited (0x0A), followed by varint 0x8000000000000000 (Int.max + 1).
        var writer = Proto3Writer()
        try writer.writeKey(fieldNumber: 1, wireType: .delimited)
        writer.writeVarint(UInt64(Int.max) + 1)
        var reader = Proto3Reader(data: writer.data)
        _ = try reader.readKey()
        XCTAssertThrowsError(try reader.readDelimited()) { error in
            XCTAssertEqual(error as? Proto3Error, .lengthExceedsIntMax(UInt64(Int.max) + 1))
        }

        // Also test UInt64.max.
        var writerMax = Proto3Writer()
        try writerMax.writeKey(fieldNumber: 1, wireType: .delimited)
        writerMax.writeVarint(UInt64.max)
        var readerMax = Proto3Reader(data: writerMax.data)
        _ = try readerMax.readKey()
        XCTAssertThrowsError(try readerMax.readDelimited()) { error in
            XCTAssertEqual(error as? Proto3Error, .lengthExceedsIntMax(UInt64.max))
        }

        // Also test exact Int.max with non-zero offset (must not trap on offset + length).
        var writerExact = Proto3Writer()
        try writerExact.writeKey(fieldNumber: 1, wireType: .delimited)
        writerExact.writeVarint(UInt64(Int.max))
        var readerExact = Proto3Reader(data: writerExact.data)
        _ = try readerExact.readKey()
        XCTAssertThrowsError(try readerExact.readDelimited()) { error in
            XCTAssertEqual(error as? Proto3Error, .truncatedField)
        }
    }

    func testProto3RejectsMalformedAndTruncatedVarints() {
        // 10th byte with bit 1 set (0x02) overflows 64 bits.
        let overflow10 = Data([0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x02])
        var r1 = Proto3Reader(data: overflow10)
        XCTAssertThrowsError(try r1.readVarint()) { error in
            XCTAssertEqual(error as? Proto3Error, .malformedVarint)
        }

        // 11-byte varint with continuation bit on 10th byte.
        let overlong11 = Data([0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x81, 0x00])
        var r2 = Proto3Reader(data: overlong11)
        XCTAssertThrowsError(try r2.readVarint()) { error in
            XCTAssertEqual(error as? Proto3Error, .malformedVarint)
        }

        // Truncated varint ending with continuation bit.
        var r3 = Proto3Reader(data: Data([0x80, 0x80]))
        XCTAssertThrowsError(try r3.readVarint()) { error in
            XCTAssertEqual(error as? Proto3Error, .truncatedVarint)
        }
    }

    func testProto3SignedIntegersAndDataSlices() throws {
        var writer = Proto3Writer()
        try writer.writeInt64Field(1, value: -1)
        try writer.writeInt32Field(2, value: -42)
        try writer.writeUInt32Field(3, value: UInt32.max)
        try writer.writeStringField(4, value: "Muse")

        // Prefix junk bytes and pass a subrange Data slice with non-zero startIndex.
        var padded = Data([0xDE, 0xAD, 0xBE, 0xEF])
        padded.append(writer.data)
        let slice = padded[4...]

        var reader = Proto3Reader(data: slice)
        let k1 = try reader.readKey()
        XCTAssertEqual(k1.fieldNumber, 1)
        XCTAssertEqual(try reader.readInt64(), -1)

        let k2 = try reader.readKey()
        XCTAssertEqual(k2.fieldNumber, 2)
        XCTAssertEqual(try reader.readInt32(), -42)

        let k3 = try reader.readKey()
        XCTAssertEqual(k3.fieldNumber, 3)
        XCTAssertEqual(try reader.readUInt32(), UInt32.max)

        let k4 = try reader.readKey()
        XCTAssertEqual(k4.fieldNumber, 4)
        XCTAssertEqual(try reader.readString(), "Muse")
        XCTAssertFalse(reader.hasMore)
    }

    // MARK: - NoiseEnvelope & Chunking Limits

    func testEnvelopeRoundTripAllVariants() throws {
        let req = ServiceFrame.request(
            streamID: 7,
            ApplicationRequest(
                verb: "POST",
                path: "/api/gadget/control",
                headers: [NoiseHeader(key: "x-app-id", value: "musegadget")],
                body: Data([1, 2, 3]),
                endBody: false
            )
        )
        let encodedReq = try ServiceRequest(service: .gadget, payload: try req.encode()).encode()
        let (service, decodedReq) = try decodeRequestEnvelope(encodedReq)
        XCTAssertEqual(service, .gadget)
        XCTAssertEqual(decodedReq, req)

        let resp = ServiceFrame.response(
            streamID: 7,
            ApplicationResponse(
                status: 200,
                headers: [NoiseHeader(key: "content-type", value: "application/json")],
                body: Data("{}".utf8),
                endBody: true
            )
        )
        let encodedResp = try encodeResponseEnvelope(resp)
        let decodedResp = try ServiceFrame.decode(from: try ServiceResponse.decode(from: encodedResp).payload)
        XCTAssertEqual(decodedResp, resp)

        let chunk = ServiceFrame.bodyChunk(streamID: 7, BodyChunk(data: Data("abc".utf8), endBody: true))
        XCTAssertEqual(try ServiceFrame.decode(from: try chunk.encode()), chunk)

        let reset = ServiceFrame.reset(streamID: 7, Reset(code: .timeout, reason: "deadline"))
        XCTAssertEqual(try ServiceFrame.decode(from: try reset.encode()), reset)

        // Unknown future ResetCode falls back to .unspecified while preserving reason.
        var futureResetWriter = Proto3Writer()
        try futureResetWriter.writeInt32Field(1, value: 99)
        try futureResetWriter.writeStringField(2, value: "future reset")
        let decodedFutureReset = try Reset.decode(from: futureResetWriter.data)
        XCTAssertEqual(decodedFutureReset, Reset(code: .unspecified, reason: "future reset"))
    }

    func testChunkingOutOfOrderAndLimits() throws {
        // Multi-chunk split and out-of-order reassembly.
        let payload = Data((0..<(NoiseFramingLimits.maxChunkPayload * 2 + 17)).map { UInt8($0 & 0xFF) })
        let frames = try NoiseTransportFrame.encodeFrames(for: payload, chunkID: 99)
        XCTAssertEqual(frames.count, 3)

        let decoder = NoiseFrameDecoder()
        XCTAssertNil(try decoder.decode(frames[2]))
        XCTAssertNil(try decoder.decode(frames[0]))
        let reassembled = try XCTUnwrap(decoder.decode(frames[1]))
        XCTAssertEqual(reassembled, payload)

        // Exceeding MAX_TOTAL_CHUNKS on encode fails.
        let oversized = Data(count: NoiseFramingLimits.maxChunkPayload * NoiseFramingLimits.maxTotalChunks + 1)
        XCTAssertThrowsError(try NoiseTransportFrame.encodeFrames(for: oversized)) { error in
            if case .payloadTooLarge = error as? NoiseFramingError {
                // Expected.
            } else {
                XCTFail("Unexpected error: \(error)")
            }
        }

        // Exceeding MAX_PENDING_ASSEMBLIES fails and poisons decoder.
        let pendingDecoder = NoiseFrameDecoder()
        for id in Int64(1)...Int64(NoiseFramingLimits.maxPendingAssemblies) {
            let f = try NoiseTransportFrame(chunkID: id, chunkIndex: 0, totalChunks: 2, payload: Data([1])).encode()
            XCTAssertNil(try pendingDecoder.decode(f))
        }
        let overflowPending = try NoiseTransportFrame(
            chunkID: Int64(NoiseFramingLimits.maxPendingAssemblies + 1),
            chunkIndex: 0,
            totalChunks: 2,
            payload: Data([1])
        ).encode()
        XCTAssertThrowsError(try pendingDecoder.decode(overflowPending)) { error in
            XCTAssertEqual(error as? NoiseFramingError, .tooManyPendingAssemblies)
        }
        XCTAssertTrue(pendingDecoder.isPoisoned)

        // Exceeding MAX_ASSEMBLY_BYTES fails and poisons decoder.
        XCTAssertEqual(NoiseFramingLimits.maxAssemblyBytes, 16 * 1024 * 1024)
        let byteLimitDecoder = NoiseFrameDecoder(maxAssemblyBytes: 100)
        let part0 = try NoiseTransportFrame(
            chunkID: 777,
            chunkIndex: 0,
            totalChunks: 2,
            payload: Data(repeating: 0xAB, count: 60)
        ).encode()
        let part1 = try NoiseTransportFrame(
            chunkID: 777,
            chunkIndex: 1,
            totalChunks: 2,
            payload: Data(repeating: 0xCD, count: 60)
        ).encode()
        XCTAssertNil(try byteLimitDecoder.decode(part0))
        XCTAssertThrowsError(try byteLimitDecoder.decode(part1)) { error in
            XCTAssertEqual(error as? NoiseFramingError, .assemblyExceededByteBudget)
        }
        XCTAssertTrue(byteLimitDecoder.isPoisoned)

        // Duplicate chunk index and inconsistent totalChunks poison the decoder.
        let dupDecoder = NoiseFrameDecoder()
        let chunkA = try NoiseTransportFrame(chunkID: 888, chunkIndex: 0, totalChunks: 2, payload: Data([1])).encode()
        XCTAssertNil(try dupDecoder.decode(chunkA))
        XCTAssertThrowsError(try dupDecoder.decode(chunkA)) { error in
            XCTAssertEqual(error as? NoiseFramingError, .duplicateChunkIndex(0))
        }
        XCTAssertTrue(dupDecoder.isPoisoned)

        let badTotalDecoder = NoiseFrameDecoder()
        let badTotal = try NoiseTransportFrame(
            chunkID: 889,
            chunkIndex: 0,
            totalChunks: UInt32(NoiseFramingLimits.maxTotalChunks + 1),
            payload: Data([1])
        ).encode()
        XCTAssertThrowsError(try badTotalDecoder.decode(badTotal)) { error in
            XCTAssertEqual(error as? NoiseFramingError, .invalidTotalChunks(UInt32(NoiseFramingLimits.maxTotalChunks + 1)))
        }
        XCTAssertTrue(badTotalDecoder.isPoisoned)

        // TTL eviction clears stale assemblies after 60s.
        final class FakeClock: @unchecked Sendable {
            var now: TimeInterval = 100
        }
        let clock = FakeClock()
        let ttlDecoder = NoiseFrameDecoder(clock: { clock.now })
        for id in Int64(1)...Int64(NoiseFramingLimits.maxPendingAssemblies) {
            let f = try NoiseTransportFrame(chunkID: id, chunkIndex: 0, totalChunks: 2, payload: Data([1])).encode()
            XCTAssertNil(try ttlDecoder.decode(f))
        }
        clock.now += NoiseFramingLimits.assemblyTTLSeconds + 1
        let single = try NoiseTransportFrame(chunkID: 500, chunkIndex: 0, totalChunks: 1, payload: Data([42])).encode()
        XCTAssertEqual(try ttlDecoder.decode(single), Data([42]))
    }
}
