#include "../pcmframebuffer.h"

#include <cassert>

int main()
{
    const QByteArray input("abcdefghijklmnopq", 17);
    // Exercise every four-read split, including empty reads, odd-byte splits,
    // multiple frames per read and an incomplete final frame.
    for (int a = 0; a <= input.size(); ++a) {
        for (int b = a; b <= input.size(); ++b) {
            for (int c = b; c <= input.size(); ++c) {
                PcmFrameBuffer buffer(4);
                QByteArray output;
                const int ends[] = {a, b, c, int(input.size())};
                int start = 0;
                for (int end : ends) {
                    const QByteArray frames = buffer.append(input.mid(start, end - start));
                    assert(frames.size() % 4 == 0);
                    output += frames;
                    start = end;
                }
                assert(output == input.left(16));
                // The last partial frame survives empty reads and completes later.
                assert(buffer.append(QByteArray()).isEmpty());
                assert(buffer.append(QByteArray("rst", 3)) == QByteArray("qrst", 4));
            }
        }
    }
    // A new stream must never inherit the previous stream's trailing bytes.
    PcmFrameBuffer nextStream(4);
    assert(nextStream.append(QByteArray("xyz", 3)).isEmpty());
    assert(nextStream.append(QByteArray("!", 1)) == QByteArray("xyz!", 4));
}
