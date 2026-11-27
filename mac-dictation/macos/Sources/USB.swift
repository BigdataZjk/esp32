import Darwin
import Foundation
import IOKit

@MainActor
final class USBLink {
    var onConnection: (Bool) -> Void = { _ in }
    var onFrame: (BadgeFrame) -> Void = { _ in }
    var onHello: ([String: Any], Bool) -> Void = { _, _ in }
    private(set) var connected = false
    private var fd: Int32 = -1
    private var client: UInt32 = 1
    private var reader = FrameReader()
    private var pending = Data()
    private var offset = 0
    private var lastReply: TimeInterval = 0
    private var nextPing: TimeInterval = 0
    private var nextProbe: TimeInterval = 0
    private var previousUptime: Int64 = 0
    private var candidateIndex = 0
    private var pumpTask: Task<Void, Never>?

    func start() {
        pumpTask = Task { [weak self] in
            while !Task.isCancelled, let self {
                self.pump()
                try? await Task.sleep(for: .milliseconds(self.fd >= 0 ? 8 : 250))
            }
        }
    }

    func stop() {
        pumpTask?.cancel()
        pumpTask = nil
        close()
    }

    @discardableResult
    func send(_ json: [String: Any], session: UInt32 = 0) -> Bool {
        guard let frame = BadgeFrame.control(json, session: session) else { return false }
        return send(frame)
    }

    @discardableResult
    func send(_ frame: BadgeFrame) -> Bool {
        guard fd >= 0, let data = frame.encode() else { return false }
        if pending.count - offset + data.count > 16384 {
            close()
            return false
        }
        pending.append(data)
        flush()
        return fd >= 0
    }

    private func pump() {
        let now = ProcessInfo.processInfo.systemUptime
        if fd < 0 {
            guard now >= nextProbe else { return }
            nextProbe = now + 0.5
            guard openCandidate() else { return }
            nextPing = 0
            lastReply = now
            client = UInt32.random(in: 1...UInt32.max)
        }
        if now - lastReply > 3.5 {
            close()
            return
        }
        if now >= nextPing {
            nextPing = now + 1
            guard send(["type": "ping", "client": UInt64(client)]) else { return }
        }
        flush()
        guard fd >= 0 else { return }

        var bytes = [UInt8](repeating: 0, count: 4096)
        for _ in 0..<4 {
            let count = Darwin.read(fd, &bytes, bytes.count)
            guard count > 0 else {
                if count == 0 || (errno != EAGAIN && errno != EINTR) { close() }
                return
            }
            let frames = reader.consume(bytes.prefix(count))
            for frame in frames {
                if frame.session == 0, let message = frame.json,
                   message["type"] as? String == "hello" {
                    receiveHello(message, now: now)
                } else if connected {
                    onFrame(frame)
                }
            }
            if fd < 0 { return }
        }
    }

    private func receiveHello(_ message: [String: Any], now: TimeInterval) {
        guard message["board"] as? String == BadgeFrame.boardName,
              (message["client"] as? NSNumber)?.uint32Value == client,
              let uptime = (message["uptime_ms"] as? NSNumber)?.int64Value
        else { return }

        lastReply = now
        if connected && uptime < previousUptime {
            connected = false
            onConnection(false)
        }
        previousUptime = uptime
        let newConnection = !connected
        if newConnection {
            connected = true
            onConnection(true)
        }
        onHello(message, newConnection)
    }

    private func flush() {
        guard fd >= 0, offset < pending.count else { return }
        let remaining = pending.count - offset
        let written = pending.withUnsafeBytes {
            Darwin.write(fd, $0.baseAddress!.advanced(by: offset), remaining)
        }
        if written > 0 {
            offset += written
            if offset == pending.count {
                pending.removeAll(keepingCapacity: true)
                offset = 0
            } else if offset > 8192 {
                pending.removeFirst(offset)
                offset = 0
            }
        } else if written < 0 && errno != EAGAIN && errno != EINTR {
            close()
        }
    }

    private func close() {
        if fd >= 0 { Darwin.close(fd) }
        fd = -1
        reader = FrameReader()
        pending.removeAll(keepingCapacity: true)
        offset = 0
        previousUptime = 0
        if connected {
            connected = false
            onConnection(false)
        }
    }

    private func openCandidate() -> Bool {
        let ports = Self.findEspressifPorts()
        guard !ports.isEmpty else { return false }
        let path = ports[candidateIndex % ports.count]
        candidateIndex = (candidateIndex + 1) % ports.count
        let handle = Darwin.open(path, O_RDWR | O_NOCTTY | O_NONBLOCK)
        guard handle >= 0 else { return false }
        var mode = termios()
        guard tcgetattr(handle, &mode) == 0 else {
            Darwin.close(handle)
            return false
        }
        cfmakeraw(&mode)
        cfsetspeed(&mode, speed_t(B115200))
        mode.c_cflag |= tcflag_t(CLOCAL | CREAD)
        mode.c_cflag &= ~tcflag_t(HUPCL)
        withUnsafeMutableBytes(of: &mode.c_cc) { bytes in
            bytes[Int(VMIN)] = 1
            bytes[Int(VTIME)] = 0
        }
        guard tcsetattr(handle, TCSANOW, &mode) == 0 else {
            Darwin.close(handle)
            return false
        }
        tcflush(handle, TCIOFLUSH)
        fd = handle
        return true
    }

    static func findEspressifPorts() -> [String] {
        var iterator: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOSerialBSDClient"),
                                           &iterator) == KERN_SUCCESS else { return [] }
        defer { IOObjectRelease(iterator) }

        let searchOptions = IOOptionBits(kIORegistryIterateRecursively | kIORegistryIterateParents)
        var ports = [String]()
        while case let service = IOIteratorNext(iterator), service != 0 {
            defer { IOObjectRelease(service) }
            let vendor = IORegistryEntrySearchCFProperty(service, kIOServicePlane, "idVendor" as CFString,
                                                        kCFAllocatorDefault, searchOptions) as? NSNumber
            let product = IORegistryEntrySearchCFProperty(service, kIOServicePlane, "idProduct" as CFString,
                                                         kCFAllocatorDefault, searchOptions) as? NSNumber
            guard vendor?.intValue == 0x303a, product?.intValue == 0x1001,
                  let path = IORegistryEntryCreateCFProperty(service, "IOCalloutDevice" as CFString,
                                                            kCFAllocatorDefault, 0)?
                  .takeRetainedValue() as? String else { continue }
            ports.append(path)
        }
        return ports.sorted()
    }
}
