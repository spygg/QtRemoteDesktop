#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>

#include <atomic>
#include <thread>

// 被控端系统声音采集（浏览器播放）。
//
// 设计目标：网页端在任意视频模式下都能听到被控端正在播放的声音。各平台
// 使用系统提供的"输出回环"能力，采集点尽量在音量/静音处理之前：
//   Windows  WASAPI loopback（默认即音量前信号）
//   Linux    PulseAudio / PipeWire 的 monitor source（parec）
//   macOS    ScreenCaptureKit 系统音频（macOS 13+）
//   Android  AudioPlaybackCapture（Android 10+，需要 MediaProjection 与录音权限）
// 少数声卡驱动把回环做在音量之后（Realtek 的通用驱动有这个已知问题），
// 这种硬件限制无法在用户态绕过，采集会只剩静音。
//
// 采集在独立线程里跑，PCM 通过 queued signal 交给主线程，不阻塞截图/编码。
class AudioCapturer : public QObject {
    Q_OBJECT
public:
    explicit AudioCapturer(QObject* parent = nullptr);
    ~AudioCapturer() override;

    bool isRunning() const { return running_.load(); }
    void start();
    void stop();

    // 平台实现内部使用：采集侧（如 Android 的 Java 音频线程）发现不可恢复
    // 的错误时，从这里终止本轮采集并上报原因。不要在业务代码里调用。
    void abortWithReason(const QString& reason);

signals:
    // pcm: little-endian signed 16-bit interleaved samples
    void pcmReady(const QByteArray& pcm, int sampleRate, int channels);
    void started(int sampleRate, int channels);
    void failed(const QString& reason);

private:
    void run();

    std::thread thread_;
    std::atomic<bool> running_ { false };
};
