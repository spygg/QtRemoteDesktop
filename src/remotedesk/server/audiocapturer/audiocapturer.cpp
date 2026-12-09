#include "audiocapturer.h"

#include <QtGlobal>

#ifdef Q_OS_WIN

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>

#include <QDebug>

#include <cstring>

namespace {

bool isFloatFormat(const WAVEFORMATEX* fmt)
{
    if (!fmt)
        return false;
    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
        return true;
    if (fmt->wFormatTag != WAVE_FORMAT_EXTENSIBLE)
        return false;
    const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
    // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT {00000003-0000-0010-8000-00aa00389b71}
    return ext->SubFormat.Data1 == 0x00000003
        && ext->SubFormat.Data2 == 0x0000
        && ext->SubFormat.Data3 == 0x0010
        && ext->SubFormat.Data4[0] == 0x80
        && ext->SubFormat.Data4[1] == 0x00
        && ext->SubFormat.Data4[2] == 0x00
        && ext->SubFormat.Data4[3] == 0xaa
        && ext->SubFormat.Data4[4] == 0x00
        && ext->SubFormat.Data4[5] == 0x38
        && ext->SubFormat.Data4[6] == 0x9b
        && ext->SubFormat.Data4[7] == 0x71;
}

inline qint16 floatToS16(float v)
{
    if (v > 1.0f) v = 1.0f;
    if (v < -1.0f) v = -1.0f;
    return static_cast<qint16>(v * 32767.0f);
}

// WASAPI 的共享模式混音格式通常是 float32/48k/立体声，但驱动也可能给
// 16/24/32-bit PCM。这里统一转成小端 s16 交错，浏览器侧只按一种格式解析。
QByteArray convertPacket(const BYTE* data, UINT32 frames, const WAVEFORMATEX* fmt, bool silent)
{
    const int channels = qMax(1, int(fmt->nChannels));
    const int bits = int(fmt->wBitsPerSample);
    const quint64 sampleCount = quint64(frames) * quint64(channels);
    if (sampleCount == 0 || sampleCount > (16u * 1024u * 1024u))
        return QByteArray();

    QByteArray out;
    out.resize(int(sampleCount * 2));
    auto* dst = reinterpret_cast<qint16*>(out.data());

    if (silent || !data) {
        std::memset(out.data(), 0, size_t(out.size()));
        return out;
    }

    const bool isFloat = isFloatFormat(fmt);
    const int bytesPerSample = bits / 8;
    if (bytesPerSample <= 0)
        return QByteArray();

    const int frameStride = qMax(int(fmt->nBlockAlign), channels * bytesPerSample);
    for (UINT32 f = 0; f < frames; ++f) {
        const BYTE* frame = data + size_t(f) * size_t(frameStride);
        for (int c = 0; c < channels; ++c) {
            const BYTE* p = frame + size_t(c) * size_t(bytesPerSample);
            qint16 v = 0;
            if (isFloat && bits == 32) {
                float fv = 0.0f;
                std::memcpy(&fv, p, sizeof(fv));
                v = floatToS16(fv);
            } else if (!isFloat && bits == 16) {
                std::memcpy(&v, p, sizeof(v));
            } else if (!isFloat && bits == 32) {
                qint32 iv = 0;
                std::memcpy(&iv, p, sizeof(iv));
                v = static_cast<qint16>(iv >> 16);
            } else if (!isFloat && bits == 24) {
                v = static_cast<qint16>((qint32(p[2]) << 8) | qint32(p[1]));
            } else if (!isFloat && bits == 8) {
                v = static_cast<qint16>((qint32(p[0]) - 128) << 8);
            }
            dst[size_t(f) * size_t(channels) + size_t(c)] = v;
        }
    }
    return out;
}

QString hresultText(HRESULT hr)
{
    return QStringLiteral("0x%1").arg(quint32(hr), 8, 16, QLatin1Char('0'));
}

} // namespace

#endif // Q_OS_WIN

// 生命周期在所有平台一致：start() 起一个采集线程，stop() join。
// 具体 run() 由 audiocapturer_<platform>.* 提供。
AudioCapturer::AudioCapturer(QObject* parent)
    : QObject(parent)
{
}

AudioCapturer::~AudioCapturer()
{
    stop();
}

void AudioCapturer::start()
{
    if (running_.exchange(true))
        return;
    if (thread_.joinable())
        thread_.join();
    thread_ = std::thread(&AudioCapturer::run, this);
}

void AudioCapturer::stop()
{
    running_.store(false);
    if (thread_.joinable())
        thread_.join();
}

void AudioCapturer::abortWithReason(const QString& reason)
{
    const bool wasRunning = running_.exchange(false);
    if (wasRunning)
        emit failed(reason);
}

#ifdef Q_OS_WIN
void AudioCapturer::run()
{
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comReady = SUCCEEDED(hr);
    if (!comReady) {
        running_.store(false);
        emit failed(QStringLiteral("初始化 COM 失败（%1）").arg(hresultText(hr)));
        return;
    }

    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioClient* client = nullptr;
    IAudioCaptureClient* capture = nullptr;
    WAVEFORMATEX* mix = nullptr;
    bool streamStarted = false;

    auto cleanup = [&]() {
        if (streamStarted && client)
            client->Stop();
        if (capture) { capture->Release(); capture = nullptr; }
        if (client) { client->Release(); client = nullptr; }
        if (mix) { CoTaskMemFree(mix); mix = nullptr; }
        if (device) { device->Release(); device = nullptr; }
        if (enumerator) { enumerator->Release(); enumerator = nullptr; }
        if (comReady)
            CoUninitialize();
    };

    auto fail = [&](const QString& reason) {
        const bool wasRunning = running_.exchange(false);
        cleanup();
        if (wasRunning)
            emit failed(reason);
    };

    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                          __uuidof(IMMDeviceEnumerator),
                          reinterpret_cast<void**>(&enumerator));
    if (FAILED(hr)) {
        fail(QStringLiteral("创建音频设备枚举器失败（%1）").arg(hresultText(hr)));
        return;
    }

    // 只采默认播放设备（eRender）。系统音量/静音处理在回环点之后：
    // 这里不设置 AUDCLNT_STREAMOPTIONS_POST_VOLUME_LOOPBACK，即拿到音量前信号。
    hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (FAILED(hr)) {
        fail(QStringLiteral("没有可用的播放设备（%1）").arg(hresultText(hr)));
        return;
    }

    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                          reinterpret_cast<void**>(&client));
    if (FAILED(hr)) {
        fail(QStringLiteral("打开音频客户端失败（%1）").arg(hresultText(hr)));
        return;
    }

    hr = client->GetMixFormat(&mix);
    if (FAILED(hr) || !mix) {
        fail(QStringLiteral("读取音频格式失败（%1）").arg(hresultText(hr)));
        return;
    }

    const DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK;
    // 1s 缓冲：回环采集对时延不敏感，留大一点避免慢驱动丢包；
    // 真正发送的是 GetNextPacketSize 每次给的 5~20ms 小包。
    const REFERENCE_TIME bufferDuration = 10 * 1000 * 1000;

    // 轮询而非事件回调：10ms 一次的唤醒成本可以忽略，但省掉了
    // SetEventHandle 在部分驱动上失败后 Initialize 不能二次调用的坑。
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags,
                            bufferDuration, 0, mix, nullptr);
    if (FAILED(hr)) {
        fail(QStringLiteral("初始化回环采集失败（%1）").arg(hresultText(hr)));
        return;
    }

    hr = client->GetService(__uuidof(IAudioCaptureClient),
                            reinterpret_cast<void**>(&capture));
    if (FAILED(hr) || !capture) {
        fail(QStringLiteral("获取音频采集接口失败（%1）").arg(hresultText(hr)));
        return;
    }

    hr = client->Start();
    if (FAILED(hr)) {
        fail(QStringLiteral("启动音频采集失败（%1）").arg(hresultText(hr)));
        return;
    }
    streamStarted = true;
    qInfo() << "Audio: WASAPI loopback started," << mix->nSamplesPerSec << "Hz,"
            << mix->nChannels << "ch," << mix->wBitsPerSample << "bit";
    emit started(int(mix->nSamplesPerSec), int(mix->nChannels));

    const int sampleRate = int(mix->nSamplesPerSec);
    const int channels = int(mix->nChannels);

    while (running_.load()) {
        Sleep(10);
        if (!running_.load())
            break;

        UINT32 packetFrames = 0;
        while (running_.load()) {
            hr = capture->GetNextPacketSize(&packetFrames);
            if (FAILED(hr)) {
                fail(QStringLiteral("读取音频包大小失败（%1）").arg(hresultText(hr)));
                return;
            }
            if (packetFrames == 0)
                break;

            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            hr = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (FAILED(hr)) {
                fail(QStringLiteral("读取音频数据失败（%1）").arg(hresultText(hr)));
                return;
            }

            QByteArray pcm = convertPacket(data, frames, mix,
                                           (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0);
            const HRESULT releaseHr = capture->ReleaseBuffer(frames);
            if (FAILED(releaseHr)) {
                fail(QStringLiteral("释放音频缓冲失败（%1）").arg(hresultText(releaseHr)));
                return;
            }
            if (!pcm.isEmpty())
                emit pcmReady(pcm, sampleRate, channels);
        }
    }

    // 正常 stop：不报错，只停流。
    if (streamStarted) {
        client->Stop();
        streamStarted = false;
    }
    cleanup();
    qInfo() << "Audio: WASAPI loopback stopped";
}

#endif // Q_OS_WIN
