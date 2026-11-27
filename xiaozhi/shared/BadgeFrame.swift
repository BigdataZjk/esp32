import Foundation

enum BridgeError: LocalizedError {
    case message(String)

    var errorDescription: String? {
        switch self {
        case .message(let details): details
        }
    }
}

struct BadgeFrame {
    enum Kind: UInt8 {
        case json = 1
        case microphone = 2
        case speaker = 3
    }

    static let boardName = "esp32-s3-touch-amoled-1.75c-deepseek"
    static let magic: [UInt8] = [88, 90, 1]
    static let maxPayload = 2048
    private static let headerLength = 8

    let kind: Kind
    let session: UInt32
    let payload: Data

    var json: [String: Any]? {
        (try? JSONSerialization.jsonObject(with: payload)) as? [String: Any]
    }

    static func control(_ json: [String: Any], session: UInt32 = 0) -> BadgeFrame? {
        guard let data = try? JSONSerialization.data(withJSONObject: json,
                                                     options: [.withoutEscapingSlashes])
        else { return nil }
        return BadgeFrame(kind: .json, session: session, payload: data)
    }

    func encode() -> Data? {
        guard payload.count <= Self.maxPayload else { return nil }
        var bytes = Self.magic + [kind.rawValue]
        bytes += withUnsafeBytes(of: session.littleEndian) { Array($0) }
        bytes += payload

        var output: [UInt8] = [0, 0]
        var codeIndex = 1
        var code: UInt8 = 1
        for byte in bytes {
            if byte != 0 {
                output.append(byte)
                code += 1
            }
            if byte == 0 || code == 255 {
                output[codeIndex] = code
                codeIndex = output.count
                output.append(0)
                code = 1
            }
        }
        output[codeIndex] = code
        output.append(0)
        return Data(output)
    }

    static func decode(_ encoded: [UInt8]) -> BadgeFrame? {
        var output = [UInt8]()
        var index = 0
        while index < encoded.count {
            let code = Int(encoded[index])
            let end = index + code
            guard code > 0, end <= encoded.count else { return nil }
            output.append(contentsOf: encoded[(index + 1)..<end])
            if code < 255 && end < encoded.count {
                output.append(0)
            }
            index = end
        }

        guard output.count >= headerLength, output.count <= maxPayload + headerLength,
              output.starts(with: magic), let kind = Kind(rawValue: output[3])
        else { return nil }

        let session = output.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: 4, as: UInt32.self) }
        return BadgeFrame(kind: kind, session: UInt32(littleEndian: session),
                        payload: Data(output.dropFirst(headerLength)))
    }
}

struct FrameReader {
    private var buffer = [UInt8]()
    private var oversized = false

    mutating func consume(_ bytes: ArraySlice<UInt8>) -> [BadgeFrame] {
        var frames = [BadgeFrame]()
        for byte in bytes {
            if byte == 0 {
                if !oversized, !buffer.isEmpty, let frame = BadgeFrame.decode(buffer) {
                    frames.append(frame)
                }
                buffer.removeAll(keepingCapacity: true)
                oversized = false
            } else if !oversized {
                if buffer.count < BadgeFrame.maxPayload + 20 {
                    buffer.append(byte)
                } else {
                    oversized = true
                }
            }
        }
        return frames
    }
}
