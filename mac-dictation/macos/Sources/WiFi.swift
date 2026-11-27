import Dispatch
import Foundation
import Network
import OSLog
import Security

@MainActor
final class WiFiLink {
    private static let service = "_xiaozhi-badge._tcp"

    var onConnection: (Bool) -> Void = { _ in }
    var onFrame: (BadgeFrame) -> Void = { _ in }
    private(set) var connected = false
    private let log = Logger(subsystem: "com.local.xiaozhi.macbridge", category: "wifi")
    private var device: String?
    private var key = Data()
    private var browser: NWBrowser?
    private var connection: NWConnection?
    private var discoveredEndpoint: NWEndpoint?
    private var addressEndpoint: NWEndpoint?
    private var lastEndpoint: NWEndpoint?
    private var reader = FrameReader()
    private var client: UInt32 = 0
    private var ready = false
    private var lastReply: TimeInterval = 0
    private var previousUptime: Int64 = 0
    private var pendingBytes = 0
    private var timer: Task<Void, Never>?

    func pairingKey(for device: String) -> Data? {
        self.device == device ? key : nil
    }

    func rememberAddress(_ address: String, for device: String) {
        guard let ip = IPv4Address(address) else { return }
        let preference = Self.addressPreference(for: device)
        if UserDefaults.standard.string(forKey: preference) != address {
            UserDefaults.standard.set(address, forKey: preference)
        }
        guard self.device == device else { return }
        let endpoint = Self.addressEndpoint(for: ip)
        guard addressEndpoint != endpoint else { return }
        if !connected, connection != nil, lastEndpoint == addressEndpoint { close() }
        addressEndpoint = endpoint
        open()
    }

    func start(device: String, key: Data) {
        guard key.count == 32, self.device != device || self.key != key else { return }
        stop()
        self.device = device
        self.key = key
        if let saved = UserDefaults.standard.string(forKey: Self.addressPreference(for: device)),
           let ip = IPv4Address(saved) {
            addressEndpoint = Self.addressEndpoint(for: ip)
        }
        let browser = NWBrowser(for: .bonjour(type: Self.service, domain: "local."),
                                using: .tcp)
        self.browser = browser
        browser.browseResultsChangedHandler = { [weak self, weak browser] results, _ in
            MainActor.assumeIsolated {
                guard let self, let browser, self.browser === browser else { return }
                let endpoint = results.lazy.map(\.endpoint).first {
                    if case .service(let name, _, _, _) = $0 { return name == device }
                    return false
                }
                if self.discoveredEndpoint != endpoint, let endpoint,
                   !self.connected, self.lastEndpoint != endpoint {
                    self.close()
                }
                self.discoveredEndpoint = endpoint
                self.open()
            }
        }
        browser.start(queue: .main)
        timer = Task { [weak self] in
            while let self, !Task.isCancelled {
                self.tick()
                try? await Task.sleep(for: .seconds(1))
            }
        }
    }

    func stop() {
        timer?.cancel()
        timer = nil
        browser?.cancel()
        browser = nil
        discoveredEndpoint = nil
        addressEndpoint = nil
        lastEndpoint = nil
        close()
        device = nil
        key.removeAll()
    }

    @discardableResult
    func send(_ frame: BadgeFrame) -> Bool {
        guard let connection, ready, let data = frame.encode() else { return false }
        guard pendingBytes + data.count <= 16384 else {
            close()
            return false
        }
        pendingBytes += data.count
        connection.send(content: data, completion: .contentProcessed { [weak self, weak connection] error in
            MainActor.assumeIsolated {
                guard let self, let connection, self.connection === connection else { return }
                self.pendingBytes -= data.count
                if error != nil { self.close() }
            }
        })
        return true
    }

    private func tick() {
        guard connection != nil else {
            open()
            return
        }
        let now = ProcessInfo.processInfo.systemUptime
        if now - lastReply > 3.5 {
            close()
        } else if ready {
            ping()
        }
    }

    private func ping() {
        if let frame = BadgeFrame.control(["type": "ping", "client": UInt64(client)]) {
            send(frame)
        }
    }

    private func open() {
        guard connection == nil else { return }
        let endpoint: NWEndpoint
        if let discoveredEndpoint, discoveredEndpoint != lastEndpoint || addressEndpoint == nil {
            endpoint = discoveredEndpoint
        } else if let addressEndpoint {
            endpoint = addressEndpoint
        } else {
            return
        }
        lastEndpoint = endpoint
        let tls = NWProtocolTLS.Options()
        let tcp = NWProtocolTCP.Options()
        tcp.noDelay = true
        let options = tls.securityProtocolOptions
        sec_protocol_options_set_min_tls_protocol_version(options, .TLSv12)
        sec_protocol_options_set_max_tls_protocol_version(options, .TLSv12)
        let cipher = tls_ciphersuite_t(rawValue: 0x00a8)! // PSK-AES128-GCM-SHA256
        sec_protocol_options_append_tls_ciphersuite(options, cipher)
        let psk = key.withUnsafeBytes { DispatchData(bytes: $0) }
        let identity = Data("xiaozhi-mac".utf8).withUnsafeBytes { DispatchData(bytes: $0) }
        sec_protocol_options_add_pre_shared_key(options, psk as __DispatchData, identity as __DispatchData)

        let connection = NWConnection(to: endpoint, using: NWParameters(tls: tls, tcp: tcp))
        self.connection = connection
        client = UInt32.random(in: 1...UInt32.max)
        lastReply = ProcessInfo.processInfo.systemUptime
        connection.stateUpdateHandler = { [weak self, weak connection] state in
            MainActor.assumeIsolated {
                guard let self, let connection, self.connection === connection else { return }
                switch state {
                case .ready:
                    self.ready = true
                    self.ping()
                    self.receive(connection)
                case .failed(let error):
                    self.log.debug("Wi-Fi 连接失败 · \(error.localizedDescription)")
                    self.close()
                case .cancelled:
                    self.close()
                default:
                    break
                }
            }
        }
        connection.start(queue: .main)
    }

    private func receive(_ connection: NWConnection) {
        connection.receive(minimumIncompleteLength: 1, maximumLength: 4096) {
            [weak self, weak connection] data, _, complete, error in
            MainActor.assumeIsolated {
                guard let self, let connection, self.connection === connection else { return }
                if let data {
                    for frame in self.reader.consume(Array(data)[...]) {
                        self.receiveFrame(frame)
                    }
                }
                if complete || error != nil {
                    self.close()
                } else if self.connection === connection {
                    self.receive(connection)
                }
            }
        }
    }

    private func receiveFrame(_ frame: BadgeFrame) {
        if frame.session == 0, let message = frame.json, message["type"] as? String == "hello" {
            guard message["board"] as? String == BadgeFrame.boardName,
                  message["device"] as? String == device,
                  (message["client"] as? NSNumber)?.uint32Value == client,
                  let uptime = (message["uptime_ms"] as? NSNumber)?.int64Value else { return }
            lastReply = ProcessInfo.processInfo.systemUptime
            if connected && uptime < previousUptime {
                connected = false
                onConnection(false)
            }
            previousUptime = uptime
            if !connected {
                connected = true
                let discovery = lastEndpoint == addressEndpoint ? "直连 IP" : "Bonjour"
                log.notice("Wi-Fi 音频连接已建立 · \(discovery, privacy: .public)")
                onConnection(true)
            }
        } else if connected {
            onFrame(frame)
        }
    }

    private func close() {
        connection?.cancel()
        connection = nil
        reader = FrameReader()
        pendingBytes = 0
        ready = false
        previousUptime = 0
        if connected {
            connected = false
            onConnection(false)
        }
    }

    private static func addressPreference(for device: String) -> String {
        "badge.wifiAddress.\(device)"
    }

    private static func addressEndpoint(for address: IPv4Address) -> NWEndpoint {
        .hostPort(host: .ipv4(address), port: 29383)
    }
}
