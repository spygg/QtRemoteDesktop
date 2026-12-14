#include "audiocapturer.h"
#include "pcmframebuffer.h"

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)

#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QStringList>

#include <pwd.h>
#include <sys/types.h>
#include <unistd.h>

// Linux 系统声音采集：读取 PulseAudio / PipeWire(pulse 兼容层) 的
// monitor source。monitor 是"默认播放设备正在输出的内容"的回环，与麦克风
// 无关。
//
// PulseAudio 的 monitor 取的是 sink 混音后的信号（早于输出音量缩放），
// 所以桌面音量调低不影响采集；但 PulseAudio 在 sink 被静音或音量为 0 时
// 会直接把 monitor 也静音，此时只调整 monitor source 自己的音量没有用。
// 因此采集期间若发现默认 sink 静音/音量为 0，会临时把它改为 1% 并取消静音
// （最小非零音量，本地实际听不到），停止采集时恢复原值；
// 采集期间每 5 秒复查一次，用户在采集过程中再次静音/归零也会被重新拉起。
// 原本静音/归零的输出不会被恢复到大音量，只做最小可用调整，停止后还原。
//
// 用 parec 子进程而不是链接 libpulse：
//   1) 不用为了编译增加 libpulse-dev 依赖（CI 只装了 libasound2-dev）；
//   2) parec 同时兼容 PulseAudio 与 PipeWire 的 pulse 服务；
//   3) 采集线程里直接读 stdout，进程退出/报错能立刻反映到前端提示。
//
// service 模式（root 运行的 systemd 服务）无法直接访问用户会话的音频服务，
// 这里通过 runuser 切到桌面用户；非 root 直接运行则沿用当前环境。

namespace {

constexpr int kSampleRate = 48000;
constexpr int kChannels = 2;

struct DesktopSession {
    QString user;
    QString home;
    QString runtimeDir;
};

// 找到拥有音频服务 socket 的已登录桌面用户（/run/user/<uid>/...）。
// service 模式以 root 运行时用它切换到正确的用户会话。
bool findDesktopSession(DesktopSession& out)
{
    QDir runUser(QStringLiteral("/run/user"));
    if (!runUser.exists())
        return false;

    const QFileInfoList entries = runUser.entryInfoList(
        QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name | QDir::Reversed);
    QString chosen;
    for (const QFileInfo& fi : entries) {
        bool ok = false;
        const uint uid = fi.fileName().toUInt(&ok);
        if (!ok || uid == 0)
            continue;
        const QString base = fi.absoluteFilePath();
        if (!QFileInfo::exists(base + QStringLiteral("/pulse/native"))
            && !QFileInfo::exists(base + QStringLiteral("/pipewire-0")))
            continue;
        chosen = base;
        // pulse 兼容层优先：PipeWire 桌面通常也暴露 /pulse/native。
        if (QFileInfo::exists(base + QStringLiteral("/pulse/native")))
            break;
    }
    if (chosen.isEmpty())
        return false;

    bool ok = false;
    const uid_t uid = uid_t(QFileInfo(chosen).fileName().toUInt(&ok));
    if (!ok)
        return false;

    struct passwd pw;
    struct passwd* result = nullptr;
    char buf[4096];
    if (getpwuid_r(uid, &pw, buf, sizeof(buf), &result) != 0 || !result)
        return false;

    out.user = QString::fromLocal8Bit(pw.pw_name);
    out.home = QString::fromLocal8Bit(pw.pw_dir);
    out.runtimeDir = chosen;
    return !out.user.isEmpty();
}

// 统一执行 pactl（可带 runuser 前缀），返回 stdout；ok 为进程是否成功退出。
QString pactlExec(const QString& program,
                  const QStringList& prefix,
                  const QProcessEnvironment& env,
                  const QString& pactl,
                  const QStringList& args,
                  bool* ok = nullptr)
{
    QStringList full;
    QString actualProgram;
    if (prefix.isEmpty()) {
        // 无 runuser 前缀：直接运行 pactl。
        actualProgram = pactl;
        full = args;
    } else {
        // 有 runuser 前缀：runuser [前缀...] pactl [pactl 参数...]
        actualProgram = program;
        full = prefix;
        full << pactl << args;
    }
    QProcess p;
    p.setProcessEnvironment(env);
    p.start(actualProgram, full);
    if (!p.waitForStarted(800) || !p.waitForFinished(800)) {
        p.kill();
        p.waitForFinished(200);
        if (ok)
            *ok = false;
        return QString();
    }
    if (ok)
        *ok = (p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0);
    return QString::fromLocal8Bit(p.readAllStandardOutput());
}

// 查询默认播放设备名；monitor source 就是 "<sink>.monitor"。
// 查询失败时返回空，调用方退回 @DEFAULT_MONITOR@（PulseAudio 13+ 支持）。
QString queryDefaultSink(const QString& programPrefix,
                         const QStringList& prefixArgs,
                         const QProcessEnvironment& env)
{
    const QString pactl = QStandardPaths::findExecutable(QStringLiteral("pactl"));
    if (pactl.isEmpty())
        return QString();

    bool ok = false;
    const QString out = pactlExec(programPrefix, prefixArgs, env, pactl,
                                  { QStringLiteral("get-default-sink") }, &ok);
    if (!ok)
        return QString();
    return out.trimmed();
}

struct SinkState {
    bool valid = false;
    bool muted = false;
    int volume = -1; // front-left 的原始音量值（0..65536）
    QList<int> volumes; // 各声道原始音量；单声道/无法解析时为空
};

QList<int> parseRawVolumes(const QString& output)
{
    QList<int> values;
    QRegularExpression re(QStringLiteral("(\\d+)\\s*/\\s*\\d+%"));
    QRegularExpressionMatchIterator it = re.globalMatch(output);
    while (it.hasNext())
        values << it.next().captured(1).toInt();
    return values;
}

QStringList volumesToStrings(const QList<int>& values)
{
    QStringList strings;
    for (int v : values)
        strings << QString::number(v);
    return strings;
}

SinkState querySinkState(const QString& program,
                         const QStringList& prefix,
                         const QProcessEnvironment& env,
                         const QString& pactl,
                         const QString& sink)
{
    SinkState s;
    if (pactl.isEmpty() || sink.isEmpty())
        return s;

    bool ok = false;
    const QString volOut = pactlExec(program, prefix, env, pactl,
                                     { QStringLiteral("get-sink-volume"), sink }, &ok);
    if (ok) {
        s.volumes = parseRawVolumes(volOut);
        if (s.volumes.isEmpty()) {
            const QRegularExpression re(QStringLiteral("front-left:\\s*(\\d+)"));
            const QRegularExpressionMatch m = re.match(volOut);
            if (m.hasMatch())
                s.volume = m.captured(1).toInt();
        } else {
            s.volume = s.volumes.first();
        }
    }

    const QString muteOut = pactlExec(program, prefix, env, pactl,
                                      { QStringLiteral("get-sink-mute"), sink }, &ok);
    if (ok)
        s.muted = muteOut.contains(QStringLiteral("Mute: yes"));

    s.valid = (s.volume >= 0);
    return s;
}

// 采集期间让默认 sink 保持"可被 monitor 采样"：PulseAudio 对静音/0 音量
// 的 sink 会把 monitor 一并静音，所以临时改成 1%（最小非零音量，听不到）
// 并取消静音。原值记录在 ov 里，停止采集时恢复；用户采集期间主动改过音量/静音
// 的话以用户为准，不再覆盖。
struct SinkOverride {
    bool active = false;
    bool originalMuted = false;
    int originalVolume = -1;
    int forcedVolume = -1;
    QList<int> originalVolumes; // 各声道原始音量；可用时优先按声道恢复
    QList<int> forcedVolumes;   // 我们临时改为 1% 后各声道读到的值
};

void boostSinkIfSilent(const QString& program,
                       const QStringList& prefix,
                       const QProcessEnvironment& env,
                       const QString& pactl,
                       const QString& sink,
                       SinkOverride& ov)
{
    if (pactl.isEmpty() || sink.isEmpty())
        return;

    const SinkState st = querySinkState(program, prefix, env, pactl, sink);
    bool anyVolume = st.volumes.isEmpty() ? st.volume > 0 : false;
    for (int v : st.volumes) {
        if (v > 0)
            anyVolume = true;
    }
    if (!st.valid || (!st.muted && anyVolume))
        return;

    if (!ov.active) {
        ov.active = true;
        ov.originalMuted = st.muted;
        ov.originalVolume = st.volume;
        ov.originalVolumes = st.volumes;
        qInfo() << "Audio: default sink" << sink
                << (st.muted ? "is muted" : "volume is 0")
                << "- temporarily lifting to 1% for capture";
    }

    // 先落音量再取消静音，避免取消静音瞬间按原音量出声。
    pactlExec(program, prefix, env, pactl,
              { QStringLiteral("set-sink-volume"), sink, QStringLiteral("1%") });
    if (st.muted) {
        pactlExec(program, prefix, env, pactl,
                  { QStringLiteral("set-sink-mute"), sink, QStringLiteral("0") });
    }

    bool ok = false;
    const QString volOut = pactlExec(program, prefix, env, pactl,
                                     { QStringLiteral("get-sink-volume"), sink }, &ok);
    if (ok) {
        ov.forcedVolumes = parseRawVolumes(volOut);
        if (ov.forcedVolumes.isEmpty()) {
            const QRegularExpression re(QStringLiteral("front-left:\\s*(\\d+)"));
            const QRegularExpressionMatch m = re.match(volOut);
            if (m.hasMatch())
                ov.forcedVolume = m.captured(1).toInt();
        } else {
            ov.forcedVolume = ov.forcedVolumes.first();
        }
    }
}

void restoreSink(const QString& program,
                 const QStringList& prefix,
                 const QProcessEnvironment& env,
                 const QString& pactl,
                 const QString& sink,
                 const SinkOverride& ov)
{
    if (!ov.active || pactl.isEmpty() || sink.isEmpty())
        return;

    const SinkState now = querySinkState(program, prefix, env, pactl, sink);
    QList<int> currentVolumes = now.volumes;
    if (currentVolumes.isEmpty() && now.volume >= 0)
        currentVolumes << now.volume;
    // 用户在我们采集期间改过音量或静音：保留用户的选择，不覆盖。
    if (now.valid && !ov.forcedVolumes.isEmpty()) {
        if (now.muted || currentVolumes != ov.forcedVolumes)
            return;
    } else if (now.valid && ov.forcedVolume > 0
               && (now.muted || now.volume != ov.forcedVolume)) {
        return;
    }

    QStringList originalVolumeArgs;
    if (!ov.originalVolumes.isEmpty())
        originalVolumeArgs = volumesToStrings(ov.originalVolumes);
    else if (ov.originalVolume >= 0)
        originalVolumeArgs << QString::number(ov.originalVolume);
    // PulseAudio 在部分声卡上，mute/unmute 切换时会保留切换前的硬件音量；
    // 先恢复静音状态，再恢复每声道音量，确保两者都还原。
    if (ov.originalMuted) {
        pactlExec(program, prefix, env, pactl,
                  { QStringLiteral("set-sink-mute"), sink, QStringLiteral("1") });
    }
    if (!originalVolumeArgs.isEmpty()) {
        QStringList args { QStringLiteral("set-sink-volume"), sink };
        args += originalVolumeArgs;
        pactlExec(program, prefix, env, pactl, args);
    }
    qInfo() << "Audio: default sink restored";
}

// monitor source 自身的音量会缩放采样，统一拉到 100% 并取消静音；
// sink 音量只在为 0/静音时临时提升。原值记录在下面，停止采集时恢复。
struct SourceOverride {
    bool active = false;
    bool originalMuted = false;
    int originalVolume = -1;
    QList<int> originalVolumes; // 各声道原始音量；可用时优先按声道恢复
};

SourceOverride normalizeMonitor(const QString& program,
                                const QStringList& prefix,
                                const QProcessEnvironment& env,
                                const QString& pactl,
                                const QString& monitor)
{
    SourceOverride ov;
    if (pactl.isEmpty() || monitor.isEmpty()
        || monitor == QStringLiteral("@DEFAULT_MONITOR@")) {
        return ov;
    }

    bool ok = false;
    const QString volOut = pactlExec(program, prefix, env, pactl,
                                     { QStringLiteral("get-source-volume"), monitor }, &ok);
    if (ok) {
        ov.active = true;
        ov.originalVolumes = parseRawVolumes(volOut);
        if (ov.originalVolumes.isEmpty()) {
            const QRegularExpression re(QStringLiteral("front-left:\\s*(\\d+)"));
            const QRegularExpressionMatch m = re.match(volOut);
            if (m.hasMatch())
                ov.originalVolume = m.captured(1).toInt();
        } else {
            ov.originalVolume = ov.originalVolumes.first();
        }
    }
    const QString muteOut = pactlExec(program, prefix, env, pactl,
                                      { QStringLiteral("get-source-mute"), monitor }, &ok);
    if (ok)
        ov.originalMuted = muteOut.contains(QStringLiteral("Mute: yes"));

    pactlExec(program, prefix, env, pactl,
              { QStringLiteral("set-source-mute"), monitor, QStringLiteral("0") });
    pactlExec(program, prefix, env, pactl,
              { QStringLiteral("set-source-volume"), monitor, QStringLiteral("100%") });
    return ov;
}

void restoreMonitor(const QString& program,
                    const QStringList& prefix,
                    const QProcessEnvironment& env,
                    const QString& pactl,
                    const QString& monitor,
                    const SourceOverride& ov)
{
    if (!ov.active)
        return;
    QStringList originalVolumeArgs;
    if (!ov.originalVolumes.isEmpty())
        originalVolumeArgs = volumesToStrings(ov.originalVolumes);
    else if (ov.originalVolume >= 0)
        originalVolumeArgs << QString::number(ov.originalVolume);
    if (!originalVolumeArgs.isEmpty()) {
        QStringList args { QStringLiteral("set-source-volume"), monitor };
        args += originalVolumeArgs;
        pactlExec(program, prefix, env, pactl, args);
    }
    if (ov.originalMuted) {
        pactlExec(program, prefix, env, pactl,
                  { QStringLiteral("set-source-mute"), monitor, QStringLiteral("1") });
    }
}

} // namespace

void AudioCapturer::run()
{
    const QString parec = QStandardPaths::findExecutable(QStringLiteral("parec"));
    if (parec.isEmpty()) {
        running_.store(false);
        emit failed(QStringLiteral(
            "未找到 parec：请安装 pulseaudio-utils（PipeWire 桌面也需要它作为兼容层）"));
        return;
    }

    const bool isRoot = (geteuid() == 0);
    DesktopSession session;
    const bool haveSession = isRoot && findDesktopSession(session);

    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    QString program = parec;
    QStringList prefix;

    if (haveSession) {
        // root 的 systemd 服务：切到桌面用户，否则连不上用户的音频服务。
        QString runuser = QStandardPaths::findExecutable(QStringLiteral("runuser"));
        if (runuser.isEmpty() && QFileInfo::exists(QStringLiteral("/usr/sbin/runuser")))
            runuser = QStringLiteral("/usr/sbin/runuser");
        if (runuser.isEmpty() && QFileInfo::exists(QStringLiteral("/sbin/runuser")))
            runuser = QStringLiteral("/sbin/runuser");
        if (!runuser.isEmpty()) {
            program = runuser;
            prefix << QStringLiteral("-u") << session.user << QStringLiteral("--");
        }
        env.insert(QStringLiteral("XDG_RUNTIME_DIR"), session.runtimeDir);
        // 只有 pulse 兼容层存在时才显式指定；PipeWire 的 pulse 服务通常会在
        // $XDG_RUNTIME_DIR/pulse/native 建同一个 socket，parec 会自动找到。
        const QString pulseSocket = session.runtimeDir + QStringLiteral("/pulse/native");
        if (QFileInfo::exists(pulseSocket))
            env.insert(QStringLiteral("PULSE_SERVER"),
                       QStringLiteral("unix:") + pulseSocket);
        // runuser 不一定重设 HOME（是否重置取决于 PAM 配置），所以显式指向
        // 桌面用户的 cookie；文件不存在时交给 pulse 默认查找。
        const QString cookie =
            session.home + QStringLiteral("/.config/pulse/cookie");
        if (QFileInfo::exists(cookie))
            env.insert(QStringLiteral("PULSE_COOKIE"), cookie);
    }

    const QString pactl = QStandardPaths::findExecutable(QStringLiteral("pactl"));
    const QString sink = queryDefaultSink(
        program == parec ? QString() : program,
        program == parec ? QStringList() : prefix, env);
    QString monitor = sink.isEmpty() ? QString()
                                     : sink + QStringLiteral(".monitor");
    if (monitor.isEmpty())
        monitor = QStringLiteral("@DEFAULT_MONITOR@");

    // monitor 具体名字能拿到时才调整增益；@DEFAULT_MONITOR@ 是变量名，
    // pactl 不认。
    const bool concreteMonitor =
        !monitor.isEmpty() && monitor != QStringLiteral("@DEFAULT_MONITOR@");
    SourceOverride srcOv;
    SinkOverride sinkOv;
    if (concreteMonitor) {
        srcOv = normalizeMonitor(program, prefix, env, pactl, monitor);
        boostSinkIfSilent(program, prefix, env, pactl, sink, sinkOv);
    }

    QStringList args = prefix;
    if (program != parec)
        args << parec; // runuser 模式：runuser [prefix...] parec ...
    args << QStringLiteral("--format=s16le")
         << QStringLiteral("--rate=%1").arg(kSampleRate)
         << QStringLiteral("--channels=%1").arg(kChannels)
         << QStringLiteral("--latency-msec=20")
         << QStringLiteral("--raw")
         << QStringLiteral("--device=%1").arg(monitor);

    QProcess proc;
    proc.setProcessEnvironment(env);
    proc.setProcessChannelMode(QProcess::SeparateChannels);
    proc.start(program, args);
    if (!proc.waitForStarted(5000)) {
        running_.store(false);
        restoreSink(program, prefix, env, pactl, sink, sinkOv);
        restoreMonitor(program, prefix, env, pactl, monitor, srcOv);
        emit failed(QStringLiteral("启动音频采集失败：%1").arg(proc.errorString()));
        return;
    }

    qInfo() << "Audio: PulseAudio/PipeWire capture started,"
            << kSampleRate << "Hz," << kChannels << "ch, monitor" << monitor
            << (haveSession ? QStringLiteral("(as %1)").arg(session.user) : QString());
    emit started(kSampleRate, kChannels);

    QByteArray stderrBuf;
    PcmFrameBuffer pcmBuffer(kChannels * int(sizeof(qint16)));
    const auto drainPcm = [&]() {
        const QByteArray chunk = pcmBuffer.append(proc.readAllStandardOutput());
        if (!chunk.isEmpty())
            emit pcmReady(chunk, kSampleRate, kChannels);
    };
    QElapsedTimer gainTimer;
    gainTimer.start();
    while (running_.load()) {
        // sink 的音量/静音变化会再次传播到 monitor source，周期性复查：
        // monitor source 拉回 100% / 取消静音；sink 若被静音/归零也重新拉起。
        if (concreteMonitor && gainTimer.elapsed() > 5000) {
            normalizeMonitor(program, prefix, env, pactl, monitor);
            boostSinkIfSilent(program, prefix, env, pactl, sink, sinkOv);
            gainTimer.restart();
        }

        if (proc.state() == QProcess::NotRunning) {
            drainPcm();
            stderrBuf += proc.readAllStandardError();
            // 用 exchange 判定是不是"用户主动关闭"：stop() 会先把 running_
            // 置 false 再 join，这里若已为 false 就安静收尾，不误报错误。
            if (running_.exchange(false)) {
                const QString err = QString::fromLocal8Bit(stderrBuf).trimmed();
                emit failed(err.isEmpty()
                                ? QStringLiteral("音频采集进程已退出")
                                : QStringLiteral("音频采集失败：%1").arg(err));
            }
            break;
        }

        if (proc.waitForReadyRead(20))
            drainPcm();

        // 持续排空 stderr，避免子进程写满管道后阻塞在 write() 上。
        const QByteArray errNow = proc.readAllStandardError();
        if (!errNow.isEmpty()) {
            stderrBuf.append(errNow);
            if (stderrBuf.size() > 8192)
                stderrBuf = stderrBuf.right(4096);
        }
    }

    proc.terminate();
    if (!proc.waitForFinished(1000)) {
        proc.kill();
        proc.waitForFinished(500);
    }
    restoreSink(program, prefix, env, pactl, sink, sinkOv);
    restoreMonitor(program, prefix, env, pactl, monitor, srcOv);
    qInfo() << "Audio: PulseAudio/PipeWire capture stopped";
}

#endif // Q_OS_LINUX && !Q_OS_ANDROID
