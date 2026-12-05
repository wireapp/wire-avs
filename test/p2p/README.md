# P2P interop test

Client interop without an SFT or a backend: a 1:1 peer-to-peer call between
native AVS (`sftloader -2 call|answer`, `make tools`) and AVS wasm
(`@wireapp/avs`, the `dist` directory of `make dist_wasm`) running in
headless Chrome with a fake camera and microphone. `run.py` relays the
wcall messages between the two, as the backend would. `page.js` loads the
AVS package with a small CommonJS `require()` shim.

```
python3 test/p2p/run.py --avs-wasm build/dist/wasm/dist \
    [--sftloader ./sftloader] \
    [--native-role call|answer] [--native-pqc on|off] \
    [--browser-pqc default|on|off] [--expect-group X25519MLKEM768]
python3 test/p2p/run.py --peer native   # two native peers, no browser
```

Chrome comes from `--chrome` or `$CHROME_BIN` (default: the macOS app path).
Exit code: 0 = PASS, 1 = FAIL, 2 = setup error.

Checks: both sides reach estab, the native side decodes the browser's
video (sftloader `VIDEO_RX ... from=unknown`), the browser decodes video
(`inbound-rtp` stats), and the call ends normally.

Audio is checked by content, with a different tone each way so crossed or
looped-back audio can't pass: the native peer sends 700 Hz (a PCM file,
`sftloader -a`) and records what it receives (`-A`, analyzed with a
Goertzel filter); the page sends 1100 Hz from a WebAudio oscillator
instead of Chrome's fake microphone and analyzes the received stream
with an `AnalyserNode`. Each side must hear its peer's tone in at least
3 s and 80% of the non-silent 100 ms windows, and never its own. Chrome
runs with `--mute-audio`, so nothing plays on the speakers.

WebRTC stats have no key-exchange group, so the script captures loopback
UDP with `tcpdump` (macOS `lo0`; no sudo needed if `/dev/bpf*` is
readable) and `dtls_pcap.py` reads the DTLS handshakes from it: version,
group, HelloRetryRequest, and the client's offered key shares. The
DTLS 1.3 ServerHello is plaintext, so the group is visible on the wire.
`python3 test/p2p/dtls_pcap.py capture.pcap` also works on its own.
