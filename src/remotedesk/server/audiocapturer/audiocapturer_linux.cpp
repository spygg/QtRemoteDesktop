#include "audiocapturer.h"

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)

#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QStringList>

#include <pwd.h>
#include <sys/types.h>
#include <unistd.h>

// Linux 系统声音采集：读取 PulseAudio / PipeWire(pulse 兼容层) 的
// monitor source。monitor 是"默认播放设备正在输出的内容"的回环，与麦克风
// 无关。monitor 默认跟随 sink 的音量/静音，因此启动采集时（以及运行期间
// 每 5 秒）会用 pactl 把 monitor 单独取消静音并恢复到 100%，保证桌面音量
// 拉到 0 或被静音时仍能采到声音——只影响采集这一路，不改变扬声器音量。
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

// 查询默认播放设备名，monitor source 就是 "<sink>.monitor"。
// 查询失败时返回空，调用方退回 @DEFAULT_MONITOR@（PulseAudio 13+ 支持）。
QString queryDefaultMonitor(const QString& programPrefix,
                            const QStringList& prefixArgs,
                            const QProcessEnvironment& env)
{
    const QString pactl = QStandardPaths::findExecutable(QStringLiteral("pactl"));
    if (pactl.isEmpty())
        return QString();

    QString program = pactl;
    QStringList args { QStringLiteral("get-default-sink") };
    if (!programPrefix.isEmpty()) {
        program = programPrefix;
        args = prefixArgs;
        args << pactl << QStringLiteral("get-default-sink");
    }

    QProcess p;
    p.setProcessEnvironment(env);
    p.start(program, args);
    if (!p.waitForStarted(2000) || !p.waitForFinished(2000)) {
        p.kill();
        p.waitForFinished(200);
        return QString();
    }
    const QString sink = QString::fromLocal8Bit(p.readAllStandardOutput()).trimmed();
    if (sink.isEmpty())
        return QString();
    return sink + QStringLiteral(".monitor");
}

// PulseAudio/PipeWire 的 monitor source 会跟随 sink 的音量/静音：桌面音量
// 拉到 0 或被静音时，回环信号也会一起变没声。这里单独把 monitor source
// 取消静音并恢复到 100%——只影响"采集"这一路，不会改变扬声器实际音量。
// 用 pactl 而非 libpulse：与 parec 一样保持零编译期依赖。
void applyMonitorGain(const QString& pactl,
                      const QString& program,
                      const QStringList& prefix,
                      const QProcessEnvironment& env,
                      const QString& monitor)
{
    if (pactl.isEmpty() || monitor.isEmpty()
        || monitor == QStringLiteral("@DEFAULT_MONITOR@"))
        return;

    const QList<QStringList> commands {
        { QStringLiteral("set-source-mute"), monitor, QStringLiteral("0") },
        { QStringLiteral("set-source-volume"), monitor, QStringLiteral("100%") },
    };
    for (const QStringList& cmd : commands) {
        QStringList args = prefix;
        args << pactl << cmd;
        QProcess p;
        p.setProcessEnvironment(env);
        p.start(program, args);
        if (!p.waitForStarted(500)) {
            p.kill();
            continue;
        }
        if (!p.waitForFinished(500)) {
            p.kill();
            p.waitForFinished(200);
        }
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

    QString monitor = queryDefaultMonitor(
        program == parec ? QString() : program,
        program == parec ? QStringList() : prefix, env);
    if (monitor.isEmpty())
        monitor = QStringLiteral("@DEFAULT_MONITOR@");

    // monitor 具体名字能拿到时才调整增益；@DEFAULT_MONITOR@ 是变量名，
    // pactl 不认。
    const QString pactl = QStandardPaths::findExecutable(QStringLiteral("pactl"));
    const bool concreteMonitor =
        !monitor.isEmpty() && monitor != QStringLiteral("@DEFAULT_MONITOR@");
    if (concreteMonitor)
        applyMonitorGain(pactl, program, prefix, env, monitor);

    QStringList args = prefix;
    args << parec
         << QStringLiteral("--format=s16le")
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
        emit failed(QStringLiteral("启动音频采集失败：%1").arg(proc.errorString()));
        return;
    }

    qInfo() << "Audio: PulseAudio/PipeWire capture started,"
            << kSampleRate << "Hz," << kChannels << "ch, monitor" << monitor
            << (haveSession ? QStringLiteral("(as %1)").arg(session.user) : QString());
    emit started(kSampleRate, kChannels);

    QByteArray stderrBuf;
    QElapsedTimer gainTimer;
    gainTimer.start();
    while (running_.load()) {
        // sink 的音量/静音变化会再次传播到 monitor source，周期性重新拉回
        // 100% / 取消静音，保证采集期间被控端音量归零也能听到。
        if (concreteMonitor && gainTimer.elapsed() > 5000) {
            applyMonitorGain(pactl, program, prefix, env, monitor);
            gainTimer.restart();
        }

        if (proc.state() == QProcess::NotRunning) {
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

        if (proc.waitForReadyRead(20)) {
            QByteArray chunk = proc.readAllStandardOutput();
            if (chunk.size() & 1)
                chunk.chop(1); // s16le：丢弃不完整的半个采样
            if (!chunk.isEmpty())
                emit pcmReady(chunk, kSampleRate, kChannels);
        }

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
    qInfo() << "Audio: PulseAudio/PipeWire capture stopped";
}

#endif // Q_OS_LINUX && !Q_OS_ANDROID
