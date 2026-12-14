#pragma once

#include <QByteArray>

// Keeps the trailing partial PCM frame until more bytes arrive. At end of
// stream, an incomplete frame cannot be played and is discarded with this object.
class PcmFrameBuffer {
public:
    explicit PcmFrameBuffer(int frameBytes) : frameBytes_(frameBytes) {}

    QByteArray append(const QByteArray& bytes)
    {
        pending_.append(bytes);
        const int complete = pending_.size() - pending_.size() % frameBytes_;
        const QByteArray frames = pending_.left(complete);
        pending_.remove(0, complete);
        return frames;
    }

private:
    const int frameBytes_;
    QByteArray pending_;
};
