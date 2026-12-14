#pragma once

#include <QByteArray>
#include <QStringList>
#include <QUrl>

// Parse URI lists and the plain-text path fallback used by X11 drag sources.
inline QStringList parseDraggedFiles(const QByteArray& raw)
{
    QStringList out;
    const QList<QByteArray> lines = raw.split('\n');
    for (QByteArray line : lines) {
        // Strip the CR in CRLF, but preserve spaces in plain-text filenames.
        if (line.endsWith('\r'))
            line.chop(1);
        if (line.startsWith("file://")) {
            const QUrl u(QString::fromUtf8(line));
            const QString local = u.toLocalFile();
            if (!local.isEmpty()) {
                out << local;
                continue;
            }
            const QString s = QString::fromUtf8(line);
            const int pathIdx = s.indexOf(QLatin1Char('/'), 7);
            if (pathIdx > 0)
                out << QUrl::fromPercentEncoding(s.mid(pathIdx).toUtf8());
        } else if (line.startsWith('/')) {
            out << QString::fromUtf8(line);
        }
    }
    return out;
}
