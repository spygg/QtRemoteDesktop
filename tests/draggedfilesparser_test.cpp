#include "../src/remotedesk/server/xdndmonitor/draggedfilesparser.h"
#include <cassert>

int main()
{
    const QStringList paths = parseDraggedFiles("/tmp/report \n/tmp/plain\r\n/tmp/two  \n");
    assert(paths == (QStringList() << "/tmp/report " << "/tmp/plain" << "/tmp/two  "));
    const QStringList uris = parseDraggedFiles("# comment\r\nfile:///tmp/report%20\r\nfile:///tmp/a%20b\r\n");
    assert(uris == (QStringList() << "/tmp/report " << "/tmp/a b"));
    assert(parseDraggedFiles("\nnot-a-path\n").isEmpty());
}
