// Copyright (c) Meta Platforms, Inc. and affiliates.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// The Bluetooth side of pairing on macOS, built and opened by ble_macos.py:
//
//   musegadget-ble SOCKET NAME
//
// It serves ble_server.py's setup service and moves bytes only; setup and
// pairing stay in Python. One line per message on the Unix socket, bytes in
// base64:
//
//   to Python:   state NAME | advertising | subscribed MTU | write DATA |
//                unsubscribed | error TEXT
//   from Python: notify DATA
//
// It exits when Python closes the socket, which ends the advertisement.

import CoreBluetooth
import Foundation

let setupService = CBUUID(string: "7fdd3d1c-38ea-46cf-8b46-314ecf5f240c")
let states = ["unknown", "resetting", "unsupported", "unauthorized", "poweredOff", "poweredOn"]

final class Peripheral: NSObject, CBPeripheralManagerDelegate {
    let name: String
    let link: FileHandle
    let tx = CBMutableCharacteristic(
        type: CBUUID(string: "d75dc4ca-7b2b-4e9c-8f0a-1d2e3f4a5b6c"),
        properties: [.read, .notify], value: nil, permissions: .readable)
    let service = CBMutableService(type: setupService, primary: true)
    var manager: CBPeripheralManager!
    var central: CBCentral?  // the phone that subscribed to TX: setup has one session
    var waiting: [CBCentral] = []  // phones that subscribed meanwhile, next in line
    var queue: [Data] = []
    var last = Data()  // what a TX read returns, as with BlueZ

    init(name: String, link: FileHandle) {
        self.name = name
        self.link = link
        super.init()
        let rx = CBMutableCharacteristic(
            type: CBUUID(string: "4d593029-28a2-4a6e-a1f0-3c2d5e8f9b01"),
            properties: [.write, .writeWithoutResponse], value: nil, permissions: .writeable)
        service.characteristics = [rx, tx]
        // Creating the manager is what makes macOS ask for Bluetooth the first time.
        manager = CBPeripheralManager(
            delegate: self, queue: .main, options: [CBPeripheralManagerOptionShowPowerAlertKey: true])
    }

    func send(_ line: String) {
        do { try link.write(contentsOf: Data((line + "\n").utf8)) } catch { exit(0) }
    }

    func fail(_ what: String, _ error: Error) -> Never {
        send("error \(what) failed: \(error.localizedDescription)")
        exit(1)
    }

    func peripheralManagerDidUpdateState(_ peripheral: CBPeripheralManager) {
        let state = peripheral.state.rawValue
        send("state \(states.indices.contains(state) ? states[state] : "unknown")")
        if central != nil { send("unsubscribed") }  // the radio went: so did the phone
        central = nil
        waiting.removeAll()
        queue.removeAll()
        if peripheral.state == .poweredOn {
            peripheral.removeAllServices()  // after Bluetooth was off and on again
            peripheral.add(service)
        }
    }

    func peripheralManager(_ peripheral: CBPeripheralManager, didAdd _: CBService, error: Error?) {
        if let error = error { fail("adding the setup service", error) }
        advertise()
    }

    // macOS puts a 128-bit service UUID in the advertisement and the name only in
    // the scan response, which an iPhone was seen never to read. So it takes turns,
    // from one address: the setup service (with the name), then the name in the
    // advertisement itself, with Generic Access (0x1800, which every peripheral
    // serves): the iOS app lists a Muse Gadget name seen with no service as a
    // Bluetooth gadget. The apps put the two together. CoreBluetooth has no
    // manufacturer data for peripherals: the apps read a missing paired flag as 0,
    // as BlueZ advertises it while unpaired.
    var named = true
    var turns: DispatchSourceTimer?

    func advertise() {
        named.toggle()
        manager.stopAdvertising()
        manager.startAdvertising(
            named ? [CBAdvertisementDataLocalNameKey: name, CBAdvertisementDataServiceUUIDsKey: [CBUUID(string: "1800")]]
                : [CBAdvertisementDataLocalNameKey: name, CBAdvertisementDataServiceUUIDsKey: [setupService]])
    }

    func peripheralManagerDidStartAdvertising(_ peripheral: CBPeripheralManager, error: Error?) {
        if let error = error { fail("advertising", error) }
        guard turns == nil else { return }
        send("advertising")
        turns = DispatchSource.makeTimerSource(queue: .main)
        turns?.schedule(deadline: .now() + 0.5, repeating: 0.5)
        turns?.setEventHandler { [self] in if manager.state == .poweredOn { advertise() } }
        turns?.resume()
    }

    func peripheralManager(
        _ peripheral: CBPeripheralManager, central: CBCentral, didSubscribeTo _: CBCharacteristic
    ) {
        guard self.central == nil else { return waiting.append(central) }
        take(central)
    }

    func take(_ central: CBCentral) {
        self.central = central
        send("subscribed \(central.maximumUpdateValueLength + 3)")
    }

    func peripheralManager(
        _ peripheral: CBPeripheralManager, central: CBCentral, didUnsubscribeFrom _: CBCharacteristic
    ) {
        waiting.removeAll { $0.identifier == central.identifier }
        guard central.identifier == self.central?.identifier else { return }
        self.central = nil
        queue.removeAll()
        send("unsubscribed")
        if !waiting.isEmpty { take(waiting.removeFirst()) }  // BlueZ notifies every subscriber
    }

    func peripheralManager(_ peripheral: CBPeripheralManager, didReceiveWrite requests: [CBATTRequest]) {
        // RX is the only writable characteristic. A long write arrives as
        // requests with rising offsets; several writes can arrive together.
        var writes: [Data] = []
        for request in requests {
            let value = request.value ?? Data()
            if let central = central, request.central.identifier != central.identifier {
                return peripheral.respond(to: requests[0], withResult: .writeNotPermitted)
            } else if request.offset == 0 {
                writes.append(value)
            } else if request.offset == writes.last?.count {
                writes[writes.count - 1].append(value)
            } else {
                return peripheral.respond(to: requests[0], withResult: .invalidOffset)
            }
        }
        peripheral.respond(to: requests[0], withResult: .success)
        for value in writes { send("write \(value.base64EncodedString())") }
    }

    func peripheralManager(_ peripheral: CBPeripheralManager, didReceiveRead request: CBATTRequest) {
        guard request.offset <= last.count else {
            return peripheral.respond(to: request, withResult: .invalidOffset)
        }
        request.value = last.subdata(in: request.offset..<last.count)
        peripheral.respond(to: request, withResult: .success)
    }

    func notify(_ value: Data) {
        guard central != nil, queue.count < 256 else {
            last = value  // nobody subscribed (or nobody reading): nothing to send, as with BlueZ
            return
        }
        queue.append(value)
        drain()
    }

    func drain() {
        while let value = queue.first, let central = central,
            manager.updateValue(value, for: tx, onSubscribedCentrals: [central])
        {
            last = value
            queue.removeFirst()
        }
    }

    func peripheralManagerIsReady(toUpdateSubscribers _: CBPeripheralManager) { drain() }
}

// It writes to root's socket alone, never to anything it inherited.
let devNull = open("/dev/null", O_RDWR)
for stdio: Int32 in 0...2 { dup2(devNull, stdio) }
let arguments = CommandLine.arguments
var address = sockaddr_un()
let path = Array(arguments.count == 3 ? arguments[1].utf8 : "".utf8)
guard !path.isEmpty, path.count < MemoryLayout.size(ofValue: address.sun_path) else { exit(2) }  // SOCKET NAME
address.sun_family = sa_family_t(AF_UNIX)
withUnsafeMutableBytes(of: &address.sun_path) { $0.copyBytes(from: path) }
let fd = socket(AF_UNIX, SOCK_STREAM, 0)
let connected = withUnsafePointer(to: &address) {
    $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
        connect(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size))
    }
}
// Only root's musegadget pair drives the helper: it serves no other account's socket.
var peer = xucred()
var peerSize = socklen_t(MemoryLayout<xucred>.size)
guard connected == 0, getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &peer, &peerSize) == 0, peer.cr_uid == 0 else {
    exit(1)
}
// Nothing before root's "go": root first checks that this process is the one that connected.
var byte: UInt8 = 0
while read(fd, &byte, 1) == 1, byte != UInt8(ascii: "\n") {}
guard byte == UInt8(ascii: "\n") else { exit(1) }
signal(SIGPIPE, SIG_IGN)
let link = FileHandle(fileDescriptor: fd, closeOnDealloc: true)
let peripheral = Peripheral(name: arguments[2], link: link)
Task {
    do {
        for try await line in link.bytes.lines where line.hasPrefix("notify ") {
            if let value = Data(base64Encoded: String(line.dropFirst(7))) {
                DispatchQueue.main.async { peripheral.notify(value) }
            }
        }
    } catch {}
    exit(0)
}
dispatchMain()
