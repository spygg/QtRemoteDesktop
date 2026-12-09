#include "audiocapturer.h"

#ifdef Q_OS_MACOS

#include <QtGlobal>
#include <QDebug>

#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreAudio/CoreAudio.h>
#import <CoreAudioTypes/CoreAudioTypes.h>
#include <dispatch/dispatch.h>

#include <cmath>
#include <cstdlib>
#include <cstring>

// macOS 系统声音采集：ScreenCaptureKit 的音频通道（macOS 13+）。
//
// 为什么用 ScreenCaptureKit：
//   * CoreAudio 本身没有"采集默认输出设备"的公开接口；
//   * 虚拟声卡（BlackHole/Soundflower）要求用户额外安装驱动；
//   * SCK 从 13.0 起可以只采系统音频，权限复用系统"屏幕录制"授权。
// 若运行在 13.0 以下，返回明确的不支持提示。
//
// 工程的最低部署目标是 10.14/11.0，因此 ScreenCaptureKit 以弱链接方式
// 引入（CMake 里 -weak_framework），运行时再用 @available 判断。

// SCK 的音频采集 API 从 macOS 13 SDK 开始提供。老 SDK 直接走失败分支，
// 避免头文件/属性不存在导致编译失败。
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 130000
#define RD_HAVE_SCREEN_CAPTURE_KIT_AUDIO 1
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#endif

namespace {

constexpr int kSampleRate = 48000;
constexpr int kChannels = 2;

#ifdef RD_HAVE_SCREEN_CAPTURE_KIT_AUDIO

inline qint16 floatToS16(float v)
{
    if (v > 1.0f) v = 1.0f;
    if (v < -1.0f) v = -1.0f;
    return static_cast<qint16>(std::lrintf(v * 32767.0f));
}

inline qint16 sampleToS16(const uint8_t* p, int bits, bool isFloat)
{
    if (isFloat && bits == 32) {
        float fv = 0.0f;
        std::memcpy(&fv, p, sizeof(fv));
        return floatToS16(fv);
    }
    if (!isFloat) {
        if (bits == 16) {
            qint16 v = 0;
            std::memcpy(&v, p, sizeof(v));
            return v;
        }
        if (bits == 32) {
            qint32 v = 0;
            std::memcpy(&v, p, sizeof(v));
            return static_cast<qint16>(v >> 16);
        }
        if (bits == 24)
            return static_cast<qint16>((qint32(p[2]) << 8) | qint32(p[1]));
        if (bits == 8)
            return static_cast<qint16>((qint32(p[0]) - 128) << 8);
    }
    return 0;
}

// CMSampleBuffer(AudioBufferList) -> 小端 s16 交错 PCM。
QByteArray pcmFromSampleBuffer(CMSampleBufferRef sampleBuffer)
{
    if (!sampleBuffer)
        return QByteArray();

    CMFormatDescriptionRef desc = CMSampleBufferGetFormatDescription(sampleBuffer);
    if (!desc)
        return QByteArray();
    const AudioStreamBasicDescription* asbd =
        CMAudioFormatDescriptionGetStreamBasicDescription(desc);
    if (!asbd)
        return QByteArray();

    const int channels = int(asbd->mChannelsPerFrame);
    const int bits = int(asbd->mBitsPerSample);
    const int frames = int(CMSampleBufferGetNumSamples(sampleBuffer));
    if (channels <= 0 || channels > 8 || bits <= 0 || frames <= 0)
        return QByteArray();

    const bool isFloat = (asbd->mFormatFlags & kAudioFormatFlagIsFloat) != 0;
    const bool nonInterleaved =
        (asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0;
    const int sampleBytes = bits / 8;

    // 非交错时每个声道一个 AudioBuffer；按最大声道数预留，避免只给 1 个
    // buffer 时 CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer 报
    // ArrayTooSmall。用 16 字节对齐的裸内存，满足 SCK 的对齐要求。
    const size_t ablSize = sizeof(AudioBufferList)
        + sizeof(AudioBuffer) * size_t(channels > 1 ? channels - 1 : 0);
    void* mem = nullptr;
    if (posix_memalign(&mem, 16, ablSize) != 0 || !mem)
        return QByteArray();
    auto* abl = reinterpret_cast<AudioBufferList*>(mem);
    abl->mNumberBuffers = UInt32(channels);

    CMBlockBufferRef block = nullptr;
    const OSStatus st = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
        sampleBuffer, nullptr, abl, ablSize, nullptr, nullptr,
        kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &block);
    if (st != noErr) {
        if (block)
            CFRelease(block);
        std::free(mem);
        return QByteArray();
    }

    QByteArray out;
    out.resize(frames * channels * 2);
    auto* dst = reinterpret_cast<qint16*>(out.data());

    if (nonInterleaved && int(abl->mNumberBuffers) >= channels) {
        for (int c = 0; c < channels; ++c) {
            const auto* p = static_cast<const uint8_t*>(abl->mBuffers[c].mData);
            if (!p)
                continue;
            for (int f = 0; f < frames; ++f)
                dst[f * channels + c] =
                    sampleToS16(p + size_t(f) * size_t(sampleBytes), bits, isFloat);
        }
    } else if (abl->mNumberBuffers > 0) {
        const auto* p = static_cast<const uint8_t*>(abl->mBuffers[0].mData);
        if (p) {
            // 交错缓冲：一次采样占 sampleBytes，共 frames*channels 个；
            // 非交错却只有一个缓冲（实际通常只出现在单声道）：共 frames 个。
            // 两种情况的步长都是 sampleBytes（旧实现交错时误用了
            // channels*sampleBytes，会把每个声道都采成同一帧）。
            const int samples = frames * channels;
            const int count = nonInterleaved ? frames : samples;
            for (int i = 0; i < count; ++i)
                dst[i] = sampleToS16(p + size_t(i) * size_t(sampleBytes),
                                     bits, isFloat);
        }
    }

    if (block)
        CFRelease(block);
    std::free(mem);
    return out;
}

#endif // RD_HAVE_SCREEN_CAPTURE_KIT_AUDIO

} // namespace

#ifdef RD_HAVE_SCREEN_CAPTURE_KIT_AUDIO

// SCStreamOutput 的音频回调。持有 C++ 采集器指针，采集线程上 emit，
// 由 Qt 的 AutoConnection 负责排队到主线程。用 ivar 而非 property，
// 避免 Objective-C 属性声明 C++ 指针类型时的兼容性差异。
@interface RDAudioStreamOutput : NSObject <SCStreamOutput> {
    AudioCapturer* _capturer;
    int _sampleRate;
    int _channels;
}
- (void)configureWithCapturer:(AudioCapturer*)capturer
                    sampleRate:(int)sampleRate
                      channels:(int)channels;
@end

@implementation RDAudioStreamOutput
- (void)configureWithCapturer:(AudioCapturer*)capturer
                    sampleRate:(int)sampleRate
                      channels:(int)channels
{
    _capturer = capturer;
    _sampleRate = sampleRate;
    _channels = channels;
}

- (void)stream:(SCStream*)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
                   ofType:(SCStreamOutputType)type
{
    (void)stream;
    if (type != SCStreamOutputTypeAudio || _capturer == nullptr)
        return;
    QByteArray pcm = pcmFromSampleBuffer(sampleBuffer);
    if (!pcm.isEmpty())
        emit _capturer->pcmReady(pcm, _sampleRate, _channels);
}
@end

#endif // RD_HAVE_SCREEN_CAPTURE_KIT_AUDIO

void AudioCapturer::run()
{
#ifdef RD_HAVE_SCREEN_CAPTURE_KIT_AUDIO
    @autoreleasepool {
        if (@available(macOS 13.0, *)) {
            dispatch_semaphore_t ready = dispatch_semaphore_create(0);
            dispatch_queue_t audioQueue =
                dispatch_queue_create("com.radiometer.remotedesk.audio",
                                      DISPATCH_QUEUE_SERIAL);
            __block NSString* failure = nil;
            __block SCStream* stream = nil;
            __block RDAudioStreamOutput* output = nil;

            [SCShareableContent
                getShareableContentWithCompletionHandler:^(SCShareableContent* content,
                                                           NSError* error) {
                    if (!running_.load()) {
                        dispatch_semaphore_signal(ready);
                        return;
                    }
                    if (error || content.displays.count == 0) {
                        failure = error.localizedDescription
                            ?: @"没有可捕获的显示器";
                        dispatch_semaphore_signal(ready);
                        return;
                    }

                    SCDisplay* display = content.displays.firstObject;
                    SCContentFilter* filter =
                        [[SCContentFilter alloc] initWithDisplay:display
                                                excludingWindows:@[]];
                    SCStreamConfiguration* config =
                        [[SCStreamConfiguration alloc] init];
                    config.capturesAudio = YES;
                    config.sampleRate = kSampleRate;
                    config.channelCount = kChannels;
                    if (@available(macOS 13.0, *))
                        config.excludesCurrentProcessAudio = YES;
                    // 音频优先：视频只保留一个极小画面、1fps，避免额外开销。
                    config.width = 2;
                    config.height = 2;
                    config.minimumFrameInterval = CMTimeMake(1, 1);

                    output = [[RDAudioStreamOutput alloc] init];
                    [output configureWithCapturer:this
                                      sampleRate:kSampleRate
                                        channels:kChannels];

                    stream = [[SCStream alloc] initWithFilter:filter
                                                configuration:config
                                                     delegate:nil];
                    NSError* addError = nil;
                    if (![stream addStreamOutput:output
                                            type:SCStreamOutputTypeAudio
                              sampleHandlerQueue:audioQueue
                                           error:&addError]) {
                        failure = addError.localizedDescription
                            ?: @"添加系统音频输出失败";
                        dispatch_semaphore_signal(ready);
                        return;
                    }

                    [stream startCaptureWithCompletionHandler:^(NSError* startError) {
                        if (startError)
                            failure = startError.localizedDescription;
                        dispatch_semaphore_signal(ready);
                    }];
                }];

            // 分段等待，stop() 时最多 100ms 就能退出，不会把服务端主线程
            // 卡在 join 上最长 10 秒。
            bool started = false;
            for (int i = 0; i < 100 && running_.load(); ++i) {
                if (dispatch_semaphore_wait(
                        ready,
                        dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC))
                    == 0) {
                    started = true;
                    break;
                }
            }
            const bool timedOut = !started && running_.load();

            // 启动过程中用户已经关掉声音：安静收尾，不报错。
            if (!running_.load()) {
                if (stream) {
                    if (output)
                        [output configureWithCapturer:nullptr sampleRate:0 channels:0];
                    dispatch_semaphore_t stopped = dispatch_semaphore_create(0);
                    [stream stopCaptureWithCompletionHandler:^(NSError*) {
                        dispatch_semaphore_signal(stopped);
                    }];
                    dispatch_semaphore_wait(
                        stopped, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
                }
                return;
            }

            if (timedOut || failure) {
                if (stream) {
                    if (output)
                        [output configureWithCapturer:nullptr sampleRate:0 channels:0];
                    dispatch_semaphore_t stopped = dispatch_semaphore_create(0);
                    [stream stopCaptureWithCompletionHandler:^(NSError*) {
                        dispatch_semaphore_signal(stopped);
                    }];
                    dispatch_semaphore_wait(
                        stopped, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
                }
                running_.store(false);
                const QString reason = timedOut
                    ? QStringLiteral("启动系统音频采集超时（可能是屏幕录制权限未授权）")
                    : QString::fromNSString(failure);
                emit failed(reason);
                return;
            }

            qInfo() << "Audio: ScreenCaptureKit started," << kSampleRate << "Hz,"
                    << kChannels << "ch";
            emit started(kSampleRate, kChannels);

            while (running_.load())
                [NSThread sleepForTimeInterval:0.1];

            if (stream) {
                // 先断开回调里的 C++ 指针，再停止；stop 完成后 flush 音频队列，
                // 确保不会再向即将析构的 AudioCapturer emit。
                [output configureWithCapturer:nullptr sampleRate:0 channels:0];
                dispatch_semaphore_t stopped = dispatch_semaphore_create(0);
                [stream stopCaptureWithCompletionHandler:^(NSError*) {
                    dispatch_semaphore_signal(stopped);
                }];
                dispatch_semaphore_wait(
                    stopped, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
                [stream removeStreamOutput:output
                                     type:SCStreamOutputTypeAudio
                                    error:nil];
                dispatch_sync(audioQueue, ^{});
            }
            qInfo() << "Audio: ScreenCaptureKit stopped";
        } else {
            running_.store(false);
            emit failed(QStringLiteral("macOS 13 及以上才支持系统声音采集"));
        }
    }
#else
    running_.store(false);
    emit failed(QStringLiteral(
        "当前构建未启用 macOS 系统声音采集（需要 macOS 13+ SDK 重新编译）"));
#endif
}

#endif // Q_OS_MACOS
