// Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
// Hardware preflight: get_device_info, burst a real P-256 setup hello,
// validate pairing_ready, and disconnect. Never arms/confirms pairing,
// reads credentials, provisions, contacts an account API, or prints IDs/keys.
import Foundation
import CoreBluetooth
import CryptoKit
import Darwin

final class Preflight: NSObject, CBCentralManagerDelegate, CBPeripheralDelegate {
    let service = CBUUID(string: "7fdd3d1c-38ea-46cf-8b46-314ecf5f240c")
    let rxID = CBUUID(string: "4d593029-28a2-4a6e-a1f0-3c2d5e8f9b01")
    let txID = CBUUID(string: "d75dc4ca-7b2b-4e9c-8f0a-1d2e3f4a5b6c")
    var central: CBCentralManager!
    var peer: CBPeripheral?
    var rx: CBCharacteristic?
    var tx: CBCharacteristic?
    var chunks: [Data] = []
    var assembled = Data()
    var expected = 0, next = 0
    var privateKey = P256.KeyAgreement.PrivateKey()
    var mobileNonce = Data((0..<16).map { _ in UInt8.random(in: 0...255) })
    var report: [String: Any] = ["connected": false, "device_info": false,
        "pairing_ready": false, "transcript_verified": false,
        "session_id_verified": false, "confirmation_sent": false,
        "provisioning_sent": false, "credentials_read": false]
    var stage = "startup", finished = false
    var readbackRequested = false

    let callbackQueue = DispatchQueue(label: "giga.preflight.bluetooth")
    func start() {
        report["initial_bluetooth_authorization"] = CBManager.authorization.rawValue
        central = CBCentralManager(delegate: self, queue: callbackQueue,
            options: [CBCentralManagerOptionShowPowerAlertKey: false])
        callbackQueue.asyncAfter(deadline: .now() + 15) { [weak self] in
            guard let s = self, s.stage == "startup" else { return }
            s.report["manager_state"] = s.central.state.rawValue
            s.fail("bluetooth_manager_not_ready")
        }
        callbackQueue.asyncAfter(deadline: .now() + 70) { [weak self] in self?.fail("timeout") }
    }
    func emit(_ ok: Bool) {
        guard !finished else { return }
        finished = true; central.stopScan()
        report["passed"] = ok; report["stage"] = stage
        if let bytes = try? JSONSerialization.data(withJSONObject: report, options: [.sortedKeys]) {
            print(String(decoding: bytes, as: UTF8.self))
        }
        exit(ok ? 0 : 1)
    }
    func fail(_ reason: String) {
        guard !finished else { return }
        report["failure"] = reason
        if let p = peer, p.state != .disconnected { central.cancelPeripheralConnection(p) }
        emit(false)
    }
    func centralManagerDidUpdateState(_ c: CBCentralManager) {
        switch c.state {
        case .poweredOn:
            stage = "scan"
            // Match the GIGA name, not cached service filters: the firmware
            // alternates setup and MG advertisements. Never print other
            // peripherals' names, addresses or identifiers.
            c.scanForPeripherals(withServices: nil,
                options: [CBCentralManagerScanOptionAllowDuplicatesKey: true])
        case .unauthorized: fail("mac_bluetooth_permission")
        case .poweredOff: fail("mac_bluetooth_off")
        case .unsupported: fail("mac_bluetooth_unsupported")
        default: break
        }
    }
    func centralManager(_ c: CBCentralManager, didDiscover p: CBPeripheral,
                        advertisementData: [String: Any], rssi RSSI: NSNumber) {
        guard peer == nil else { return }
        report["scan_events"] = (report["scan_events"] as? Int ?? 0) + 1
        let name = advertisementData[CBAdvertisementDataLocalNameKey] as? String ?? p.name ?? ""
        guard name.hasPrefix("MuseGadget-GIGA-") else { return }
        let advertised = advertisementData[CBAdvertisementDataServiceUUIDsKey] as? [CBUUID] ?? []
        report["setup_uuid_advertised"] = advertised.contains(service)
        peer = p; p.delegate = self; c.stopScan(); stage = "connect"; c.connect(p, options: nil)
    }
    func centralManager(_ c: CBCentralManager, didConnect p: CBPeripheral) {
        report["connected"] = true; stage = "services"; p.discoverServices([service])
    }
    func centralManager(_ c: CBCentralManager, didFailToConnect p: CBPeripheral, error: Error?) { fail("ble_connect_failed") }
    func centralManager(_ c: CBCentralManager, didDisconnectPeripheral p: CBPeripheral, error: Error?) {
        if stage == "disconnect" { report["disconnected"] = true; emit(true) }
        else { fail("ble_disconnected_before_ready") }
    }
    func peripheral(_ p: CBPeripheral, didDiscoverServices error: Error?) {
        guard error == nil, let s = p.services?.first(where: { $0.uuid == service }) else { fail("setup_service_missing"); return }
        stage = "characteristics"; p.discoverCharacteristics([rxID, txID], for: s)
    }
    func peripheral(_ p: CBPeripheral, didDiscoverCharacteristicsFor s: CBService, error: Error?) {
        guard error == nil else { fail("characteristic_discovery_failed"); return }
        rx = s.characteristics?.first(where: { $0.uuid == rxID })
        tx = s.characteristics?.first(where: { $0.uuid == txID })
        guard rx != nil, let t = tx else { fail("setup_characteristic_missing"); return }
        stage = "subscribe"; p.setNotifyValue(true, for: t)
    }
    func peripheral(_ p: CBPeripheral, didUpdateNotificationStateFor t: CBCharacteristic, error: Error?) {
        guard error == nil, t.isNotifying, let r = rx else { fail("notification_subscribe_failed"); return }
        stage = "device_info"
        p.writeValue(Data("{\"action\":\"get_device_info\"}".utf8), for: r, type: .withResponse)
        callbackQueue.asyncAfter(deadline: .now() + 5) { [weak self] in
            guard let s = self, s.stage == "device_info", let target = s.tx else { return }
            s.readbackRequested = true; s.report["readback_requested"] = true
            p.readValue(for: target) // diagnostic only: never use this to hide a lost notification
        }
        callbackQueue.asyncAfter(deadline: .now() + 12) { [weak self] in
            guard let s = self, s.stage == "device_info" else { return }
            s.fail("device_info_notifications_incomplete")
        }
    }
    func peripheral(_ p: CBPeripheral, didWriteValueFor c: CBCharacteristic, error: Error?) {
        if error != nil { fail("setup_write_failed") }
    }
    func peripheralIsReady(toSendWriteWithoutResponse p: CBPeripheral) { flushHello(p) }
    func flushHello(_ p: CBPeripheral) {
        guard let r = rx else { fail("rx_missing"); return }
        while !chunks.isEmpty && p.canSendWriteWithoutResponse {
            p.writeValue(chunks.removeFirst(), for: r, type: .withoutResponse)
            report["hello_writes_submitted"] = (report["hello_writes_submitted"] as? Int ?? 0) + 1
        }
        report["hello_chunks_queued"] = chunks.count
        report["can_send_without_response"] = p.canSendWriteWithoutResponse
    }
    func peripheral(_ p: CBPeripheral, didUpdateValueFor t: CBCharacteristic, error: Error?) {
        guard error == nil, let d = t.value, !d.isEmpty else { fail("notify_read_failed"); return }
        var frame: [String: Int] = ["bytes": d.count]
        if d.count >= 3 && d[0] == 0xfe { frame["index"] = Int(d[1]); frame["total"] = Int(d[2]) }
        if readbackRequested {
            readbackRequested = false; report["readback_frame"] = frame
            return
        }
        var observed = report["notification_frames"] as? [[String: Int]] ?? []
        observed.append(frame); report["notification_frames"] = Array(observed.suffix(20))
        var message: Data?
        if d.count >= 3 && d[0] == 0xfe {
            let i = Int(d[1]), total = Int(d[2])
            guard total > 0 else { fail("invalid_chunk_count"); return }
            if i == 0 { assembled.removeAll(keepingCapacity: true); expected = total; next = 0 }
            guard i == next && total == expected else { fail("notification_chunk_order"); return }
            assembled.append(d.dropFirst(3)); next += 1
            guard assembled.count <= 3600 else { fail("notification_bounds"); return }
            if next == expected { message = assembled; assembled = Data(); next = 0; expected = 0 }
        } else { message = d }
        guard let body = message else { return }
        guard let obj = (try? JSONSerialization.jsonObject(with: body)) as? [String: Any], let type = obj["type"] as? String else {
            fail("unexpected_setup_status"); return
        }
        if stage == "device_info" {
            guard type == "device_info", obj["pairing_protocol"] as? Int == 5,
                  obj["pairing_policy"] as? String == "confirm_press" else { fail("device_info_contract"); return }
            report["device_info"] = true
            let pub = b64(privateKey.publicKey.x963Representation)
            let hello: [String: Any] = ["action": "pairing_client_hello", "version": 5,
                "pairing_auth": "none", "pairing_policy": "confirm_press",
                "mobile_pub": pub, "mobile_nonce": b64(mobileNonce)]
            guard let bytes = try? JSONSerialization.data(withJSONObject: hello, options: [.sortedKeys]) else { fail("hello_encode"); return }
            let maxWrite = p.maximumWriteValueLength(for: .withoutResponse)
            let payloadSize = min(182, maxWrite) - 3
            guard payloadSize > 0 else { fail("write_mtu_too_small"); return }
            let count = (bytes.count + payloadSize - 1) / payloadSize
            guard count <= 255 else { fail("hello_chunk_bounds"); return }
            chunks = (0..<count).map { i in
                Data([0xfe, UInt8(i), UInt8(count)]) + bytes.subdata(in: (i * payloadSize)..<min(bytes.count, (i+1) * payloadSize))
            }
            report["hello_chunks"] = count; report["hello_bytes"] = bytes.count
            report["write_limit"] = min(182, maxWrite)
            stage = "hello"; flushHello(p)
        } else if stage == "hello" {
            guard type == "pairing_ready", obj["version"] as? Int == 5 else { fail("pairing_ready_contract"); return }
            guard verify(obj) else { fail("pairing_crypto_validation"); return }
            report["pairing_ready"] = true; report["transcript_verified"] = true; report["session_id_verified"] = true
            stage = "disconnect"; central.cancelPeripheralConnection(p)
        }
    }
    func b64(_ d: Data) -> String { d.base64EncodedString().replacingOccurrences(of: "+", with: "-").replacingOccurrences(of: "/", with: "_").replacingOccurrences(of: "=", with: "") }
    func unb64(_ s: String) -> Data? {
        let t = s.replacingOccurrences(of: "-", with: "+").replacingOccurrences(of: "_", with: "/")
        return Data(base64Encoded: t + String(repeating: "=", count: (4-t.count%4)%4))
    }
    func verify(_ o: [String: Any]) -> Bool {
        let keys = ["device_id", "node_id", "mac", "firmware_version", "device_pub", "device_nonce", "transcript_hash", "session_id"]
        var v: [String: String] = [:]
        for k in keys { guard let s = o[k] as? String, s.count <= 512 else { return false }; v[k] = s }
        guard o["pairing_auth"] as? String == "none", o["pairing_policy"] as? String == "confirm_press" else { return false }
        let transcript = ["hatch-link-pairing-v5", "version=5", "initiator_role=mobile", "responder_role=link",
            "device_id=\(v["device_id"]!)", "node_id=\(v["node_id"]!)", "mac=\(v["mac"]!)", "model=hatch_link",
            "firmware_version=\(v["firmware_version"]!)", "selected_cipher_suite=p256-hkdf-sha256-aes-gcm-v1",
            "pairing_auth=none", "pairing_auth_epoch=0", "pairing_policy=confirm_press", "confirm_timeout_seconds=60",
            "mobile_pub=\(b64(privateKey.publicKey.x963Representation))", "device_pub=\(v["device_pub"]!)",
            "mobile_nonce=\(b64(mobileNonce))", "device_nonce=\(v["device_nonce"]!)"].joined(separator: "\n")
        let th = Data(SHA256.hash(data: Data(transcript.utf8)))
        guard b64(th) == v["transcript_hash"], let point = unb64(v["device_pub"]!),
              let pub = try? P256.KeyAgreement.PublicKey(x963Representation: point),
              let secret = try? privateKey.sharedSecretFromKeyAgreement(with: pub) else { return false }
        let ecdh = secret.withUnsafeBytes { Data($0) }
        let sid = Data(SHA256.hash(data: Data("hatch-link session id v1".utf8) + th + ecdh)).prefix(16)
        return b64(Data(sid)) == v["session_id"]
    }
}
let test = Preflight()
test.start()
dispatchMain()
