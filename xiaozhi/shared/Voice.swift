import AVFoundation
import COpus
import Foundation
import Speech

enum VoiceError: LocalizedError {
    case audio, speechUnavailable, synthesis

    var errorDescription: String? {
        switch self {
        case .audio: "音频处理失败"
        case .speechUnavailable: "中文语音模型未就绪"
        case .synthesis: "中文语音合成失败"
        }
    }
}

final class OpusMicrophone {
    private let decoder: OpaquePointer

    init() throws {
        var error: Int32 = 0
        guard let decoder = opus_decoder_create(16000, 1, &error), error == OPUS_OK
        else { throw VoiceError.audio }
        self.decoder = decoder
    }

    deinit { opus_decoder_destroy(decoder) }

    func decode(_ data: Data) throws -> [Int16] {
        guard !data.isEmpty, data.count <= 1275 else { throw VoiceError.audio }
        var samples = [Int16](repeating: 0, count: 960)
        let count = data.withUnsafeBytes { bytes in
            opus_decode(decoder, bytes.bindMemory(to: UInt8.self).baseAddress,
                        Int32(data.count), &samples, Int32(samples.count), 0)
        }
        guard count == 960 else { throw VoiceError.audio }
        return samples
    }
}

struct SilenceDetector {
    private var frameCount = 0
    private(set) var heardSpeech = false
    private var loudFrames = 0
    private(set) var quietFrames = 0
    private var noiseFloor = 36.0

    mutating func ingest(_ samples: [Int16]) -> Bool {
        frameCount += 1
        let meanSquare = samples.reduce(0.0) { sum, sample in
            let value = Double(sample)
            return sum + value * value
        } / Double(samples.count)
        let rms = sqrt(meanSquare)
        let speaking = rms >= max(105, noiseFloor * 2.9)

        if speaking {
            loudFrames += 1
            if loudFrames >= 2 { heardSpeech = true }
            quietFrames = 0
        } else {
            loudFrames = 0
            quietFrames += 1
            noiseFloor = 0.92 * noiseFloor + 0.08 * rms
        }

        // One packet carries 60 ms of audio; stop after ~0.8 s of trailing silence.
        return (heardSpeech && quietFrames >= 13) || frameCount >= 750
    }
}

@MainActor
final class SpeechCapture {
    static let locale = Locale(identifier: "zh_CN")
    static let format = AVAudioFormat(commonFormat: .pcmFormatInt16, sampleRate: 16000,
                                      channels: 1, interleaved: false)!

    private let transcriber: SpeechTranscriber
    private let analyzer: SpeechAnalyzer
    private let input: AsyncStream<AnalyzerInput>.Continuation
    private let analysis: Task<Void, Error>
    private let results: Task<String, Error>

    static func prepareModel(allowDownload: Bool) async throws {
        let transcriber = SpeechTranscriber(locale: locale, preset: .progressiveTranscription)
        try await prepareAssets(for: transcriber, allowDownload: allowDownload)
    }

    private static func prepareAssets(for transcriber: SpeechTranscriber, allowDownload: Bool) async throws {
        guard await AssetInventory.status(forModules: [transcriber]) != .installed else { return }
        guard allowDownload else { throw VoiceError.speechUnavailable }
        if let request = try await AssetInventory.assetInstallationRequest(supporting: [transcriber]) {
            try await request.downloadAndInstall()
        }
    }

    init(allowModelDownload: Bool = true, onReady: @escaping (Bool) -> Void = { _ in }) {
        transcriber = SpeechTranscriber(locale: Self.locale, preset: .progressiveTranscription)
        analyzer = SpeechAnalyzer(modules: [transcriber],
                                  options: .init(priority: .userInitiated, modelRetention: .lingering))
        let (stream, continuation) = AsyncStream.makeStream(of: AnalyzerInput.self,
                                                            bufferingPolicy: .bufferingOldest(750))
        input = continuation
        let format = Self.format
        analysis = Task { [analyzer, transcriber] in
            do {
                try await Self.prepareAssets(for: transcriber, allowDownload: allowModelDownload)
                try Task.checkCancellation()
                try await analyzer.prepareToAnalyze(in: format)
                onReady(true)
                if let lastSample = try await analyzer.analyzeSequence(stream) {
                    try await analyzer.finalizeAndFinish(through: lastSample)
                } else {
                    await analyzer.cancelAndFinishNow()
                }
            } catch {
                onReady(false)
                await analyzer.cancelAndFinishNow()
                throw error
            }
        }
        results = Task { [transcriber] in
            var finalText = ""
            for try await result in transcriber.results where result.isFinal {
                finalText += String(result.text.characters)
            }
            return Self.cleanTranscript(finalText)
        }
    }

    func append(_ samples: [Int16]) {
        guard let buffer = AVAudioPCMBuffer(pcmFormat: Self.format,
                                           frameCapacity: AVAudioFrameCount(samples.count)),
              let destination = buffer.int16ChannelData?[0] else { return }
        buffer.frameLength = AVAudioFrameCount(samples.count)
        samples.withUnsafeBufferPointer { source in
            if let ptr = source.baseAddress {
                destination.update(from: ptr, count: source.count)
            }
        }
        input.yield(AnalyzerInput(buffer: buffer))
    }

    func finish() async throws -> String {
        input.finish()
        try await analysis.value
        return try await results.value
    }

    func cancel() {
        analysis.cancel()
        results.cancel()
        input.finish()
        Task { [analyzer] in await analyzer.cancelAndFinishNow() }
    }

    static func cleanTranscript(_ raw: String) -> String {
        var text = raw
            .replacingOccurrences(of: #"\s+([，。？！、；：,.!?;:])"#, with: "$1",
                                  options: .regularExpression)
            .replacingOccurrences(of: #"(?<=[，。、；：！？]) +(?=\p{Han})"#, with: "",
                                  options: .regularExpression)
            .trimmingCharacters(in: .whitespacesAndNewlines)
        while let last = text.last, "，。？！、；：…,.!?;:".contains(last) {
            text.removeLast()
        }
        return text.trimmingCharacters(in: .whitespacesAndNewlines)
    }
}
