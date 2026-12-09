#include "audiocapturer.h"

#include <QtGlobal>
#include <QString>

// 其余平台（FreeBSD/OpenBSD 等）暂无系统声音回环接口：明确返回失败，
// 由前端把开关关回并显示原因，而不是静默无声音。
void AudioCapturer::run()
{
    running_.store(false);
    emit failed(QStringLiteral("当前平台暂不支持系统声音采集"));
}
