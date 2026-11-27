import COpus
import Foundation

final class ReplyOpusEncoder {
    private let encoder: OpaquePointer
    private let output: AsyncThrowingStream<Data, Error>.Continuation
    private var frame = [Float](repeating: 0, count: 1440)
    private var payload: [UInt8]
    private var filled = 0
    var failed = false

    init(output: AsyncThrowingStream<Data, Error>.Continuation, maxPacketBytes: Int = 1275) throws {
        var error: Int32 = 0
        guard let encoder = opus_encoder_create(24000, 1, OPUS_APPLICATION_VOIP, &error),
              error == OPUS_OK else { throw VoiceError.audio }
        self.encoder = encoder
        self.output = output
        payload = [UInt8](repeating: 0, count: maxPacketBytes)
    }

    deinit { opus_encoder_destroy(encoder) }

    func append(_ samples: UnsafeBufferPointer<Float>) throws {
        guard let source = samples.baseAddress else { return }
        var offset = 0
        while offset < samples.count {
            let count = min(frame.count - filled, samples.count - offset)
            frame.withUnsafeMutableBufferPointer {
                $0.baseAddress!.advanced(by: filled).update(from: source.advanced(by: offset), count: count)
            }
            offset += count
            filled += count
            if filled == frame.count { try emit() }
        }
    }

    func finish() throws {
        if filled > 0 {
            for index in filled..<frame.count { frame[index] = 0 }
            try emit()
        }
    }

    private func emit() throws {
        let count = opus_encode_float(encoder, &frame, Int32(frame.count), &payload, Int32(payload.count))
        guard count > 0 else { throw VoiceError.audio }
        switch output.yield(Data(payload.prefix(Int(count)))) {
        case .enqueued: break
        case .terminated: throw CancellationError()
        case .dropped: throw VoiceError.audio
        @unknown default: throw VoiceError.audio
        }
        filled = 0
    }
}
