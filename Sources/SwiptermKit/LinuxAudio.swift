import CoreAudioTypes
import CSwiptermKit

/// The speaker and the microphone of the host for the sound card of a container.
public protocol LinuxAudio: Sendable {
    /// Called whenever a program starts to play or to record. Both functions must not block.
    func start(_ stream: LinuxAudioStream)
    /// The stream no longer transfers anything once this is called.
    func stop(_ stream: LinuxAudioStream)
}

public final class LinuxAudioStream: Sendable {
    /// Interleaved linear PCM.
    public let format: AudioStreamBasicDescription
    public let isRecording: Bool
    /// The number of frames that the program handles at once.
    public let periodFrames: Int

    private let handle: UnsafeSendable<OpaquePointer>
    private let audio: any LinuxAudio

    init(handle: OpaquePointer, format: swipterm_audio_format, audio: any LinuxAudio) {
        self.handle = UnsafeSendable(value: handle)
        self.audio = audio
        isRecording = format.captures
        periodFrames = Int(format.period_frames)
        let frameSize = format.channels * format.bits_per_sample / 8
        self.format = AudioStreamBasicDescription(
            mSampleRate: Double(format.sample_rate),
            mFormatID: kAudioFormatLinearPCM,
            mFormatFlags: kAudioFormatFlagIsPacked | (format.is_float ? kAudioFormatFlagIsFloat : kAudioFormatFlagIsSignedInteger),
            mBytesPerPacket: frameSize,
            mFramesPerPacket: 1,
            mBytesPerFrame: frameSize,
            mChannelsPerFrame: format.channels,
            mBitsPerChannel: format.bits_per_sample,
            mReserved: 0
        )
    }

    deinit {
        swipterm_audio_stream_release(handle.value)
    }

    /// Takes the samples that the program plays, or hands it the ones that it records. For the thread of the hardware.
    /// - Parameter latency: The time between this call and the hardware, in frames.
    /// - Returns: The number of frames that the program had ready, or room for.
    public func transfer(_ samples: UnsafeMutableRawPointer, frames: Int, latency: Int) -> Int {
        let frameSize = Int(format.mBytesPerFrame)
        return swipterm_audio_stream_transfer(handle.value, samples, frames * frameSize, UInt32(latency)) / frameSize
    }

    static let start: @convention(c) (UnsafeMutableRawPointer?, OpaquePointer?, UnsafePointer<swipterm_audio_format>?) -> UnsafeMutableRawPointer? = { context, handle, format in
        let audio = Unmanaged<RuntimeCallbacks>.fromOpaque(context!).takeUnretainedValue().audio!
        let stream = LinuxAudioStream(handle: handle!, format: format!.pointee, audio: audio)
        audio.start(stream)
        return Unmanaged.passRetained(stream).toOpaque()
    }

    static let stop: @convention(c) (UnsafeMutableRawPointer?) -> Void = { context in
        let stream = Unmanaged<LinuxAudioStream>.fromOpaque(context!).takeRetainedValue()
        stream.audio.stop(stream)
    }
}
