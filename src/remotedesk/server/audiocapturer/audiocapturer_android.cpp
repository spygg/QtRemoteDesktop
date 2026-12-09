#include "audiocapturer.h"

#ifdef Q_OS_ANDROID

#include <QDebug>
#include <QJniObject>
#include <QString>

#include <atomic>
#include <jni.h>
#include <unistd.h>

// Android 系统声音采集：AudioPlaybackCapture（Android 10 / API 29+）。
//
// MediaProjection 在前台服务 CaptureService 里持有；真正采集由 Java 侧的
// AudioRecord 完成（需要 RECORD_AUDIO 权限），PCM 通过 JNI 回传到这里的
// 采集线程。Java 侧没启动/权限不足/版本过低都会返回明确的原因。

// Java 音频线程和采集线程都会访问，用原子指针避免读到半更新值。
static std::atomic<AudioCapturer*> g_androidAudioCapturer { nullptr };

extern "C" JNIEXPORT void JNICALL
Java_com_radiometer_remotedesk_CaptureService_nativeOnAudioBuffer(
    JNIEnv* env, jclass, jbyteArray data, jint length, jint sampleRate, jint channels)
{
    AudioCapturer* capturer = g_androidAudioCapturer.load(std::memory_order_acquire);
    if (!capturer || !data || length <= 0)
        return;

    jbyte* bytes = env->GetByteArrayElements(data, nullptr);
    if (!bytes)
        return;
    QByteArray pcm(reinterpret_cast<const char*>(bytes), int(length));
    env->ReleaseByteArrayElements(data, bytes, JNI_ABORT);
    if (pcm.size() & 1)
        pcm.chop(1); // s16le：丢掉不完整的半个采样

    emit capturer->pcmReady(pcm, int(sampleRate), int(channels));
}

extern "C" JNIEXPORT void JNICALL
Java_com_radiometer_remotedesk_CaptureService_nativeOnAudioError(
    JNIEnv* env, jclass, jstring reason)
{
    AudioCapturer* capturer = g_androidAudioCapturer.load(std::memory_order_acquire);
    if (!capturer)
        return;

    QString message;
    if (reason) {
        const char* utf = env->GetStringUTFChars(reason, nullptr);
        if (utf) {
            message = QString::fromUtf8(utf);
            env->ReleaseStringUTFChars(reason, utf);
        }
    }
    if (message.isEmpty())
        message = QStringLiteral("Android 系统声音采集失败");
    capturer->abortWithReason(message);
}

void AudioCapturer::run()
{
    g_androidAudioCapturer.store(this, std::memory_order_release);

    const jint code = QJniObject::callStaticMethod<jint>(
        "com/radiometer/remotedesk/CaptureService",
        "startAudioCapture", "()I");

    if (code != 0) {
        g_androidAudioCapturer.store(nullptr, std::memory_order_release);
        running_.store(false);
        QString reason;
        switch (int(code)) {
        case 1:
            reason = QStringLiteral(
                "需要录音权限：请在手机系统弹窗中允许后重新开启声音");
            break;
        case 2:
            reason = QStringLiteral(
                "请先在手机上开始屏幕共享（MediaProjection），再开启声音");
            break;
        case 3:
            reason = QStringLiteral("Android 10 及以上才支持系统声音采集");
            break;
        default:
            reason = QStringLiteral("无法启动 Android 系统声音采集");
            break;
        }
        emit failed(reason);
        return;
    }

    // 启动过程中用户已经关掉声音：不报"已开启"，直接收尾。
    if (!running_.load()) {
        g_androidAudioCapturer.store(nullptr, std::memory_order_release);
        QJniObject::callStaticMethod<void>(
            "com/radiometer/remotedesk/CaptureService",
            "stopAudioCapture", "()V");
        return;
    }

    qInfo() << "Audio: Android AudioPlaybackCapture started";
    emit started(44100, 2);

    while (running_.load())
        usleep(50 * 1000);

    g_androidAudioCapturer.store(nullptr, std::memory_order_release);
    QJniObject::callStaticMethod<void>(
        "com/radiometer/remotedesk/CaptureService",
        "stopAudioCapture", "()V");
    qInfo() << "Audio: Android AudioPlaybackCapture stopped";
}

#endif // Q_OS_ANDROID
