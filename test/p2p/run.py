#!/usr/bin/env python3
"""1:1 peer-to-peer call between a native AVS client and AVS in a browser.

No SFT and no backend: the two clients connect directly (ICE host
candidates), and this script relays the wcall (econn) messages between
them, as the backend would.

  native peer:  sftloader -2 call|answer (tools/sftloader),
                video on with -V, messages on stdin / fd 3, sends a
                700 Hz tone (-a) and records what it hears (-A)
  browser peer: headless Chrome running AVS wasm (@wireapp/avs dist) on
                test/p2p/page.html + page.js, fake camera, sends a 1100 Hz tone
                (WebAudio oscillator), --mute-audio

--peer native replaces the browser with a second sftloader (sanity check
of the relay without a browser).

What it checks and reports:

  - both sides reach estab, the call ends normally
  - video both ways: native decoded browser video (sftloader VIDEO_RX
    from=unknown), browser decoded video (inbound-rtp stats)
  - audio by content: each side hears the other's tone, never its own
    (native: Goertzel on the -A recording; browser: AnalyserNode)
  - DTLS: version, cipher, SRTP cipher (Chrome transport stats), and the
    key exchange group and HelloRetryRequest from a loopback packet
    capture (tcpdump; DTLS 1.3 ServerHello is plaintext). WebRTC stats
    have no group.

Usage:
  python3 test/p2p/run.py [--sftloader ./sftloader] \\
      --avs-wasm build/dist/wasm/dist \\
      [--native-role call|answer] [--native-pqc on|off] \\
      [--browser-pqc default|on|off] [--peer browser|native] \\
      [--duration 15] [--workdir DIR]

Exit code: 0 = PASS, 1 = FAIL, 2 = setup error.
"""

import argparse
import http.server
import array
import json
import math
import os
import queue
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import uuid

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dtls_pcap  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
LOCALHOST = "127.0.0.1"
DEFAULT_CHROME = ("/Applications/Google Chrome.app/Contents/MacOS/"
                  "Google Chrome")
PQC_TRIAL = "WebRTC-EnableDtlsPqc"

# Audio check: each peer sends its own tone, so crossed or looped-back
# audio can't pass. The native peer sends a PCM file (sftloader -a) and
# records what it receives (-A); the browser page sends an oscillator and
# analyzes the received stream.
NATIVE_HZ = 700
PEER_HZ = 1100
PCM_RATE = 16000
TONE_WINDOW = PCM_RATE // 10        # 100 ms


class SetupError(Exception):
    pass


class NativePeer:
    """sftloader -2: writes messages to fd 3, reads them on stdin."""

    def __init__(self, name, args, role, userid, clientid, convid, workdir,
                 duration, send_hz):
        self.name = name
        self.userid = userid
        self.clientid = clientid
        cfg = os.path.join(workdir, name + "-users.json")
        with open(cfg, "w") as f:
            json.dump([{"userid": userid, "clientid": clientid}], f)
        self.play = os.path.join(workdir, name + "-send.pcm")
        self.rec = os.path.join(workdir, name + "-recv.pcm")
        write_tone(self.play, send_hz)
        argv = [args.sftloader, "-2", role, "-C", cfg, "-i", convid,
                "-d", str(duration), "-V", "-a", self.play, "-A", self.rec]
        if args.native_pqc == "on":
            argv.append("-Q")
        rfd, wfd = os.pipe()
        self.log = open(os.path.join(workdir, name + ".log"), "w")

        def child_setup():
            os.dup2(wfd, 3)

        self.proc = subprocess.Popen(
            argv, stdin=subprocess.PIPE, stdout=self.log,
            # 3 too: close_fds runs after preexec_fn's dup2
            stderr=subprocess.STDOUT, pass_fds=(wfd, 3),
            preexec_fn=child_setup)
        os.close(wfd)
        self.out = os.fdopen(rfd, "r")
        with open(os.path.join(workdir, name + ".cmd"), "w") as f:
            f.write(" ".join(argv) + "\n")

    def deliver(self, userid, clientid, data):
        if "\n" in data or "\t" in userid + clientid:
            raise ValueError("message can't be sent as one line")
        try:
            self.proc.stdin.write(("%s\t%s\t%s\n" % (userid, clientid, data))
                                  .encode())
            self.proc.stdin.flush()
        except (BrokenPipeError, ValueError):
            pass

    def pump(self, sink, transcript):
        """Forward this peer's outgoing messages to sink.deliver()."""
        for line in self.out:
            parts = line.rstrip("\n").split("\t", 2)
            if len(parts) != 3:
                continue
            transcript(self.name, parts[2])
            sink.deliver(*parts)

    def stop(self, timeout):
        try:
            self.proc.wait(timeout)
        except subprocess.TimeoutExpired:
            self.proc.terminate()
            try:
                self.proc.wait(5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        self.log.close()


class BrowserPeer:
    """Headless Chrome; messages go through the page's /recv long poll."""

    def __init__(self, userid, clientid):
        self.name = "browser"
        self.userid = userid
        self.clientid = clientid
        self.inbox = queue.Queue()

    def deliver(self, userid, clientid, data):
        self.inbox.put({"userid": userid, "clientid": clientid,
                        "data": data})


def write_tone(path, hz, amplitude=8000):
    """One second of a sine (looped by sftloader): raw s16 mono 16 kHz."""
    samples = array.array("h", (
        int(amplitude * math.sin(2 * math.pi * hz * i / PCM_RATE))
        for i in range(PCM_RATE)))
    if sys.byteorder != "little":
        samples.byteswap()
    with open(path, "wb") as f:
        samples.tofile(f)


def goertzel_ratio(x, hz):
    """Share of the window's energy at hz (about 1.0 for a pure tone)."""
    w = 2 * math.pi * hz / PCM_RATE
    c = 2 * math.cos(w)
    s1 = s2 = 0.0
    for v in x:
        s1, s2 = v + c * s1 - s2, s1
    power = s1 * s1 + s2 * s2 - c * s1 * s2
    energy = sum(v * v for v in x)
    return power / (energy * len(x) / 2) if energy else 0.0


def analyze_pcm(path, expect_hz, other_hz):
    """Classify 100 ms windows of a recording: silent, expected tone,
    the other peer's own tone (echo/loop), or something else."""
    out = {"windows": 0, "silent": 0, "expected": 0, "other": 0,
           "unknown": 0}
    if not os.path.exists(path):
        return out
    pcm = array.array("h")
    with open(path, "rb") as f:
        pcm.frombytes(f.read())
    if sys.byteorder != "little":
        pcm.byteswap()
    for off in range(0, len(pcm) - TONE_WINDOW + 1, TONE_WINDOW):
        x = pcm[off:off + TONE_WINDOW]
        out["windows"] += 1
        if math.sqrt(sum(v * v for v in x) / len(x)) < 100:
            out["silent"] += 1
        elif goertzel_ratio(x, expect_hz) > 0.5:
            out["expected"] += 1
        elif goertzel_ratio(x, other_hz) > 0.5:
            out["other"] += 1
        else:
            out["unknown"] += 1
    return out


def tone_ok(expected, other, unknown, min_windows=30):
    """Pass: at least 3 s of the expected tone, at least 80% of the
    non-silent audio, and never the wrong tone."""
    heard = expected + other + unknown
    return (expected >= min_windows and other == 0
            and expected >= 0.8 * heard)


def make_handler(state):
    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *a):
            pass

        def reply(self, code, body=b"", ctype="application/json"):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            if self.path == "/":
                with open(os.path.join(HERE, "page.html"), "rb") as f:
                    self.reply(200, f.read(), "text/html")
            elif self.path == "/page.js":
                with open(os.path.join(HERE, "page.js"), "rb") as f:
                    self.reply(200, f.read(), "text/javascript")
            elif self.path == "/config":
                self.reply(200, json.dumps(state["config"]).encode())
            elif self.path == "/recv":
                msgs = []
                try:
                    msgs.append(state["browser"].inbox.get(timeout=10))
                    while True:
                        msgs.append(state["browser"].inbox.get_nowait())
                except queue.Empty:
                    pass
                self.reply(200, json.dumps(msgs).encode())
            elif self.path.startswith("/avs/"):
                name = os.path.basename(self.path)
                path = os.path.join(state["avs_wasm"], name)
                if not re.match(r"^[\w.-]+\.js$", name) or \
                   not os.path.isfile(path):
                    self.reply(404)
                    return
                with open(path, "rb") as f:
                    self.reply(200, f.read(), "text/javascript")
            else:
                self.reply(404)

        def do_POST(self):
            data = self.rfile.read(int(self.headers.get("Content-Length",
                                                         0)))
            if self.path == "/send":
                m = json.loads(data)
                state["transcript"]("browser", m["data"])
                state["native"].deliver(m["userid"], m["clientid"],
                                        m["data"])
                self.reply(200)
            elif self.path == "/log":
                with state["log_lock"]:
                    state["browser_log"].write(data.decode(errors="replace")
                                               + "\n")
                    state["browser_log"].flush()
                self.reply(200)
            elif self.path == "/result":
                state["results"].append(json.loads(data))
                self.reply(200)
            else:
                self.reply(404)
    return Handler


def start_capture(workdir):
    path = os.path.join(workdir, "capture.pcap")
    if not shutil.which("tcpdump"):
        return None, None
    log = open(os.path.join(workdir, "tcpdump.log"), "w")
    proc = subprocess.Popen(["tcpdump", "-i", "lo0", "-U", "-w", path,
                             "udp"], stdout=log, stderr=subprocess.STDOUT)
    time.sleep(1)
    if proc.poll() is not None:
        log.close()
        return None, None
    return proc, path


def stop_capture(proc):
    if proc:
        proc.terminate()
        try:
            proc.wait(5)
        except subprocess.TimeoutExpired:
            proc.kill()


def native_summary(path):
    with open(path, errors="replace") as f:
        txt = f.read()
    rx = re.findall(r"VIDEO_RX\[final\] recv=\S+ from=unknown frames=(\d+)",
                    txt)
    closed = re.findall(r"close_handler\(\S+\) closed reason=(\d+)", txt)
    return {"estab": "estab_handler" in txt,
            "video_frames_rx": int(rx[-1]) if rx else 0,
            "close_reason": int(closed[-1]) if closed else None}


def run(args):
    workdir = args.workdir or tempfile.mkdtemp(prefix="avs-p2p-")
    os.makedirs(workdir, exist_ok=True)
    print("logs: %s" % workdir)

    convid = str(uuid.uuid4())
    browser_role = "answer" if args.native_role == "call" else "call"
    transcript_f = open(os.path.join(workdir, "messages.log"), "w")
    tlock = threading.Lock()

    def transcript(sender, data):
        with tlock:
            typ = ""
            try:
                typ = json.loads(data).get("type", "")
            except ValueError:
                pass
            transcript_f.write("%.3f %s %s %s\n" % (time.time(), sender,
                                                    typ, data))
            transcript_f.flush()

    cap_proc, cap_path = (None, None) if args.no_capture \
        else start_capture(workdir)
    if not args.no_capture and not cap_proc:
        print("warning: no packet capture (tcpdump on lo0 failed); "
              "the key exchange group will not be reported")

    # With the browser, the browser ends the call after collecting its
    # stats, so the native side stays a bit longer
    native = NativePeer("native", args, args.native_role, "usr-native",
                        "0001", convid, workdir,
                        args.duration + (10 if args.peer == "browser"
                                         else 0), NATIVE_HZ)
    chrome = None
    httpd = None
    results = []
    peer2 = None
    try:
        if args.peer == "native":
            peer2 = NativePeer("native2", args, browser_role, "usr-peer",
                               "0002", convid, workdir, args.duration,
                               PEER_HZ)
            threading.Thread(target=native.pump,
                             args=(peer2, transcript), daemon=True).start()
            threading.Thread(target=peer2.pump,
                             args=(native, transcript), daemon=True).start()
            peer2.stop(args.duration + 60)
        else:
            if not os.path.isfile(os.path.join(args.avs_wasm,
                                               "avs_wcall.js")):
                raise SetupError("no avs_wcall.js in %s" % args.avs_wasm)
            browser = BrowserPeer("usr-browser", "0002")
            state = {
                "config": {"convid": convid, "userid": browser.userid,
                           "clientid": browser.clientid,
                           "role": browser_role,
                           "duration": args.duration, "video": True,
                           "pqc": None, "sendHz": PEER_HZ,
                           "expectHz": NATIVE_HZ},
                "avs_wasm": args.avs_wasm, "browser": browser,
                "native": native, "results": results,
                "transcript": transcript, "log_lock": threading.Lock(),
                "browser_log": open(os.path.join(workdir, "browser.log"),
                                    "w"),
            }
            threading.Thread(target=native.pump,
                             args=(browser, transcript),
                             daemon=True).start()
            httpd = http.server.ThreadingHTTPServer(
                (LOCALHOST, 0), make_handler(state))
            threading.Thread(target=httpd.serve_forever,
                             daemon=True).start()
            url = "http://%s:%d/" % (LOCALHOST, httpd.server_port)
            argv = [args.chrome, "--headless=new", "--no-first-run",
                    "--no-default-browser-check",
                    "--user-data-dir=" + os.path.join(workdir,
                                                      "chrome-profile"),
                    "--use-fake-device-for-media-stream",
                    "--use-fake-ui-for-media-stream",
                    "--autoplay-policy=no-user-gesture-required",
                    # receive and decode audio, but don't play it on the
                    # machine's speakers
                    "--mute-audio",
                    # plain host candidates for the native peer
                    "--disable-features=WebRtcHideLocalIpsWithMdns",
                    "--enable-logging=stderr", "--v=0"]
            if args.browser_pqc != "default":
                argv.append("--force-fieldtrials=%s/%s/" % (
                    PQC_TRIAL,
                    "Enabled" if args.browser_pqc == "on" else "Disabled"))
            argv.append(url)
            with open(os.path.join(workdir, "chrome.cmd"), "w") as f:
                f.write(" ".join(argv) + "\n")
            chrome_log = open(os.path.join(workdir, "chrome.log"), "w")
            chrome = subprocess.Popen(argv, stdout=chrome_log,
                                      stderr=subprocess.STDOUT)
            end = time.time() + args.duration + 60
            while not results and time.time() < end:
                if chrome.poll() is not None:
                    raise SetupError("chrome exited (%s), see chrome.log"
                                     % chrome.returncode)
                time.sleep(0.2)
        native.stop(30)
    finally:
        if chrome:
            chrome.terminate()
            try:
                chrome.wait(5)
            except subprocess.TimeoutExpired:
                chrome.kill()
        if httpd:
            httpd.shutdown()
        if native.proc.poll() is None:
            native.stop(1)
        if peer2 and peer2.proc.poll() is None:
            peer2.stop(1)
        time.sleep(0.5)
        stop_capture(cap_proc)
        transcript_f.close()

    return report(args, workdir, cap_path, results, browser_role)


def report(args, workdir, cap_path, results, browser_role):
    checks = []

    def check(name, ok, detail=""):
        checks.append(ok)
        print("  [%s] %s%s" % ("PASS" if ok else "FAIL", name,
                               (": " + detail) if detail else ""))

    n = native_summary(os.path.join(workdir, "native.log"))
    print("native (%s, pqc %s): %s" % (args.native_role, args.native_pqc,
                                       n))
    check("native estab", n["estab"])
    check("native received video", n["video_frames_rx"] > 0,
          "%d frames" % n["video_frames_rx"])
    check("native call ended normally", n["close_reason"] == 0,
          "reason=%s" % n["close_reason"])
    a = analyze_pcm(os.path.join(workdir, "native-recv.pcm"), PEER_HZ,
                    NATIVE_HZ)
    check("native heard the peer's %d Hz tone" % PEER_HZ,
          tone_ok(a["expected"], a["other"], a["unknown"]),
          "100 ms windows: %(expected)d tone, %(other)d own tone, "
          "%(unknown)d other, %(silent)d silent" % a)

    if args.peer == "native":
        n2 = native_summary(os.path.join(workdir, "native2.log"))
        print("native2 (%s): %s" % (browser_role, n2))
        check("native2 estab", n2["estab"])
        check("native2 received video", n2["video_frames_rx"] > 0,
              "%d frames" % n2["video_frames_rx"])
        a2 = analyze_pcm(os.path.join(workdir, "native2-recv.pcm"),
                         NATIVE_HZ, PEER_HZ)
        check("native2 heard the %d Hz tone" % NATIVE_HZ,
              tone_ok(a2["expected"], a2["other"], a2["unknown"]),
              "100 ms windows: %(expected)d tone, %(other)d own tone, "
              "%(unknown)d other, %(silent)d silent" % a2)
    else:
        res = results[0] if results else {}
        with open(os.path.join(workdir, "result.json"), "w") as f:
            json.dump(res, f, indent=2)
        st = res.get("stats") or {}
        t = st.get("transport") or {}
        print("browser (%s, pqc %s): %s" % (browser_role, args.browser_pqc,
                                            res.get("userAgent")))
        if res.get("error"):
            print("  page error: %s" % res["error"])
        check("browser estab", bool(res.get("estab")),
              res.get("why", "no result"))
        for k in ("tlsVersion", "dtlsCipher", "srtpCipher", "dtlsRole",
                  "dtlsState"):
            print("    %-11s %s" % (k, t.get(k)))
        if st.get("pair"):
            print("    pair        %s -> %s" % (st["pair"]["local"],
                                               st["pair"]["remote"]))
        inb = {i["kind"]: i for i in st.get("inbound", [])}
        check("browser received audio",
              (inb.get("audio") or {}).get("packets", 0) > 0,
              "%s packets" % (inb.get("audio") or {}).get("packets"))
        tone = res.get("tone") or {}
        t_exp = tone.get("expectedWindows", 0)
        t_oth = tone.get("otherWindows", 0)
        t_unk = (tone.get("windows", 0) - tone.get("silent", 0)
                 - t_exp - t_oth)
        check("browser heard the native %d Hz tone" % NATIVE_HZ,
              tone_ok(t_exp, t_oth, t_unk),
              "100 ms windows: %d tone, %d own tone, %d other, %d silent; "
              "peaks %s" % (t_exp, t_oth, t_unk, tone.get("silent", 0),
                            tone.get("peaks")))
        check("browser decoded video",
              (inb.get("video") or {}).get("framesDecoded", 0) > 0,
              "%s frames" % (inb.get("video") or {}).get("framesDecoded"))

    if cap_path and os.path.exists(cap_path):
        hs = dtls_pcap.analyze(cap_path)
        done = [h for h in hs if "version" in h]
        print("DTLS on the wire (%d handshake(s)):" % len(done))
        for h in done:
            print("    " + dtls_pcap.describe(h))
        with open(os.path.join(workdir, "dtls.json"), "w") as f:
            json.dump(hs, f, indent=2)
        check("DTLS handshake seen in capture", bool(done))
        if args.expect_group and done:
            g = done[-1].get("group")
            check("key exchange group is %s" % args.expect_group,
                  g == args.expect_group, "got %s" % g)

    ok = all(checks)
    print("\nRESULT: %s  (logs in %s)" % ("PASS" if ok else "FAIL",
                                          workdir))
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(
        description="native AVS <-> AVS wasm in Chrome, 1:1 P2P call")
    ap.add_argument("--sftloader",
                    default=os.path.join(HERE, "..", "..", "sftloader"),
                    help="sftloader with -2 (default: ./sftloader in the"
                    " repo root, built by 'make tools')")
    ap.add_argument("--avs-wasm", default=os.environ.get("AVS_WASM_DIST"),
                    help="@wireapp/avs dist dir (avs_wcall.js, ...)")
    ap.add_argument("--chrome", default=os.environ.get("CHROME_BIN",
                                                       DEFAULT_CHROME))
    ap.add_argument("--peer", choices=["browser", "native"],
                    default="browser")
    ap.add_argument("--native-role", choices=["call", "answer"],
                    default="call")
    ap.add_argument("--native-pqc", choices=["on", "off"], default="on",
                    help="sftloader -Q (AVS PQC field trial)")
    ap.add_argument("--browser-pqc", choices=["default", "on", "off"],
                    default="default",
                    help="force Chrome's %s field trial" % PQC_TRIAL)
    ap.add_argument("--expect-group",
                    help="fail unless the DTLS group is this, "
                         "e.g. X25519MLKEM768")
    ap.add_argument("--duration", type=int, default=15,
                    help="seconds in the call after estab")
    ap.add_argument("--no-capture", action="store_true")
    ap.add_argument("--workdir", help="log dir (default: new temp dir)")
    args = ap.parse_args()
    if args.peer == "browser" and not args.avs_wasm:
        ap.error("--avs-wasm (or $AVS_WASM_DIST) is required")
    try:
        return run(args)
    except SetupError as e:
        print("SETUP ERROR: %s" % e, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
