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

import CoreBluetooth
import Foundation

/// CoreBluetooth GATT peripheral serving the Muse Gadget BLE setup service (`7fdd3d1c-...`).
public final class BLEPeripheral: NSObject, BLESetupTransport, @unchecked Sendable {
    public enum RadioState: String, Equatable, Sendable {
        case unknown
        case resetting
        case unsupported
        case unauthorized
        case poweredOff
        case poweredOn
    }

    public static let advertiseAlternationInterval: TimeInterval = 0.5
    public static let gapServiceUUIDString = "1800"

    private let localName: String
    private let bleQueue: DispatchQueue
    private let logger: GadgetLogger

    private let setupServiceUUID = CBUUID(string: MuseGadgetConstants.bleServiceUUID)
    private let rxCharacteristicUUID = CBUUID(string: MuseGadgetConstants.bleRxCharacteristicUUID)
    private let txCharacteristicUUID = CBUUID(string: MuseGadgetConstants.bleTxCharacteristicUUID)
    private let gapServiceUUID = CBUUID(string: BLEPeripheral.gapServiceUUIDString)

    private let callbackLock = NSLock()
    private var onWriteHandler: (@Sendable (Data) -> Void)?
    private var onDisconnectHandler: (@Sendable () -> Void)?
    private var onStateChangeHandler: (@Sendable (RadioState) -> Void)?

    private let mtuLock = NSLock()
    private var cachedMTU: Int = BLEFraming.defaultATTMtu

    // State accessed exclusively on `bleQueue`.
    private var peripheralManager: CBPeripheralManager?
    private var txCharacteristic: CBMutableCharacteristic?
    private var isRunning = false
    private var serviceAdded = false
    private var activeCentral: CBCentral?
    private var waiting: [CBCentral] = []
    private var pendingPackets: [(epoch: UInt64, data: Data)] = []
    private var sessionEpoch: UInt64 = 1
    private var advertiseTimer: DispatchSourceTimer?
    private var advertiseGAPNext = false
    private var pendingDisconnectWorkItem: DispatchWorkItem?

    public init(
        localName: String,
        queue: DispatchQueue = DispatchQueue(label: "com.meta.musegadget.ble.peripheral"),
        logger: GadgetLogger = DefaultGadgetLogger(),
        onWrite: (@Sendable (Data) -> Void)? = nil,
        onDisconnect: (@Sendable () -> Void)? = nil,
        onStateChange: (@Sendable (RadioState) -> Void)? = nil
    ) {
        self.localName = localName
        self.bleQueue = queue
        self.logger = logger
        self.onWriteHandler = onWrite
        self.onDisconnectHandler = onDisconnect
        self.onStateChangeHandler = onStateChange
        super.init()
    }

    /// Replaces the write, disconnect, and radio state callbacks.
    public func configure(
        onWrite: @escaping @Sendable (Data) -> Void,
        onDisconnect: @escaping @Sendable () -> Void,
        onStateChange: (@Sendable (RadioState) -> Void)? = nil
    ) {
        callbackLock.lock()
        onWriteHandler = onWrite
        onDisconnectHandler = onDisconnect
        if let onStateChange {
            onStateChangeHandler = onStateChange
        }
        callbackLock.unlock()
    }

    /// Starts the CoreBluetooth peripheral manager, publishes GATT services, and advertises.
    public func start() {
        bleQueue.async { [weak self] in
            guard let self else { return }
            self.isRunning = true
            if self.peripheralManager == nil {
                self.peripheralManager = CBPeripheralManager(delegate: self, queue: self.bleQueue)
            } else if let manager = self.peripheralManager, manager.state == .poweredOn {
                self.publishServiceLocked(on: manager)
            }
        }
    }

    /// Stops advertising, removes GATT services, clears queued subscribers, and cancels delayed closes.
    public func stop() {
        bleQueue.async { [weak self] in
            guard let self else { return }
            self.isRunning = false
            self.cancelPendingDisconnectLocked()
            self.stopAlternatingAdvertisingLocked()
            self.sessionEpoch &+= 1
            let hadActive = self.activeCentral != nil
            self.activeCentral = nil
            self.waiting.removeAll(keepingCapacity: false)
            self.pendingPackets.removeAll(keepingCapacity: false)
            self.serviceAdded = false
            self.setCachedMTU(BLEFraming.defaultATTMtu)

            if let manager = self.peripheralManager {
                if manager.state == .poweredOn {
                    manager.stopAdvertising()
                    manager.removeAllServices()
                }
            }
            if hadActive {
                self.emitDisconnect()
            }
        }
    }

    // MARK: - BLESetupTransport

    public func currentMTU() -> Int {
        mtuLock.lock()
        defer { mtuLock.unlock() }
        return cachedMTU
    }

    public func sendPackets(_ packets: [Data]) {
        guard !packets.isEmpty else { return }
        bleQueue.async { [weak self] in
            guard let self else { return }
            guard self.activeCentral != nil else { return }
            let epoch = self.sessionEpoch
            for packet in packets {
                self.pendingPackets.append((epoch: epoch, data: packet))
            }
            self.flushPendingPacketsLocked()
        }
    }

    public func disconnect(after delay: TimeInterval) {
        bleQueue.async { [weak self] in
            guard let self else { return }
            self.cancelPendingDisconnectLocked()
            let scheduledEpoch = self.sessionEpoch
            let workItem = DispatchWorkItem { [weak self] in
                guard let self else { return }
                self.pendingDisconnectWorkItem = nil
                guard self.sessionEpoch == scheduledEpoch, self.activeCentral != nil else {
                    return
                }
                self.dropActiveCentralLocked(resumeAdvertising: self.isRunning)
            }
            self.pendingDisconnectWorkItem = workItem
            if delay <= 0 {
                self.bleQueue.async(execute: workItem)
            } else {
                self.bleQueue.asyncAfter(deadline: .now() + delay, execute: workItem)
            }
        }
    }

    public func cancelPendingDisconnect() {
        bleQueue.async { [weak self] in
            self?.cancelPendingDisconnectLocked()
        }
    }

    // MARK: - Private BLE Queue Operations

    private func setCachedMTU(_ value: Int) {
        mtuLock.lock()
        cachedMTU = max(BLEFraming.defaultATTMtu, value)
        mtuLock.unlock()
    }

    private func publishServiceLocked(on manager: CBPeripheralManager) {
        stopAlternatingAdvertisingLocked()
        manager.stopAdvertising()
        manager.removeAllServices()
        serviceAdded = false

        let rx = CBMutableCharacteristic(
            type: rxCharacteristicUUID,
            properties: [.write, .writeWithoutResponse],
            value: nil,
            permissions: [.writeable]
        )
        let tx = CBMutableCharacteristic(
            type: txCharacteristicUUID,
            properties: [.notify],
            value: nil,
            permissions: [.readable]
        )
        let service = CBMutableService(type: setupServiceUUID, primary: true)
        service.characteristics = [rx, tx]
        txCharacteristic = tx
        manager.add(service)
    }

    private func startAlternatingAdvertisingLocked() {
        guard isRunning,
              serviceAdded,
              activeCentral == nil,
              let manager = peripheralManager,
              manager.state == .poweredOn
        else {
            return
        }
        stopAlternatingAdvertisingLocked()
        advertiseGAPNext = false
        broadcastNextAdvertisementLocked(on: manager)

        let timer = DispatchSource.makeTimerSource(queue: bleQueue)
        timer.schedule(
            deadline: .now() + Self.advertiseAlternationInterval,
            repeating: Self.advertiseAlternationInterval
        )
        timer.setEventHandler { [weak self] in
            guard let self,
                  self.isRunning,
                  self.serviceAdded,
                  self.activeCentral == nil,
                  let manager = self.peripheralManager,
                  manager.state == .poweredOn
            else {
                self?.stopAlternatingAdvertisingLocked()
                return
            }
            self.broadcastNextAdvertisementLocked(on: manager)
        }
        advertiseTimer = timer
        timer.resume()
    }

    private func broadcastNextAdvertisementLocked(on manager: CBPeripheralManager) {
        let advertisedUUID = advertiseGAPNext ? gapServiceUUID : setupServiceUUID
        advertiseGAPNext.toggle()
        manager.stopAdvertising()
        manager.startAdvertising([
            CBAdvertisementDataServiceUUIDsKey: [advertisedUUID],
            CBAdvertisementDataLocalNameKey: localName,
        ])
    }

    private func stopAlternatingAdvertisingLocked() {
        advertiseTimer?.cancel()
        advertiseTimer = nil
    }

    private func cancelPendingDisconnectLocked() {
        pendingDisconnectWorkItem?.cancel()
        pendingDisconnectWorkItem = nil
    }

    private func dropActiveCentralLocked(resumeAdvertising: Bool) {
        cancelPendingDisconnectLocked()
        activeCentral = nil
        sessionEpoch &+= 1
        pendingPackets.removeAll(keepingCapacity: false)
        setCachedMTU(BLEFraming.defaultATTMtu)
        emitDisconnect()

        if !waiting.isEmpty {
            let nextCentral = waiting.removeFirst()
            activateCentralLocked(nextCentral)
        } else if resumeAdvertising {
            startAlternatingAdvertisingLocked()
        }
    }

    private func activateCentralLocked(_ central: CBCentral) {
        activeCentral = central
        sessionEpoch &+= 1
        setCachedMTU(central.maximumUpdateValueLength + 3)
        stopAlternatingAdvertisingLocked()
        if let manager = peripheralManager, manager.state == .poweredOn {
            manager.stopAdvertising()
        }
    }

    private func flushPendingPacketsLocked() {
        guard let manager = peripheralManager,
              manager.state == .poweredOn,
              let tx = txCharacteristic,
              let central = activeCentral
        else {
            return
        }

        while let next = pendingPackets.first {
            if next.epoch != sessionEpoch {
                pendingPackets.removeFirst()
                continue
            }
            let sent = manager.updateValue(next.data, for: tx, onSubscribedCentrals: [central])
            if sent {
                pendingPackets.removeFirst()
            } else {
                return
            }
        }
    }

    private func emitWrite(_ data: Data) {
        callbackLock.lock()
        let handler = onWriteHandler
        callbackLock.unlock()
        handler?(data)
    }

    private func emitDisconnect() {
        callbackLock.lock()
        let handler = onDisconnectHandler
        callbackLock.unlock()
        handler?()
    }

    private func emitStateChange(_ state: RadioState) {
        callbackLock.lock()
        let handler = onStateChangeHandler
        callbackLock.unlock()
        handler?(state)
    }

    private static func mapState(_ state: CBManagerState) -> RadioState {
        switch state {
        case .unknown: return .unknown
        case .resetting: return .resetting
        case .unsupported: return .unsupported
        case .unauthorized: return .unauthorized
        case .poweredOff: return .poweredOff
        case .poweredOn: return .poweredOn
        @unknown default: return .unknown
        }
    }
}

// MARK: - CBPeripheralManagerDelegate

extension BLEPeripheral: CBPeripheralManagerDelegate {
    public func peripheralManagerDidUpdateState(_ peripheral: CBPeripheralManager) {
        let mapped = Self.mapState(peripheral.state)
        logger.info("BLEPeripheral", "Bluetooth peripheral state changed: \(mapped.rawValue)")
        emitStateChange(mapped)

        if peripheral.state == .poweredOn {
            if isRunning {
                publishServiceLocked(on: peripheral)
            }
            return
        }

        // Treat Bluetooth radio off or reset as an unsubscribe of every central.
        cancelPendingDisconnectLocked()
        stopAlternatingAdvertisingLocked()
        serviceAdded = false
        waiting.removeAll(keepingCapacity: false)
        pendingPackets.removeAll(keepingCapacity: false)
        setCachedMTU(BLEFraming.defaultATTMtu)

        if activeCentral != nil {
            activeCentral = nil
            sessionEpoch &+= 1
            emitDisconnect()
        }
    }

    public func peripheralManager(_ peripheral: CBPeripheralManager, didAdd service: CBService, error: Error?) {
        if let error {
            logger.error("BLEPeripheral", "Failed to publish BLE setup service: \(error.localizedDescription)")
            return
        }
        serviceAdded = true
        if isRunning && activeCentral == nil {
            startAlternatingAdvertisingLocked()
        }
    }

    public func peripheralManager(
        _ peripheral: CBPeripheralManager,
        central: CBCentral,
        didSubscribeTo characteristic: CBCharacteristic
    ) {
        guard characteristic.uuid == txCharacteristicUUID else { return }
        if activeCentral == nil {
            logger.info("BLEPeripheral", "BLE central subscribed; MTU \(central.maximumUpdateValueLength + 3).")
            activateCentralLocked(central)
        } else if activeCentral?.identifier != central.identifier {
            if !waiting.contains(where: { $0.identifier == central.identifier }) {
                waiting.append(central)
                logger.info("BLEPeripheral", "Queued waiting BLE central (queue size: \(waiting.count)).")
            }
        }
    }

    public func peripheralManager(
        _ peripheral: CBPeripheralManager,
        central: CBCentral,
        didUnsubscribeFrom characteristic: CBCharacteristic
    ) {
        guard characteristic.uuid == txCharacteristicUUID else { return }
        if activeCentral?.identifier == central.identifier {
            logger.info("BLEPeripheral", "Active BLE central unsubscribed.")
            dropActiveCentralLocked(resumeAdvertising: isRunning)
        } else {
            waiting.removeAll(where: { $0.identifier == central.identifier })
        }
    }

    public func peripheralManager(_ peripheral: CBPeripheralManager, didReceiveWrite requests: [CBATTRequest]) {
        guard let firstRequest = requests.first else { return }

        for request in requests {
            guard request.characteristic.uuid == rxCharacteristicUUID else {
                peripheral.respond(to: firstRequest, withResult: .attributeNotFound)
                return
            }
        }

        if let active = activeCentral, firstRequest.central.identifier != active.identifier {
            peripheral.respond(to: firstRequest, withResult: .unlikelyError)
            return
        }

        if activeCentral != nil {
            setCachedMTU(firstRequest.central.maximumUpdateValueLength + 3)
        }

        for request in requests {
            if let value = request.value, !value.isEmpty {
                emitWrite(value)
            }
        }

        // CoreBluetooth requires a single response for the first request of a batch write.
        peripheral.respond(to: firstRequest, withResult: .success)
    }

    public func peripheralManagerIsReady(toUpdateSubscribers peripheral: CBPeripheralManager) {
        flushPendingPacketsLocked()
    }
}
