Run the framing regression test from the repository root with Qt 5 Core installed:

```sh
g++ -std=c++11 -fPIC src/remotedesk/server/audiocapturer/tests/pcmframebuffer_test.cpp $(pkg-config --cflags --libs Qt5Core) -o /tmp/pcmframebuffer_test
/tmp/pcmframebuffer_test
```

For Qt 6, use `-std=c++17` and replace `Qt5Core` with `Qt6Core`. This test exercises framing only; it does not capture or play audio.
