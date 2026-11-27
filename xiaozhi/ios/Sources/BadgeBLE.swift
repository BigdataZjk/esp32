@preconcurrency import CoreBluetooth
import Foundation
import Observation

@Observable
@MainActor
final class BadgeBLE: NSObject, @preconcurrency CBCentralManagerDelegate,
                      @preconcurrency CBPeripheralDelegate {
    struct NearbyBadge: Identifiable {
        let id: UUID
        let name: String
    }

    private static let service = CBUUID(string: "2F6E3800-3A19-47A1-9ACB-2DF31720175C")
    private static let write = CBUUID(string: "2F6E3801-3A19-47A1-9ACB-2DF31720175C")
    private static let notify = CBUUID(string: "2F6E3802-3A19-47A1-9ACB-2DF31720175C")
    private static let pairedPreference = "badge.phone.peripheral"
    private static let clientPreference = "badge.phone.client"
    private static let restoreIdentifier = "com.local.xiaozhi.iphone.badge"

    private(set) var nearby = [NearbyBadge]()
    private(set) var connected = false
    private(set) var connecting = false
    private(set) var status = "等待蓝牙"
    private(set) var device: String?
    private(set) var battery: Int?
    private(set) var screenOn = false
    private(set) var supportsBackgroundVoice = false
    var onConnection: (Bool) -> Void = { _ in }
    var onHeartbeat: () -> Void = {}
    var onScreenChange: (Bool) -> Void = { _ in }
    var onFrame: (BadgeFrame) -> Void = { _ in }

    private var manager: CBCentralManager?
    private var discovered = [UUID: CBPeripheral]()
    private var peripheral: CBPeripheral?
    private var writer: CBCharacteristic?
    private var pending = Data()
    private var writing = false
    private var reader = FrameReader()
    private let client: UInt32 = {
        let existing = UserDefaults.standard.object(forKey: clientPreference) as? NSNumber
        if let id = existing?.uint32Value, id != 0 { return id }
        let id = UInt32.random(in: 1...UInt32.max)
        UserDefaults.standard.set(NSNumber(value: id), forKey: clientPreference)
        return id
    }()
    private var lastHello: TimeInterval = 0
    private var previousUptime: Int64 = 0
    private var restoringConnection = false
    private var restoredFrames = [BadgeFrame]()
    private var foreground = false
    private var retry: Task<Void, Never>?
    private var heartbeat: Task<Void, Never>?
    private var timeout: Task<Void, Never>?
    private var preferredDevice = UserDefaults.standard.string(forKey: pairedPreference).flatMap(UUID.init)

    var hasPairedBadge: Bool { preferredDevice != nil }

    func start() {
        guard manager == nil, foreground || hasPairedBadge else { return }
        manager = CBCentralManager(delegate: self, queue: .main, options: [
            CBCentralManagerOptionRestoreIdentifierKey: Self.restoreIdentifier
        ])
    }

    func setForeground(_ enabled: Bool) {
        guard enabled != foreground else { return }
        foreground = enabled
        if enabled {
            start()
            reconnectOrScan()
            if connected { ping() }
        } else if !hasPairedBadge && peripheral == nil {
            manager?.stopScan()
        }
        updateHeartbeat()
    }

    func connect(_ badge: NearbyBadge) {
        guard let manager, manager.state == .poweredOn, let target = discovered[badge.id],
              peripheral == nil, foreground else { return }
        attach(target)
        setTimeout(.seconds(12), message: "蓝牙连接超时")
        manager.connect(target)
    }

    private func attach(_ target: CBPeripheral) {
        retry?.cancel()
        manager?.stopScan()
        reader = FrameReader()
        peripheral = target
        connecting = true
        status = hasPairedBadge ? "等待已配对的板子" : "正在连接 \(target.name ?? "小智板子")"
        target.delegate = self
    }

    func scanAgain() {
        preferredDevice = nil
        UserDefaults.standard.removeObject(forKey: Self.pairedPreference)
        close("正在查找板子")
        scan(clear: true)
    }

    @discardableResult
    func send(_ frame: BadgeFrame) -> Bool {
        guard connected, let data = frame.encode() else { return false }
        return enqueue(data)
    }

    func sendSpeaker(_ packets: ArraySlice<Data>, session: UInt32) -> Bool {
        guard connected else { return false }
        var batch = Data()
        for packet in packets {
            guard let data = BadgeFrame(kind: .speaker, session: session, payload: packet).encode() else {
                return false
            }
            batch.append(data)
        }
        return enqueue(batch)
    }

    func waitForWrites() async throws {
        let clock = ContinuousClock()
        let deadline = clock.now + .seconds(2)
        while connected && (writing || !pending.isEmpty) {
            guard clock.now < deadline else { throw BridgeError.message("板子未确认蓝牙数据") }
            try await clock.sleep(for: .milliseconds(20))
        }
        guard connected else { throw BridgeError.message("板子已断开") }
    }

    private func scan(clear: Bool = false) {
        guard let manager, manager.state == .poweredOn, peripheral == nil,
              foreground || hasPairedBadge else { return }
        if clear {
            manager.stopScan()
            nearby.removeAll()
            discovered.removeAll()
        }
        if !manager.isScanning { manager.scanForPeripherals(withServices: [Self.service]) }
    }

    private func reconnectOrScan() {
        guard let manager, manager.state == .poweredOn, peripheral == nil else { return }
        if let id = preferredDevice,
           let target = manager.retrievePeripherals(withIdentifiers: [id]).first {
            attach(target)
            resumeConnection(target, manager: manager)
        } else {
            status = preferredDevice == nil ? "正在查找板子" : "等待已配对的板子"
            scan()
        }
    }

    private func resumeConnection(_ target: CBPeripheral, manager: CBCentralManager) {
        switch target.state {
        case .disconnected:
            manager.connect(target)
        case .connected:
            discoverServices(target)
        case .connecting, .disconnecting:
            break
        @unknown default:
            break
        }
    }

    private func discoverServices(_ target: CBPeripheral) {
        guard !connected, writer == nil else { return }
        setTimeout(.seconds(12), message: "板子的蓝牙服务连接超时")
        target.discoverServices([Self.service])
    }

    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        switch central.state {
        case .poweredOn:
            if let peripheral {
                resumeConnection(peripheral, manager: central)
            } else {
                reconnectOrScan()
            }
        case .unauthorized:
            close("请在 iPhone 设置中允许小智使用蓝牙")
        case .poweredOff, .unsupported:
            close("请打开 iPhone 蓝牙")
        case .resetting:
            close("正在恢复 iPhone 蓝牙")
        default:
            break
        }
    }

    func centralManager(_ central: CBCentralManager, willRestoreState state: [String: Any]) {
        guard let id = preferredDevice,
              let targets = state[CBCentralManagerRestoredStatePeripheralsKey] as? [CBPeripheral],
              let target = targets.first(where: { $0.identifier == id }) else { return }
        restoringConnection = target.state == .connected
        attach(target)
    }

    func centralManager(_ central: CBCentralManager, didDiscover peripheral: CBPeripheral,
                        advertisementData: [String: Any], rssi RSSI: NSNumber) {
        let name = advertisementData[CBAdvertisementDataLocalNameKey] as? String ?? peripheral.name ?? "小智板子"
        let badge = NearbyBadge(id: peripheral.identifier, name: name)
        discovered[badge.id] = peripheral
        if let index = nearby.firstIndex(where: { $0.id == badge.id }) { nearby[index] = badge }
        else { nearby.append(badge) }
        if preferredDevice == badge.id, self.peripheral == nil {
            attach(peripheral)
            resumeConnection(peripheral, manager: central)
        }
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        guard self.peripheral === peripheral else { return }
        discoverServices(peripheral)
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral,
                        error: (any Error)?) {
        if self.peripheral === peripheral { close("蓝牙连接失败", rescan: true) }
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral,
                        error: (any Error)?) {
        guard self.peripheral === peripheral else { return }
        close("板子蓝牙已断开")
        reconnectOrScan()
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: (any Error)?) {
        guard self.peripheral === peripheral else { return }
        guard error == nil, let service = peripheral.services?.first(where: { $0.uuid == Self.service }) else {
            close("板子未提供 iPhone 小智服务", rescan: true)
            return
        }
        peripheral.discoverCharacteristics([Self.write, Self.notify], for: service)
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService,
                    error: (any Error)?) {
        guard self.peripheral === peripheral else { return }
        guard error == nil, let writer = service.characteristics?.first(where: { $0.uuid == Self.write }),
              let notifications = service.characteristics?.first(where: { $0.uuid == Self.notify }) else {
            close("板子的蓝牙语音服务不可用", rescan: true)
            return
        }
        self.writer = writer
        if notifications.isNotifying {
            self.peripheral(peripheral, didUpdateNotificationStateFor: notifications, error: nil)
        } else {
            peripheral.setNotifyValue(true, for: notifications)
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateNotificationStateFor characteristic: CBCharacteristic,
                    error: (any Error)?) {
        guard self.peripheral === peripheral, characteristic.uuid == Self.notify else { return }
        guard error == nil, characteristic.isNotifying else {
            close("无法接收板子的蓝牙数据", rescan: true)
            return
        }
        status = hasPairedBadge ? "正在确认板子的蓝牙连接" : "请在板子上点「配对 iPhone」并输入配对码"
        setTimeout(hasPairedBadge ? .seconds(12) : .seconds(75),
                   message: "连接超时，请检查板子蓝牙或重新配对")
        ping()
    }

    func peripheral(_ peripheral: CBPeripheral, didWriteValueFor characteristic: CBCharacteristic,
                    error: (any Error)?) {
        guard self.peripheral === peripheral, characteristic.uuid == Self.write, writing else { return }
        writing = false
        guard error == nil else {
            close(connected ? "蓝牙传输中断" : "请在板子的蓝牙设置中配对 iPhone", rescan: true)
            return
        }
        writeNext()
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic,
                    error: (any Error)?) {
        guard self.peripheral === peripheral, characteristic.uuid == Self.notify else { return }
        guard error == nil, let data = characteristic.value else {
            close("蓝牙接收中断", rescan: true)
            return
        }
        for frame in reader.consume(Array(data)[...]) {
            if frame.session == 0, let message = frame.json, message["type"] as? String == "hello" {
                guard message["board"] as? String == BadgeFrame.boardName,
                      (message["client"] as? NSNumber)?.uint32Value == client,
                      let name = message["device"] as? String,
                      let uptime = (message["uptime_ms"] as? NSNumber)?.int64Value else { continue }
                if previousUptime > uptime {
                    close("板子已重启", rescan: true)
                    return
                }
                previousUptime = uptime
                lastHello = ProcessInfo.processInfo.systemUptime
                device = name
                battery = (message["battery_percent"] as? Int).flatMap { (0...100).contains($0) ? $0 : nil }
                supportsBackgroundVoice = message["background_voice"] as? Bool == true
                let previousScreen = screenOn
                screenOn = message["screen_on"] as? Bool ?? true
                if !connected {
                    connected = true
                    connecting = false
                    timeout?.cancel()
                    preferredDevice = peripheral.identifier
                    UserDefaults.standard.set(peripheral.identifier.uuidString, forKey: Self.pairedPreference)
                    status = "蓝牙已连接"
                    onConnection(true)
                    updateHeartbeat()
                    restoringConnection = false
                    let buffered = restoredFrames
                    restoredFrames.removeAll()
                    for restored in buffered where connected { onFrame(restored) }
                } else {
                    onHeartbeat()
                    if previousScreen != screenOn { onScreenChange(screenOn) }
                }
            } else if connected {
                if frame.session == 0, let message = frame.json, message["type"] as? String == "screen",
                   let on = message["on"] as? Bool {
                    if screenOn != on {
                        screenOn = on
                        onScreenChange(on)
                    }
                } else {
                    onFrame(frame)
                }
            } else if restoringConnection, frame.session != 0, restoredFrames.count < 96 {
                restoredFrames.append(frame)
            }
        }
    }

    private func updateHeartbeat() {
        heartbeat?.cancel()
        heartbeat = nil
        guard foreground, connected, !supportsBackgroundVoice else { return }
        heartbeat = Task { [weak self] in
            while !Task.isCancelled {
                try? await Task.sleep(for: .seconds(1))
                guard let self, self.connected, !Task.isCancelled else { return }
                if ProcessInfo.processInfo.systemUptime - self.lastHello > 4 {
                    self.close("板子连接超时", rescan: true)
                    return
                }
                self.ping()
            }
        }
    }

    private func ping() {
        if let data = BadgeFrame.control(["type": "ping", "client": UInt64(client)])?.encode() {
            _ = enqueue(data)
        }
    }

    private func enqueue(_ data: Data) -> Bool {
        guard pending.count + data.count <= 8192 else {
            close("蓝牙传输拥塞", rescan: true)
            return false
        }
        pending.append(data)
        writeNext()
        return true
    }

    private func writeNext() {
        guard !writing, !pending.isEmpty, let peripheral, let writer else { return }
        let limit = min(244, peripheral.maximumWriteValueLength(for: .withoutResponse))
        guard limit > 0 else { return }
        let data = Data(pending.prefix(limit))
        pending.removeFirst(data.count)
        writing = true
        peripheral.writeValue(data, for: writer, type: .withResponse)
    }

    private func setTimeout(_ duration: Duration, message: String) {
        timeout?.cancel()
        timeout = Task { [weak self] in
            try? await Task.sleep(for: duration)
            guard !Task.isCancelled else { return }
            self?.close(message, rescan: true)
        }
    }

    private func close(_ message: String, rescan: Bool = false) {
        timeout?.cancel()
        timeout = nil
        heartbeat?.cancel()
        retry?.cancel()
        let online = connected
        connected = false
        connecting = false
        status = message
        device = nil
        battery = nil
        screenOn = false
        supportsBackgroundVoice = false
        writer = nil
        writing = false
        pending.removeAll()
        reader = FrameReader()
        previousUptime = 0
        restoringConnection = false
        restoredFrames.removeAll()
        let previous = peripheral
        peripheral = nil
        if let previous, previous.state != .disconnected, manager?.state == .poweredOn {
            manager?.cancelPeripheralConnection(previous)
        }
        if online { onConnection(false) }
        if rescan, foreground || hasPairedBadge {
            retry = Task { [weak self] in
                try? await Task.sleep(for: .seconds(2))
                guard !Task.isCancelled else { return }
                self?.reconnectOrScan()
            }
        }
    }
}
