# sftloader

`sftloader` runs many simulated Wire clients in one process. Each client
joins one conference call on one or more SFTs (sftd). Use it for:

- load testing an sftd
- checking that every client receives the right video from every other
  client (`-V`)
- reproducing SFT bugs: federation, tile switching

All clients share one process. They exchange call messages in-process, so
no Wire backend is needed, only the SFT(s). Clients talk to the SFTs
directly. They do not use TURN: no `ice_servers` are sent (unless `-T`).
With `-X`, clients outside the process (for example AVS wasm in a
browser) can join the same conference; see below.

## Build

```
make -j8 sftloader        # binary: ./sftloader
```

If the build fails after a branch switch with "No rule to make target
...h", delete the stale `.d` files under `build/<arch>/obj` that name the
missing header.

## Options

| Option | Meaning |
|---|---|
| `-h` | Show help |
| `-u <n>` | Number of users: `usr00000`, `usr00001`, ... |
| `-c <n>` | Client id number for all users (default 0, so client id `0000`) |
| `-s <url>` | SFT url, `url[\|user\|cred]` |
| `-S <urls>` | Comma separated list of all SFTs (`sft_servers_all`) |
| `-f` | Clients are federating (`is_federating`) |
| `-C <file>` | Per-user config JSON, replaces `-u` (see below) |
| `-i <convid>` | Conversation id (default: random uuid) |
| `-n <n>` | Calls per user. Default is endless: a user re-answers after each call ends |
| `-d <sec>` | Call duration. Each user leaves after `sec`. With `-n 1`, sftloader exits when all users are done |
| `-t <ms>` | Parsed but currently unused |
| `-v` | Send video. All users send the same generated picture |
| `-V` | Stamp and verify video, implies `-v` (see below) |
| `-F <fps>` | Fail pairs that receive fewer than `fps` frames per second, implies `-V`, not with `-R` (see below) |
| `-P head\|octo` | Video pattern: talking head (default) or the old moving octagon |
| `-W <n>` | Request at most `n` video streams per client (default 9) |
| `-R <ms>` | Tile switching: rotate the requested streams every `ms` |
| `-Y <ms>` | Start every user's video at the same time, `ms` after sftloader starts |
| `-Q` | Offer the post-quantum DTLS key exchange X25519MLKEM768 (see below) |
| `-2 call\|answer` | 1:1 peer-to-peer call (no SFT) with a peer outside this process (see below) |
| `-X <peers>` | Conference members outside this process, `userid:clientid,...` (see below) |
| `-a <file>` | Send this audio instead of the test tone: raw 16-bit mono PCM, 16 kHz, looped. One user only; per user: `audio_play` in `-C` |
| `-A <file>` | Write the received audio to a file, same format. One user only (per user: `audio_rec` in `-C`); without `-a`, silence is sent |
| `-l <file>` | Write the AVS/wcall log to a file instead of stdout |

The first user starts the call. The others answer after `answer_ms` (from
`-C`), or after a random 2-12 s.

Without `-Y`, each user turns its video on 2-7 s after its call is
established.

## Per-user config (`-C users.json`)

```json
[
  {"userid": "usera", "sft_url": "http://127.0.0.1:8585",
   "sfts_all": ["http://127.0.0.1:8585"]},
  {"userid": "userb", "clientid": "0000",
   "sft_url": "http://127.0.0.1:8595|user|cred",
   "sfts_all": "http://127.0.0.1:8595",
   "is_federating": true, "answer_ms": 1000}
]
```

- `audio_play` / `audio_rec`: per-user `-a` / `-A` files, so every user can
  send its own audio and record what it hears:

  ```json
  {"userid": "usera", "audio_play": "a-send.pcm", "audio_rec": "a-recv.pcm"}
  ```
- `duration_ms` (call length, default `-d`) and `calls` (number of calls,
  default `-n`) are per user. A user with `calls` > 1 joins again
  `answer_ms` after leaving, so users leave and join at different times:

  ```json
  {"userid": "userc", "sft_url": "...", "answer_ms": 5000,
   "duration_ms": 25000, "calls": 3}
  ```
- Only `userid` is required. Every other field defaults to the global
  `-c/-s/-S/-f` value.
- Userids must be lowercase. AVS lowercases ids in the epoch client list,
  and with mixed case no video is rendered.
- `sfts_all` is either an array or a comma separated string. Clients
  join an SFT that is already in the call only if it is in their
  `sfts_all`. Otherwise, if `is_federating` is set, they join their own
  `sft_url`, and that SFT federates to the host. So to force federation,
  give each client only its own SFT in `sfts_all`.
- The first entry starts the call, so put the host SFT's client first.

## Video verification (`-V`)

Each user stamps its own index into every frame it sends. For every
decoded frame, the receiver reads the stamp and compares it with the
user/client that AVS says the frame came from.

Results go to stdout. A progress line per pair prints every 5 s, and a
final one at exit:

```
VIDEO_RX[final] recv=userb.0000 from=usera.0000 frames=94 ok=94 wrong=0 unreadable=0 wrong_from=- fps=13.1 max_gap_ms=158
VIDEO_VERIFY: PASS pairs=12 failed=0
```

| Counter | Meaning |
|---|---|
| `ok` | The stamp matches the sender AVS attributed the frame to |
| `wrong` | Another user's stamp. The receiver shows the wrong person's video. `wrong_from` is the user it actually showed |
| `unreadable` | No valid stamp, usually a corrupted (mis-decoded) frame. Does not fail the run on its own |
| `fps` | Rate of `ok` frames, from 3 s after the pair's first frame (encoder ramp-up) to its last frame |
| `max_gap_ms` | Longest time between two `ok` frames in the same window. A large value means the video froze |

A pair fails if it got no `ok` frames or any `wrong` frame.

### Events and gaps

Each user prints its call events, with `t` in ms since sftloader started:

```
EVENT t=36656 user=userc.0000 join
EVENT t=37577 user=userc.0000 estab
EVENT t=44552 user=userc.0000 video_on
EVENT t=61659 user=userc.0000 leave
```

A receiver prints a `VIDEO_GAP` line when a sender's next `ok` frame comes
more than 500 ms after the previous one. Match `t` against the events to
see what caused it. A gap that spans the time the sender or receiver was
out of the call is expected.

```
VIDEO_GAP t=62685 recv=userb.0000 from=usera.0000 gap_ms=1045
```

### Frame rate (`-F`)

With `-F <fps>`, a pair also fails if its `fps` is below `<fps>`. Such pairs
are marked `LOW_FPS`, and a summary line follows the pairs:

```
VIDEO_FPS[final]: PASS min_fps=10.0 worst_fps=12.7 slow_pairs=0
```

The `fps` window runs from the warm-up to the last frame, so with users
leaving and joining it includes the time they were out of the call. Use
`-F` only when every user stays for the whole call.

The sender captures at 15 fps, so with the default 640x480 the received
rate is about 13 fps on a good link. Use `-d 30` or longer so the window
after the warm-up holds enough frames. `-F` can't be used with `-R`,
because with rotation a pair only gets video part of the time.

```
sftloader -C users.json -F 10 -n 1 -d 45
```

Exit codes:

- `0`: all pairs passed, or `-V` is not used
- `1`: at least one pair failed
- `2`: setup or config error, for example a bad `-C` file

## Tile switching (`-W`, `-R`, `-Y`)

A client that requests fewer streams than there are video senders gets a
"tile" per stream. `-R` rotates which senders it requests, so the SFT
keeps giving the same stream (same ssrc, same decoder on the receiver)
to a different source. The order is sorted, and each client starts at a
different offset. Each request is printed:

```
TILES user=usera.0000 streams=[userc]
```

The SFT must not forward the new source's delta frames before that
source's keyframe. Otherwise the receiver decodes them on top of the old
source's frames and shows the old user's video under the new user's
name. With `-V`, this shows up as `wrong` and `unreadable` frames.

**Use `-Y` to reproduce this.** libwebrtc numbers each sender's frames
from 0. The receiver decodes a delta frame once it has decoded the frame
id that the delta refers to, from whichever source. With random video
start times, senders' frame ids are 30-100 apart, so the new source's
frames just wait for a keyframe and the bug stays hidden. Starting all
video at the same moment keeps the ids close, like real clients that
turned on video at about the same time.

```
sftloader -u 4 -s http://127.0.0.1:8585 -V -W 1 -R 2500 -Y 6000 -d 30 -n 1
```

Results from 2026-11-27: an sftd without the keyframe-switch fix gets
`wrong>0` in every run. A fixed sftd passes every run.

## Examples

Local smoke test against one sftd:

```
sftd -I 127.0.0.1 -p 8585 -A 127.0.0.1 -u http://127.0.0.1:8585 -q &
sftloader -u 3 -s http://127.0.0.1:8585 -V -d 35 -n 1 -l sl.log
grep 'VIDEO_RX\[final\]\|VIDEO_VERIFY' <stdout>
```

macOS has no `timeout`. To guard against hangs, wrap the command:
`perl -e 'alarm 50; exec @ARGV' sftloader ...`

Plain load test, with endless calls and video until killed:

```
sftloader -u 50 -s https://sft.example.com -v
```

Federation and tile-switching end-to-end tests with coturn are in
wire-avs-service, `test/federation/run.py` (`--case star|control|tiles`).
That script writes the `-C` file and runs sftloader for you.

## Post-quantum DTLS (`-Q`)

`-Q` turns on WebRTC's `WebRTC-EnableDtlsPqc` field trial
(`wcall_set_dtls_pqc`), so each client offers X25519MLKEM768 first in its
DTLS ClientHello. It is used only when the SFT also supports it with
DTLS 1.3 (an sftd built with BoringSSL); against an OpenSSL sftd the
handshake falls back to DTLS 1.2 with classical ECDHE. Look for
`pf: field trial WebRTC-EnableDtlsPqc -> Enabled` in the log.

## 1:1 peer-to-peer (`-2`)

`-2 call` or `-2 answer` makes a classic 1:1 call (`WCALL_CONV_TYPE_ONEONONE`,
no SFT) with one user against a peer outside this process, for example AVS
wasm in a browser. Something else has to pass the wcall messages between
the two, as the backend would: sftloader writes its outgoing messages to
fd 3 and reads the peer's messages on stdin, one per line:

```
userid<TAB>clientid<TAB>message
```

It needs `-i <convid>` (the same on both peers) and one user; set the
user id with `-C` so the two peers differ. The call ends after `-d`, then
sftloader exits. The config has no SFT servers in this mode.

The wire-avs-test repo's `p2p/run.py` uses it for 1:1 interop tests
(native <-> browser, native <-> native): it relays the messages, gives
each side its own tone
(`-a` here, an oscillator in the browser), checks the recording (`-A`)
and reads the DTLS key exchange group from a packet capture.

## External conference members (`-X`)

`-X userid:clientid,...` lets clients outside this process, for example
AVS wasm in a browser, join the conference of this process's users. The
messages are relayed as with `-2`: every outgoing message also goes to
fd 3 (the users in this process still get it in-process), and every line
read on stdin is delivered to all users here as a conference message:

```
userid<TAB>clientid<TAB>message
```

The external members are added to the client list of the MLS epoch
(`wcall_set_epoch_info`). They must use the same epoch (1) and key as
sftloader (`c3VwZXJzZWNyZXRrZXkwMA==`), and list sftloader's users in
their own client list. `-X` needs `-i <convid>` and can't be combined with
`-2`. When stdin closes, all users leave.

With `-V`, an external member's video isn't stamped. It shows up in the
report as `VIDEO_RX[...] recv=... from=unknown frames=N` and doesn't fail
the run.

The wire-avs-test repo's `conf/run.py` uses it: one sftd, the native
members in one sftloader, AVS wasm in headless Chrome as an extra member,
a different tone per member (`audio_play`/`audio_rec` in `-C`).

## Notes

- The video frame rate is low locally (about 11-14 fps). Check
  `ok`/`wrong`, not fps.
- If your Mac sleeps during a long run, the call stalls. That is not a
  sftloader hang.
