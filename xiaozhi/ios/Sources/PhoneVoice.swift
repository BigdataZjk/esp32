import AVFoundation
import Foundation

@MainActor
final class PhoneVoice {
    enum Speed: String, CaseIterable {
        case relaxed = "舒缓"
        case natural = "自然"
        case brisk = "快速"

        var rate: Float {
            switch self {
            case .relaxed: AVSpeechUtteranceDefaultSpeechRate
            case .natural: AVSpeechUtteranceDefaultSpeechRate + 0.06
            case .brisk: AVSpeechUtteranceDefaultSpeechRate + 0.10
            }
        }
    }

    private let synthesizer = AVSpeechSynthesizer()
    private let previewSynthesizer = AVSpeechSynthesizer()

    init() {
#if os(iOS)
        synthesizer.usesApplicationAudioSession = false
        previewSynthesizer.usesApplicationAudioSession = false
#endif
    }

    static func availableVoices() -> [AVSpeechSynthesisVoice] {
        AVSpeechSynthesisVoice.speechVoices()
            .filter { $0.language.hasPrefix("zh-") }
            .sorted { $0.name.localizedStandardCompare($1.name) == .orderedAscending }
    }

    static func resolve(_ identifier: String) -> AVSpeechSynthesisVoice? {
        identifier.isEmpty ? AVSpeechSynthesisVoice(language: "zh-CN") :
            AVSpeechSynthesisVoice(identifier: identifier)
    }

    func preview(voice: AVSpeechSynthesisVoice, speed: Speed) {
        stopPreview()
        previewSynthesizer.speak(Self.utterance("你好，我是小智。", voice: voice, speed: speed))
    }

    func stopPreview() {
        if previewSynthesizer.isSpeaking { previewSynthesizer.stopSpeaking(at: .immediate) }
    }

    func packets(for reply: String, voice: AVSpeechSynthesisVoice,
                 speed: Speed) throws -> AsyncThrowingStream<Data, Error> {
        let text = Self.speechText(reply)
        guard !text.isEmpty else { throw VoiceError.synthesis }
        let (stream, continuation) = AsyncThrowingStream.makeStream(
            of: Data.self, throwing: Error.self, bufferingPolicy: .bufferingOldest(1500)
        )
        let output = try Output(continuation)
        let utterance = Self.utterance(text, voice: voice, speed: speed)
        synthesizer.write(utterance, toBufferCallback: { buffer in output.append(buffer) })
        return stream
    }

    func stop() {
        synthesizer.stopSpeaking(at: .immediate)
    }

    private static func utterance(_ text: String, voice: AVSpeechSynthesisVoice, speed: Speed) -> AVSpeechUtterance {
        let utterance = AVSpeechUtterance(string: text)
        utterance.voice = voice
        utterance.rate = speed.rate
        return utterance
    }

    nonisolated static func speechText(_ reply: String) -> String {
        let withoutListMarkers = reply.replacing(
            #/(?m)^[ \t]{0,3}(?:#{1,6}|[-+*•>]|[0-9]{1,2}[.)、])[ \t]+/#, with: ""
        )
        let inline = try? AttributedString(markdown: withoutListMarkers,
                                            options: .init(interpretedSyntax: .inlineOnlyPreservingWhitespace))
        let plain = inline.map { String($0.characters) } ?? withoutListMarkers
        let chinese = plain.contains(#/\p{Han}/#)
        let pauses = "。！？!?.,，、:：;；…"
        let closers = "”’」』）》）\"'"
        var spoken = ""
        for line in plain.split(whereSeparator: \.isNewline) {
            let phrase = line.trimmingCharacters(in: .whitespaces)
            guard !phrase.isEmpty else { continue }
            if let last = spoken.last(where: { !closers.contains($0) }) {
                if !pauses.contains(last) {
                    spoken += chinese ? "。" : ". "
                } else if !chinese || (last.isASCII && phrase.first?.isASCII == true) {
                    spoken += " "
                }
            }
            spoken += phrase
        }
        return spoken
    }

    private final class Output: @unchecked Sendable {
        private static let startupSilence = [Float](repeating: 0, count: 1440)
        private let continuation: AsyncThrowingStream<Data, Error>.Continuation
        private let encoder: ReplyOpusEncoder
        private let lock = NSLock()
        private let format = AVAudioFormat(commonFormat: .pcmFormatFloat32, sampleRate: 24_000,
                                           channels: 1, interleaved: false)!
        private var converter: AVAudioConverter?
        private var started = false
        private var ended = false

        init(_ continuation: AsyncThrowingStream<Data, Error>.Continuation) throws {
            self.continuation = continuation
            encoder = try ReplyOpusEncoder(output: continuation, maxPacketBytes: 160)
        }

        func append(_ audio: AVAudioBuffer) {
            lock.lock()
            defer { lock.unlock() }
            guard !ended else { return }
            do {
                guard let buffer = audio as? AVAudioPCMBuffer else { throw VoiceError.synthesis }
                if buffer.frameLength == 0 {
                    guard started else { throw VoiceError.synthesis }
                    if let converter { try convert(nil, using: converter) }
                    try encoder.finish()
                    ended = true
                    continuation.finish()
                    return
                }
                if !started {
                    // Give the badge's speaker one quiet frame to power up before the first word.
                    try Self.startupSilence.withUnsafeBufferPointer { try encoder.append($0) }
                    started = true
                }
                if buffer.format == format, let samples = buffer.floatChannelData?[0] {
                    try encoder.append(UnsafeBufferPointer(start: samples, count: Int(buffer.frameLength)))
                    return
                }
                if converter?.inputFormat != buffer.format {
                    converter = AVAudioConverter(from: buffer.format, to: format)
                }
                guard let converter else { throw VoiceError.synthesis }
                try convert(buffer, using: converter)
            } catch {
                ended = true
                continuation.finish(throwing: error)
            }
        }

        private func convert(_ input: AVAudioPCMBuffer?, using converter: AVAudioConverter) throws {
            let rate = format.sampleRate / converter.inputFormat.sampleRate
            let capacity = AVAudioFrameCount(ceil(Double(input?.frameLength ?? 0) * rate) + 256)
            guard let output = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: capacity) else {
                throw VoiceError.synthesis
            }
            let source = ConverterInput(input)
            var error: NSError?
            let result = converter.convert(to: output, error: &error) { _, status in source.read(status) }
            guard result != .error, let samples = output.floatChannelData?[0] else {
                throw VoiceError.synthesis
            }
            try encoder.append(UnsafeBufferPointer(start: samples, count: Int(output.frameLength)))
        }
    }

    private final class ConverterInput: @unchecked Sendable {
        private let buffer: AVAudioPCMBuffer?
        private var supplied = false

        init(_ buffer: AVAudioPCMBuffer?) { self.buffer = buffer }

        func read(_ status: UnsafeMutablePointer<AVAudioConverterInputStatus>) -> AVAudioBuffer? {
            guard let buffer else {
                status.pointee = .endOfStream
                return nil
            }
            if supplied {
                status.pointee = .noDataNow
                return nil
            }
            supplied = true
            status.pointee = .haveData
            return buffer
        }
    }
}
