# Jam mode: two-machine alignment procedure (manual)

Manual acceptance check for the M4 clock sync milestone
(docs/multiplayer.md §8, Phase 3 acceptance). The automated gates cover
loopback only (`test_collab_clock` matrix, impaired `test_collab_loopback`,
`TOMPOUCE_COLLAB_CLOCK_SKEW` flow coverage, `TOMPOUCE_SOAK_SECONDS` soak);
this procedure checks what loopback cannot: two independent audio clocks,
two output backends, and the real network between them.

Status: Jam mode is implemented and verified. Room hosting, invites, shared
editing, sample/slider sharing, clock synchronization, LAN discovery, the web
front end and the Flok bridge have automated coverage, and the LAN and Bakery
checks pass. The manual procedure below remains the alignment acceptance
check; verification results and the remaining operational items are recorded
below and in `TODO.md`.
This file currently holds the manual procedure plus a short user guide;
the protocol reference remains in `docs/multiplayer.md`.

## User guide (current build)

Jam mode is available. Rehearse on the network you plan to use, keep the
owner key safe, and treat public lobbies as public. The director sees room
ids, timing and sealed ciphertext; it never sees your code, note history,
nicks or invite secrets.

**Host a room.** In Tompouce, run `/collab host`, then `/collab status`
to read the room id and epoch. Only the owner key can create invites and
change room policy; keep it safe (it lives in a 0600 secrets file).
Hosting reconnects to the last director on its own; only a TUI that has
never connected needs `--collab URL` or a `/collab join` first. Leave any
current room before hosting; a joined room is rejected before a new room
is created.

**Host locally.** `/collab host --local [name]` starts an owned
`tompouce-director` on a free LAN port, connects to it, and hosts the room.
The director is advertised over the usual mDNS/UDP discovery paths, and
invite links use this machine's LAN address so other machines can use
them. `/node servername <name>` renames the managed director in place and
re-announces it; a manually run director uses `--node-name`. `/collab
leave` stops the managed director; TUI shutdown also cleans it up. Source
builds need `-DWITH_DIRECTOR=ON` and the `tompouce-director` target; the
normal installer includes the sidecar.

**Invite someone.** `/collab invite editor [max_uses] [ttl_seconds]`
shows an invite id and secret in a private view. Send both out of band.
Add `--link` to show the `http://`/`https://` invite link in that view, or `--qr` to
render the same link as a terminal QR code; the link is passed to the
renderer on a private pipe, never in process arguments or logs. A phone
can scan that QR and hand the link to a client. `--code` mints a short
join code and a generated passphrase instead; the private view shows both,
and the `c` hotkey copies them (or the link when `--link`/`--qr` is also
used). Share the code and passphrase over two channels. The web owner console at
`/o/<room>#…` can also create and revoke invites and lock the room after
confirming with an Ed25519 signature; the owner seed stays in the link
fragment and is never uploaded.

**Join.** Use `tompouce://join/…`, `https://host/j/<room>#…`, or
`:join <link>` / `/collab join <link>`. `--join LINK` works from a
desktop `tompouce://` handler. Every link shows the host, room, owner
fingerprint and role before admission; an explicit per-host allowlist or
`--noconfirm` (`TOMPOUCE_NOCONFIRM=1`, per-run harness opt-out) is the
only way to skip that prompt. `tompouce://` registrations from the
installer, AppImage and AUR all route through `--join`.

**Join with a code.** On a LAN, `/collab join-code <host[:port]> <code>`
asks for the passphrase without echo, fetches the wrapped invite from the
director, unwraps it locally and joins. A code alone is harmless; the
code plus passphrase equals an invite link. The director checks the
wrapped invite’s expiry, uses, revocation and key epoch, and answers
unknown or dead codes with a stable decoy shaped like a current code.
Current codes wrap the room id along with the invite. They require a
version-2-aware native client or browser join page. Updated clients can
still redeem live version-1 codes.

**Remote capabilities.** The first time remote room code asks for something
your client has not allowed — OSC or MIDI output, an LV2/Carla plugin, a
sample download host, Csound, or remote Hydra rendering — the status area
names the exact target and asks `Y` to allow it for the room or
`n`/Esc to deny it for the rest of the session. While the room contains
remote code these checks cover every event, including your own slot, because
a remote transform can reach any hap. The triggering note or fetch is
dropped; later events use the answer. `/collab allow` and `/collab deny`
remain available, and grants persist in `collab.json` keyed by director and
room id; joining another room at the same director asks again.

**Share an imported sound.** In a room, `/collab share <sound>` opts that
imported sound group into sealed user-sound sharing for the current room;
`/collab unshare <sound>` removes it. The client uploads each slot as
ciphertext to a self-hosted director with the blob store enabled, publishes
a sealed digest-to-blob map, and peers can approve imports of a named sound
into their library for that room. Transfers run in the background. Until
the import finishes, the sound may be missing from the performance. The
public instance keeps the blob store off, so nothing is uploaded there.

**See collaborators.** Remote cursors in the focused slot are drawn as
one-cell blocks in each member's director-assigned color; remote
selections are tinted and cursor lines carry short nick tags at their
right edge. Cursors published for another slot are not shown until that
slot is focused.

**Scan the LAN.** On a network with a Tompouce director, `/collab scan`
opens an interactive picker over nearby nodes with their name, endpoint and
fingerprint. Up/Down and PgUp/PgDn move, Enter fetches that node's room
list, and a second Enter joins the selected public lobby after the normal
consent prompt. Esc backs out. Private rooms show `invite required` and
refuse selection. `/collab scan <n>` and `/collab join <room-number>` remain
scriptable equivalents. For a private LAN room, the host runs
`/collab invite editor --link` and shares the printed `http://` link out of
band; the guest runs `/collab join <link>`. Alternatively the host uses
`--code` and the guest runs `/collab join-code <host:port> <code>` with the
passphrase. The link and code paths use plaintext `ws://`
on the LAN. Discovery uses mDNS first and a UDP fallback; dual-stack
announcements with the same fingerprint and port are flattened to one
node. It never carries room keys or invite secrets. Public lobbies are
plaintext. For a repeatable three-host check, use
[`scripts/collab-lan-tmux-qa.py`](../scripts/collab-lan-tmux-qa.py) and see
[`docs/collab-lan-testing.md`](collab-lan-testing.md).

**Resync.** If a slot's shared document exceeds its 50 ms CRDT budget,
the client quarantines that slot, shows `⚠resync` in the status line and
F9 slot list, and asks the director for a fresh snapshot from another
writer. The slot is read-only while it recovers. The marker clears and
the editor reloads when the snapshot applies. Local text that had
not reached a peer is lost in this build.

**Save and restore.** While you are in a Jam room, `state.json` autosave is
skipped. Export room code explicitly with `/collab save PATH`; the song
file is marked `collab_origin`, and loading it later logs a warning that it
contains room-authored code. MCP session saves made while joined are
marked the same way.

**Safety and limits.** An invite secret is equivalent to a link: anyone
holding it can join until revoked, expired or exhausted. Links that reach
chat history or logs should be treated as leaked; revoke the invite and
rotate the room key. This build still has no automatic owner succession,
no browser audio client and no forward secrecy for past content.

## What it proves

Both machines evaluate the same shared program at the same shared room
instant. After output-latency trim (`/collab latency`), cycle-boundary
transients rendered on the two machines coincide within 5 ms. That number
has two independent halves; the procedure checks both:

- clock agreement: both filters estimate the same director time `S(m)`
  (read it in `/collab status`, no recording needed);
- audio-path agreement: each machine's `S(c)` maps onto its real sound
  card output identically (needs the recording below; this is what the
  trim absorbs).

## Prerequisites

- Both machines run the same tompouce commit, built with collab support
  (needs libcurl 8.11+ with WebSocket support).
- A reachable director: the public Bakery server or a local
  `tompouce-director` both machines can open a WebSocket to. LAN is best;
  anything with stable sub-20 ms jitter works.
- A stereo line-in recorder both machines can feed at once: a USB audio
  interface, field recorder, or second sound card, plus two 3.5 mm cables
  (each machine's headphone/line out into the recorder). Fallback: both
  machines in one room and a single microphone exactly equidistant from
  both speakers (±30 cm ≈ ±1 ms); the mic hears both clicks in one track.
- 60 seconds of quiet per take.

## 1. Join one room and settle

One machine hosts (`/collab host` prints `hosting <room>` plus the
"share the room id plus the key out of band" reminder). The other joins
with the invite link (`/collab join <link>`) or room id plus key
(`/collab join <room-id> <64-hex-key>`).

Wait for both status bars to show the room clock segment as `⇄ ±ε`
(e.g. `JAM:0 ⇄ ±55µs`), not `…` (still syncing, no fit yet) and not `⚠`
(epsilon past 25 ms or drift past 200 ppm: the path is too asymmetric
or jittery for a 5 ms claim; fix the network first).

Record the baseline on each machine with `/collab status`:

```text
Jam: clock eps 0.1ms drift +3ppm
Jam: max delay 1ms
Jam: audio rho 1.0000000
```

`eps` is the clock-fit uncertainty, `drift` is the fitted rate error,
`max delay` is the director's largest one-way delay estimate across members,
rounded up to a whole millisecond for activation lead, and `audio rho` is
the audio-to-monotonic rate. The
absolute room-local offset is not shown: it includes each host's monotonic
boot origin and says nothing about sync quality. What good looks like on a
LAN: epsilon a few hundred microseconds, drift well under 200 ppm,
`audio rho` within a few ppm of exactly 1. The F4 state pane shows the same
metrics on one line starting with `jam clock`, or `jam clock syncing…`
before the first fit. Leave the tempo at its default while measuring.

## 2. Play the click pattern

The room owner evaluates one transient per cycle start in the shared
slot 0, so both machines render identical content:

```text
$: note("c6 ~ ~ ~").s("sine").gain(.8)
```

Activation takes about a third to half a second on a LAN (the room lead
is 250 ms floor plus measured delay plus a 350 ms compile allowance,
capped at 1 s). A member slower than the lead activates late instead of
stalling the room and reports it: `Jam: peer applied eval #N M ms
late`. If you see late-by messages, the room is too slow for live
evals; do not measure alignment off that take.

## 3. Capture one stereo take

Pan is not per-machine in a shared room, so keep the machines
identifiable by channel, not by sound: machine A feeds the recorder's
left input, machine B the right input. Record at least 60 seconds of
the click pattern (about 30 transients at the default tempo):

```sh
pw-record --target <monitor-or-line-in> take.wav
```

Use the monitor source of the sink tompouce plays to for loopback, or
the line-in ports for the two-machine capture. (`arecord -D <device>
-f cd take.wav` works where PipeWire is absent.) Keep desktop
notifications and other audio off the recorded inputs.

## 4. Measure the per-cycle offset

Open the take in Audacity (or any sample editor). Zoom to single
samples at 44.1/48 kHz (≈0.02 ms per sample, far below the budget).
For each cycle's transient pair, read the onset of the left channel
`t_L` and of the right channel `t_R` (first sustained deviation from
silence, same criterion both channels) and note `t_R − t_L`. The
median over all cycles of the take is the misalignment; the sign tells
which machine lags (positive: B lags A).

Criterion: **median |offset| ≤ 5 ms.**

If the two clicks are visually a single transient, the machines are
aligned; a visible flam is the misalignment in milliseconds.

## 5. Trim and re-measure

The trim absorbs output latency no API reports (DACs, Bluetooth, USB
buffering). On the lagging machine only:

```text
/collab latency +12
```

`/collab latency` alone prints the current accounting, e.g.
`Jam: output latency 32.0ms (backend 20.0ms + trim +12ms)`.
The trim is bounded to ±500 ms, persists per output backend, and shifts
that machine's schedule earlier (positive trim plays earlier). Move it
by the measured median, re-record, and confirm the median is back
inside 5 ms. Iterate at most twice; if the number wanders instead of
converging, the path is unstable (see below) and the take does not
count.

## 6. Troubleshooting

- `…` never becomes `⇄`: no fit yet. Wait for the 16-ping join burst
  plus a few 2 s cadence rounds. Check the director is reachable and
  the room shows both members in `/collab status` (`Jam: member …`).
- `⚠` or epsilon in the tens of milliseconds: asymmetric or jittery
  route. Delay asymmetry biases each estimate by up to half the
  asymmetry (documented in §8.7); nothing in the client can remove it.
  Use a cleaner link.
- `collab: re-anchored by ±N ms` in the console: normal on tempo and
  program changes (the window re-anchors at the next integer cycle).
  The line is throttled to one per 10 s with a suppressed count, so a
  steady heartbeat of them is the flap signal, not the flood. Totals
  live in F4 and `/collab status` (`window re-anchors`); they are
  scoped to the current room membership and reset on join/leave, so a
  large `last` value from a room switch does not linger into the next
  room. Repeated re-anchors on a steady room mean the audio fit or the
  network fit is flapping; capture `/collab status` on both sides.
- `Jam: peer applied eval #N M ms late`: that member compiled slower
  than the room lead. Slow first compiles (cold caches) are normal once;
  repeated lates invalidate the take.
- `jam clock syncing…` in F4: same as `…` above.

## Results log

Three-host smoke on 2026-12-06 (`1b9dbc4`, local + ceres + mercury):

- LAN lobby and private room: epsilon 0.2–0.6 ms, drift within 5 ppm,
  maximum delay 1.0 ms, zero re-anchors; owner and guest evaluations
  applied on all three clients.
- Bakery lobby and private room: epsilon 1.4–4.6 ms, drift within 19 ppm,
  maximum delay 2–3 ms, zero re-anchors; owner and guest evaluations
  applied on all three clients.

## VERIFY results

Recorded 2026-12-07 against the current tree and the local dependency set.
The source list is Appendix B of `docs/multiplayer.md`.

| Item | Result | Evidence |
|---|---|---|
| V1 Ctrl+G / Ctrl+K / vi `gs` unbound | verified by source audit | No `case 7`/`case 11` handlers in `src/tui.c`; `vi.prefix=='g'` accepts only `gg`/`gj`/`gk` (`src/tui_vi.h`). |
| V2 backend latency APIs | verified on this host | `audio_output_latency_seconds()` compiles and links against the installed headers: PipeWire 1.6.12 (`pw_stream_get_time_n`, `pw_time.delay`/`rate`), PulseAudio 17.0 (`pa_stream_get_latency`), PortAudio 19.7 (`PaStreamInfo.outputLatency`) and OpenAL 1.25.2 (buffer queue queries). Real TUI streams measured PipeWire 2.7 ms, PortAudio ALSA 23.2 ms, PortAudio JACK 0.0 ms and OpenAL 11.6 ms. PulseAudio reported 20.0 ms, the documented fallback, because this host returned no usable Pulse timing; that is the intended unknown-latency path. These are device-reported values, not an independent physical loopback. |
| V3 Strudel `rand`/`perlin` determinism | verified, wording corrected | `.reference/strudel/packages/core/signal.mjs`: `rand` is `signal(getRandsAtTime(t,…))` and `perlin` is `signal(_perlin(t,…))`; both are deterministic functions of time, not a hidden cycle seed. |
| V4 lib0 QuickJS globals | verified | `js/node_modules/lib0/random.js` uses `crypto.getRandomValues`; `string.js` uses `TextEncoder`/`TextDecoder`. `js/collab.mjs` supplies the shim and `js/text-encoding.mjs`; `collab_doc` loads the bundle in QuickJS. |
| V5 Yjs state-vector/merge APIs | verified | Installed Yjs 13.6.33 exports `encodeStateVectorFromUpdate` and `mergeUpdates`; `js/collab.mjs` uses them and the document tests pass. |
| V6 yffi panic boundary | not revisited | §9.1 uses Yjs in QuickJS, not yffi/y-crdt. |
| V7 Flok protocol details | verified | `.reference/flok` at `b60608d`; the published `flok-server` 1.3.0 plus browser peer passes `tests/test_collab_flok_real.py` and the TUI acceptance. |
| V8 installer lock files | verified | `scripts/install.py` `RUNTIME_FILES` includes `scripts/banks.lock.json` and `scripts/gm-webaudiofont.lock.json`. |
| V9 source-build libcurl WebSocket check | verified | `CMakeLists.txt` checks the libcurl 8.11.0 floor. `src/collab_transport.c` checks the runtime version and WebSocket support. Local Collab tests ran with libcurl 8.23.0. |
| V10 | retired | Standalone director deployment uses the source build in `docs/multiplayer.md` §18.2. |
| V11 composite compile benchmark | verified | `bench-collab-compile` measures the remote-profile QuickJS composite on an AMD Ryzen 7 5800X3D (2026-12-07), five samples per size after warm-up. Worst p95 across three runs: 1 slot 68.4 ms, 4 slots 73.6 ms, 8 slots 79.8 ms, 16 slots 95.1 ms. The 350 ms `eval_compile_allowance_ms` budget leaves ~3.7× headroom; compile is outside the audio callback. Re-run on target hardware before changing the budget. |
| V12 libsodium 1.0.20 floor | verified; floor retained | Every used `crypto_*`/`sodium_*` symbol is present in the 1.0.16 headers, so the floor is not a symbol-availability requirement. It is retained because 1.0.20 carries the security fix making `crypto_core_ed25519_is_valid_point()` reject small-order points; the director uses that function for owner-key validation (`director/web_api.c`). Local libsodium 1.0.22 compiles and all Collab tests pass. |
| V13 libwebsockets / cert reload | verified with a no-HTTP/2 build | Built libwebsockets 4.5.8 with `-DLWS_WITH_HTTP2=OFF`; its `lws_config.h` has `/* #undef LWS_WITH_HTTP2 */` and `pkg-config` reports 4.5.8. Tompouce configured with `-DTOMPOUCE_REQUIRE_LWS_NO_HTTP2=ON` and `director_tls` passed against that director, including the live-session certificate reload. The installed distro 4.5.8 defines `LWS_WITH_HTTP2` and is rejected by the guard; production must use the no-HTTP/2 build. |
| V14 relayd front door and proxy logs | verified after the Salt fix | `scripts/relayd-staging-check.py --url https://bakery.andrath.nl --quota` passed on 2026-12-07: TLS 1.3, TLS 1.2 refusal, one HSTS/CSP, jam/owner CSP, aggregate-only health/metrics, `/v1` WebSocket 101 and `/v1/pow` 429 after 29 requests. The 2026-12-08 castor audit found `log style forwarded` in httpd; after the Salt change (default server `no log`, `listen.conf` `log style connection`), port-80 and HTTPS canaries were absent from `/var/www/logs/access.log` and relayd syslog, with zero `Referer`. Two pre-fix room-id entries remain in the current access log until rotation. |
| V15 QR licence/pinning | verified | `web-collab/package.json` pins `qrcode-generator` 2.0.4 (MIT); the committed `web-collab/dist/licenses.txt` carries the notice. |
| V16 AppImage libcurl WebSocket support | verified | Built `tompouce-x86_64.AppImage` from the current tree; it bundles `usr/lib/libcurl.so.4.8.0` reporting 8.23.0 (above the 8.11 floor), with `Sec-WebSocket-*` strings present. Running `tests/test_collab_transport` with the AppImage's `usr/lib` first on `LD_LIBRARY_PATH` passed (`collab transport ok`), so the packaged client's libcurl opens a real loopback WebSocket. |
| V17 `x-scheme-handler/tompouce` | verified | `scripts/install.py`, `scripts/build-appimage.sh` and `packaging/aur/tompouce/tompouce.desktop` all register the scheme. |
| V18 `web/build.mjs` reuse | verified | `web-collab/build.mjs` uses esbuild, a committed `dist/`, and the generated license file. |

Record each two-machine attempt (commit, link, numbers) here:

| date | A (host) | B | commit | link | eps A/B | drift A/B | median offset | trim | pass |
|------|----------|---|--------|------|---------|------------|---------------|------|------|
|      |          |   |        |      |         |            |               |      |      |
