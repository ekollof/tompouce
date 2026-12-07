# TODO

Active work only. Completed work and measurement details are preserved in the
[preparation/parity archive](docs/archive/preparation-parity-roadmap.md) and
[earlier history](docs/archive/todo-history.md). Current behavior and coverage
live in [JavaScript/native audio](docs/javascript.md),
[audio comparisons](docs/audio-comparison.md),
[parity bounds](docs/parity-bounds.md) and
[architecture](docs/architecture.md). Follow [AGENTS.md](AGENTS.md) for security,
verification, installation and upstream terminal constraints.

## Visual performance

- [x] Per-pattern `analyze`/`fft` controls. Native events now carry
      `analyze(id)` and the `fft` exponent (default 8), replay them through
      `FX(...)`, and feed up to 32 bounded analyser taps with generation tags.
      `fftSize` follows Superdough's `2 ** (fft + 5)` mapping, capped by the
      4096-sample ring; `music_audio_spectrum` selects the tap with `id`
      (0 = master) and computes the FFT in the MCP thread, never the audio
      callback. `test_javascript` covers direct, `_scope()` and nested/outer
      values; `test_audio`/`test_audio_sanitize` cover tap energy, FFT sizes,
      generation replacement, staged blocks and unchanged PCM;
      `test_mcp_security` bounds the `id` argument and response.
- [x] Native `analyze` control warning. `warn_unknown_controls` treated
      `analyze` and `fft` as unknown even though `audio_event_values` and
      `FX_OP_ANALYZE`/`FX_OP_FFT` handle them. Both are now in the known
      event-control list; `test_analyser_controls_do_not_warn` schedules a
      pattern and checks the console ring, while `test_javascript`/`test_audio`
      keep the event fields and analyser taps unchanged.
- [x] Hydra learn-page examples. The browser page now bundles the pinned
      Strudel pattern packages for `H(pattern)`, resolves function-valued Hydra
      parameters per frame, maps `o0`–`o3` to previous-frame feedback, feeds
      `detectAudio`'s `a.fft` from a bounded master-mix `music_audio_spectrum`
      tool, attaches a Strudel-style scope canvas as `s0` for `feedStrudel`,
      and renders on `requestAnimationFrame` while analysis stays at 8 Hz.
      `hydra_webgl` runs the four `strudel.cc/learn/hydra/` examples; the
      terminal runtime's inert placeholders are unchanged, and
      `test_javascript` evaluates each example's musical branches.
- [x] `/hydra` command: a separate loopback visualizer is now implemented and
      independent of F12 — `/hydra` / `/hydra stop` spawn a browser tab through
      the companion helper with a private token, Host/Origin checks, read-only
      `music_audio_scope`, `music_audio_spectrum` and `music_get_code` MCP tools
      (bounded 16–192 sample waveform, 64-band master FFT while `detectAudio`
      is enabled, polled at 8 Hz) and a parent-pid session guard. `tests/test_companion.py`
      covers the tool allowlist and auth. `web/hydra.js` renders through WebGL: generators
      (`osc`, `shape`, `solid`, `noise`, `voronoi`, `gradient`, `src`, `prev`),
      coordinate and color effects (`rotate`, `scale`, `pixelate`, `posterize`,
      `shift`, `repeat`, `repeatX/Y`, `kaleid`, `scroll`, `scrollX/Y`,
      `invert`, `contrast`, `brightness`, `luma`, `thresh`, `color`, `saturate`,
      `hue`, `colorama`, `r/g/b/a`, `sum`), binary and coordinate modulators
      (`modulate`, `modulateRepeat/X/Y`, `modulateKaleid`, `modulateScrollX/Y`,
      `modulateScale`, `modulatePixelate`, `modulateRotate`, `modulateHue`,
      `blend`, `add`, `sub`, `mult`, `diff`, `layer`, `mask`) through a bounded
      ping-pong pool with previous-frame feedback. `s0`–`s3` support bounded
      camera/screen streams, images, videos and MediaStreams; `src` keeps the
      audio scope path; `setResolution` and `hush` are available. The page
      switches from its 2D fallback to the WebGL stage only while a custom
      graph is set. `hydra_webgl` is a headless Chromium smoke test for
      generator output, the full effect set, feedback, owned canvas-backed
      camera/screen stubs, image sources, resolution changes, source-driven
      graph switching, the code overlay and the four learn-page examples. The scope tool includes the
      accepted source's `generation`, and
      the page drops stale frames when it changes. The page reads source
      through `music_get_code`, evaluates visual calls with inert musical
      stubs, and overlays the code. Custom `setFunction` GLSL and
      patchbay stream names stay outside the bounded backend.

### Optional: Hydra stage in the terminal

Keep `/hydra` as the browser fallback. A Kitty stage is an extra display for
the same bounded graph, not a second Hydra. Custom `setFunction` GLSL,
patchbay streams, camera and screen capture stay on the browser path.

- [ ] Choose the switch. Probe Kitty graphics and a usable offscreen GL
      context. Use the stage when both exist; otherwise open the current
      loopback tab. `/hydra browser` forces the tab and `/hydra stop` still
      tears the active display down. Say which path started, once, on the
      console.
- [ ] Place one stage behind the editor, not in the inline-widget strip.
      Those images stay capped at 768×128. Give the stage its own id, size
      and fps cap: one double-buffered RGBA frame at about 640×360 and
      20–30 fps, uploaded from the UI thread with the existing hidden-then-
      place Kitty sequence. Negative z-index. Paint the editor panes with
      opaque backgrounds so text, cursor and selection stay readable, and
      leave the stage cells at the terminal default background so the image
      shows through. Do not draw the editor into the bitmap.
- [ ] Render in a helper process, on the `csound_host` confinement pattern.
      EGL/GBM, or OSMesa when that is all the machine has. Reuse
      `web/hydra.js` and its ping-pong limits; do not fork a second shader
      set. The helper receives the same read-only scope, spectrum and source
      the page polls, and it drops a stale `generation`. No user JavaScript
      in the engine process, the audio callback, or the Kitty upload. Remote
      source still requires the existing per-user Hydra consent. The helper
      gets no companion token, no camera, no screen capture and no general
      filesystem. If it fails to start, exits, or stops producing frames,
      say so and fall back to the browser tab.
- [ ] Bound the frame path. Reject oversized or short buffers before upload.
      Skip a frame when the stage is hidden, the terminal has no graphics,
      or the previous upload is still in flight. Delete the placement on
      `/hydra stop` and on shutdown. A full-HD 60 fps upload is out of scope.
- [ ] Test the helper without a visible browser and without a camera. One
      generator frame and one `prev` feedback frame against a fixture, a
      rejected oversized frame, cleanup after helper exit, and fallback when
      the graphics probe fails. Keep `hydra_webgl` as the browser gate,
      including the four learn-page examples.

## Plugin hosting

LV2 instruments/effects first, headless (generic parameter sliders, no
`suil`/X11 editor embedding in the terminal UI). Run plugin DSP in a confined
worker process on the `csound_host` pattern: arbitrary plugin code never runs
in the engine process, preparation stays outside the audio callback, and
notices/attribution are preserved per plugin license.

In-between, use Carla instead of building format support: it already hosts
LADSPA/DSSI/LV2/VST2/VST3/SF2/SFZ plus Wine bridges (GPL-2.0-or-later, so no
license blocker), driven over JACK + MIDI CC + OSC with no engine changes.

- [x] Document the zero-code path: Tompouce's default PipeWire out into a Carla
      patchbay (via `pw-jack` or native JACK) hosting anything, including Wine
      VSTs, manual patching with `pw-link`, no pattern params.
      See [external plugin hosting](docs/plugin-hosting.md).
- [x] Verify the zero-code path on a configured box and record latency notes:
      a real Carla project with the bundled LV2 gain plugin was generated via
      Carla's Python API and run headless. A bug in the `out` control was found
      and fixed: WirePlumber ignored `target.object` for the JACK-bridged DSP
      node, so named streams linked to the default sink; explicit PipeWire
      links now connect `tompouce-named` to the target's audio input ports.
      Verified with `pw-link -l` (only Carla input links) and `pw-record` from
      the plugin output (peak 28006, RMS 73.26, non-silent). Realtime is
      configured (rtkit active, `realtime` group, rtprio 98, memlock unlimited).
      A relative MIDI-to-audio onset latency was later measured through a Carla
      SF2 synth with the isolated daemon and one owned PipeWire capture: median
      4.308 ms (18 pairs) and 4.354 ms (13 pairs) in two clean runs. This bounds
      the added delay of MIDI output, the JACK bridge and the synth against the
      local audio path; it is not absolute device latency. Repeatable with
      `scripts/midi-latency-qa.py` (diagnostic, not a ctest gate). See
      [measured latency](docs/plugin-hosting.md#measured-midi-to-audio-latency).
- [x] `out` control for named PipeWire targets (exact node-name match):
      `s('saw').out('carla')` routes voices to a per-name stream (up to four,
      from the `TOMPOUCE_OUTPUT_NAMES` allowlist) with one shared render pass;
      unknown names warn once and use the default stream. Candidates are
      logged at startup and the default bus stays byte-identical. Named streams
      carry dry voices only, bypassing shared effects. See
      [named output targets](docs/plugin-hosting.md#named-output-targets-out).
      Sources (capture) stay out of scope until an input path exists.
- [x] Drive a managed Carla instance from patterns. `Pattern.carla(project,
      target)` resolves a bounded `.carxp` under `$TOMPOUCE_CARLA_ROOT` /
      `$XDG_CONFIG_HOME/tompouce/carla`, validates it without loading plugin
      code in the engine, and starts one owned Carla process per project and
      target. A background thread waits for the project node, links the existing
      ALSA MIDI output exposed as `Midi-Bridge:<client>:out (capture)` to
      `<target>:events-in`, and never stalls the audio callback. `.midi()`
      patterns then send notes and controllers through the normal MIDI path.
      Instances stop on transport stop and engine shutdown. `test_carla_host`
      covers bounds, reuse and fake-process lifecycle; `test_managed_carla.py`
      generates a real SF2 project, verifies the ready/link state, captures
      non-silent output (peak 6614, RMS 740) and confirms `carla=1/1` becomes
      `carla=0/0` with no node left after stop.
- [x] Browse and select LV2 plugins in the F6 sound browser. A bounded
      `lv2 plugins` category uses the metadata-only catalog, shows declared
      control counts plus `[instrument]`/`[effect]` markers, and inserts a
      quoted `s("lv2:<uri>")` snippet (with `note("c4").` for instruments)
      without loading plugin code in the engine. The catalog is scanned lazily
      and cached. `test_lv2` checks catalog rows and snippets; the PTY sound
      browser test selects the MIDI fixture and verifies the inserted code.
- [x] LV2 discovery via `lilv` (optional build dependency, auto-detected): scan
      LV2_PATH including the user dir, allowlist audio/MIDI port classes and
      refuse non-`file://` binaries, traversal and remote/executable metadata.
      `test_lv2` covers the bounded catalog (210 audio plugins on this box).
- [x] LV2 instantiation in a confined worker (`src/lv2_worker.c`): plugin code
      runs in a forked child with fixed limits and a minimal feature set; the
      engine only sends bounded stereo PCM blocks and control values. Tests
      cover confinement, gain control, PCM and dead/missing plugin failures.
- [x] LV2 audio plumbing into the engine: `s('lv2:<uri>')` is prepared off the
      audio callback through the confined worker (bounded 4 s render) and stored
      as an owned playback sample; `test_lv2_worker` covers the engine path.
      Worker crash/missing-plugin failures are covered. `test_lv2_worker` also
      checks a pinned native PCM hash (FNV over the 13,231-frame gain render at
      44.1 kHz), the deterministic reference gate for the default plugin; an
      env-selected plugin skips the hash. Web compare gates are inapplicable
      because LV2 plugins have no strudel.cc counterpart.
- [x] Timed LV2 MIDI dispatch in the worker model. Up to 16 bounded 1-3 byte
      note on/off/CC events are carried per 512-frame block with a frame offset
      (offsets beyond the processed block are clamped to its last frame) and
      inserted in time order into the plugin's atom sequence. Note/CC events
      are staged with `lv2_worker_send_midi_at`; the existing offset-0 helper
      remains. `s('lv2:<uri>')` now sends a note-on at the note onset, a note-off
      at the event duration, and CC 74 derived from a resolved low-pass cutoff;
      effects without an atom input ignore them, so the default gain fixture's
      pinned hash is unchanged. A self-contained
      `urn:tompouce:test:midi-synth` fixture renders a deterministic saw whose
      frequency follows the MIDI note, amplitude follows velocity, and CC
      scales the output, so the worker and engine paths are tested without
      external plugins. `test_lv2_worker` covers sample-accurate offsets,
      note-off, CC, event-queue bounds, engine note/cutoff dispatch and the
      sanitized worker (`TOMPOUCE_LV2_WORKER_SANITIZE=1`).
- [x] Scheduler-owned live LV2 instruments (`src/live_lv2.c`). `s('lv2:<uri>')`
      starts one confined worker and bounded render thread per instrument URI
      (at most eight, never reused) when the plugin reports atom MIDI input and
      no audio input. Note-on, CC 74 from the resolved low-pass cutoff, and
      note-off at the event duration are queued at absolute audio times; the
      render thread sends them and fills a bounded stereo sample ring. The
      audio callback only reads the ring into the master bus, with no IPC or
      allocation. The offline owned-sample path remains for effects and plugins
      without MIDI. `test_live_lv2` covers the ring, note/CC timing, silence
      after note-off, the bounded event queue, invalid arguments and shutdown;
      the sanitized worker passes with `TOMPOUCE_LV2_WORKER_SANITIZE=1`. A
      headless engine run measured `voices=0` and peak 0.504 for the fixture,
      and cutoff 20 (CC 74=0) silenced it.
- [x] Mid-note LV2 control-port changes. The worker captures bounded input
      control metadata (port index, display name, declared min/max/default) at
      startup; `live_lv2_control` resolves names case-insensitively, clamps to
      the declared range and queues timed updates for the render thread, which
      applies them with `lv2_worker_set_control` before the next block.
      `Pattern.lv2param(name, value)` attaches the value to the event (a
      slider or any pattern works); a pattern with no note becomes a
      control-only event, so a separate long note keeps sounding while the
      parameter changes. `test_live_lv2` covers the metadata, a mid-note Gain
      change and the bounded control queue under the sanitized worker;
      `test_lv2_worker` checks the worker metadata. A headless engine run
      measured a long note's scope RMS 0.291 and peak 0.502, and with
      `.lv2param('Gain', .25)` RMS 0.071 and peak 0.126, with `voices=0` and no
      gaps.
- [x] Installed LV2 presets that declare control-port values. The worker
      resolves `pset:Preset` resources linked from the bundle manifest, loads a
      preset by URI or display label, applies declared `pset:hasPort` values and
      reports updated control metadata back to the slot. `Pattern.lv2preset()`
      emits a control-only event when it has no note, so a held note keeps
      sounding. `test_lv2_worker` checks label and URI loading plus a sound-level
      change; `test_live_lv2` changes a preset mid-note under the sanitized
      worker. A headless engine run measured RMS 0.294 for a long note and 0.074
      with `.lv2preset('Quiet')`, with `voices=0`.
- [x] Arbitrary LV2 state-file restore with control mapping. `Pattern.lv2state`
      resolves a bounded relative path under `$XDG_CONFIG_HOME/tompouce/lv2-state`
      (or `$TOMPOUCE_LV2_STATE`), rejects traversal and symlinks escaping that
      root, and limits regular files to 256 KiB. The confined worker parses the
      file with `lilv_state_new_from_file`, verifies `lv2:appliesTo`, restores
      plugin `state:state` properties through `lilv_state_restore`, and maps
      declared `lv2:port` values to the cached control metadata and sliders.
      A property-only fixture state changes the sound without any port value; a
      combined state also updates Gain. `test_lv2_worker` covers properties,
      port mapping, wrong-plugin, traversal and missing-file rejection;
      `test_live_lv2` applies states mid-note under the sanitized worker. A
      headless engine run measured scope RMS 0.035 for the combined state and
      0.074 for the property-only state, with `voices=0` and no gaps. Live slots
      persist for the session (bounded at eight), receive all-notes-off when
      playback stops, and rely on the render thread for best-effort latency;
      per-plugin crash isolation does not take down playback. Discovery reads
      control-port metadata for all safe plugins — 3155 ports across 219 plugins
      on this box.
- [x] Native LV2/Carla control warning cleanup. `lv2preset`, `lv2state`,
      `carlaProject`, `carlaTarget` and the `lv2param_*` prefix are valid event
      controls rather than unknown fields. `warn_unknown_controls` now accepts
      them, and `test_audio` schedules each form and checks the console ring
      for `control '...' is not implemented`.
- [x] One instrument and one effect behind pinned reference gates, plus
      failure tests (missing/broken plugin, dead worker, preset rejection) and
      sanitizer coverage of the host glue. The instrument side has a pinned
      offline PCM hash for the LSP oscillator (13231 frames, deterministic
      across runs), the gain effect has its engine-path hash, and control-port
      rejection (invalid index, non-finite value) is tested alongside the
      missing-plugin and dead-worker cases. The self-contained
      `tests/fixtures/lv2-test` gain fixture now pins its own engine-path hash
      and runs under ASan/UBSan (`test-sanitize`), including worker plugin
      instantiation and PCM processing. External MIDI/instrument fixtures skip
      when those plugins are unavailable; the owned gain fixture does not.
- [x] Document supported classes, the no-UI ceiling, per-user plugin setup
      (licenses/installs stay with the user) and the rtkit/Wine notes.
      See [external plugin hosting](docs/plugin-hosting.md#supported-classes-and-the-ui-ceiling).

VST3 is optional and strictly after LV2: it needs the GPLv3 SDK vendored
under `thirdparty/` with notices intact plus a C++ bridge for the COM-style
API, on top of the same worker model. VST2 is out (deprecated, hostile
licensing). Wine-bridged plugins (yabridge) need a VST3 host first and stay
user-side (per-user prefixes, licenses and realtime setup such as
rtkit/wine-rt cannot be regression-tested here); measure round-trip
MIDI-to-audio latency under load on a configured box before claiming
live-coding suitability.

## Remaining REPL parity work

Use independent web comparisons and explicit acceptance criteria for each gap.
Preserve thresholds, historical fixtures and execution budgets; completed gates
and measured divergences are recorded in the archive.

- [x] Close the Bakery query-budget gap with an opt-in worker: all nine initial
      event differences match the saved 2026-10-27 REPL events, including
      coastline (78185), and the full corpus now matches all 42 compositions.
      The two songs that exceed 200 ms on QuickJS (IDs 13587 and 78179) run at
      139/140 ms compile-stage medians with the opt-in native V8 worker (Node:
      128/129 ms), with 398/398 events each in the full comparison. QuickJS
      remains the default and still fails those two gates; the gap is closed by
      `TOMPOUCE_QUERY_BACKEND=native`, not by changing the budget or a baseline.
      Native fraction clones, span/hap fast paths and C-sampled triangle
      fastcat controls remain for the default backend; the attribution pass
      (see [where the time goes](docs/audio-comparison.md#where-the-remaining-query-time-goes))
      shows the residual is per-hap JavaScript call depth (~0.47–0.49 ms per
      hap, ~38 value transforms, 21 span transforms, 58 context copies and 18
      context merges), with native host crossings around 10 ms total. Do not
      repeat allocation or single-operation micro-optimizations there. Use
      `scripts/profile-pattern-query.mjs` or the non-gating
      `cmake --build build --target profile-bakery-query` for repeatable probes.
      The Hydra example can evaluate musical branches through inert visual
      placeholders; actual graphics stay with the separate `/hydra` item. See
      [Bakery corpus results](docs/audio-comparison.md#bakery-composition-corpus)
      and the [native V8 prototype](docs/v8-assessment.md#native-embedded-v8-worker-prototype-2026-11-20).

- [x] Optional target: migrate from QuickJS to standalone embedded V8 through a
      confined C++ query worker, without a Node.js runtime dependency. Node-based
      probes remain diagnostics only. Keep QuickJS available during migration;
      replacing it is conditional on the integration and parity gates below.
      The [suitability assessment](docs/v8-assessment.md) finds 41 Bakery event
      matches and substantial scheduling headroom, but no production host/IPC
      integration is implemented. A transport spike measured worker
      spawn+bootstrap+compile at 72–107 ms and a warm 50 ms window round-trip at
      7.8 ms median (8.9 ms in-process), so a separate process fits the budgets
      as long as compilation stays off the audio path. The transport prototype
      exists in `src/js_worker.c` + `scripts/query-worker.mjs` with parity and
      failure gates (`tests/test_js_worker.c`); a standalone V8 embedder is now
      built by the AUR recipe in `packaging/aur/libv8/` (see below).
      `TOMPOUCE_QUERY_BACKEND=node|v8` delegates queries for plain musical
      programs; visuals, prebakes, Csound, live sliders and `midin` readers
      stay on QuickJS, one shared worker follows the newest compatible source,
      and a failed worker falls back to the retained QuickJS evaluation. Each
      evaluation carries a compile serial so re-evaluating identical source
      starts fresh worker state.
      The confined startup prebake is now forwarded in the compile frame and
      tested, and the worker now rebuilds
      its VM context per compile to match QuickJS's fresh-evaluation semantics
      (a persistent-context `preCount` drift was found and fixed). Named
      `loadPrebake()` calls are now forwarded as a confined name→text table in
      the compile frame and are tested; the worker's prebake load window closes
      after evaluation like the host's. Live sliders are also forwarded (bind
      indices plus current values at compile, values on each query) and tested
      with a mid-session slider_set; slider programs now delegate. `midin` CC
      snapshots are forwarded per query (all nonzero CCs, bounded) and tested;
      `midikeys` still stays on QuickJS because it consumes a host event queue.
      Csound loads are now accepted by a bounded worker callback while the
      engine applies the real orchestra, and are tested for event parity.
      Visual programs now delegate too (scopeMask from the shared bundle,
      visual sites still configured in QuickJS) and are tested. All formerly
      excluded callback categories now have worker paths except `midikeys`.
      OOM behavior is covered (the worker reports a
      range error for an oversized allocation and stays alive); one-CPU
      `profile-prep-backend` held 3/4 with and without the worker, with two
      2.7 ms late burst reservations and no xruns — identical in both modes, so
      the worker is not the cause. Failed-evaluation retention is cross-checked:
      a rejected live evaluation keeps the last playable program delegating
      with identical events. Packaging is documented
      (the installer ships only the worker script, the engine sends its bundle
      over IPC, and Node's optional runtime notices are in NOTICE/README). The
      worker is confined (own group, parent-death signal, no-new-privs, fixed
      `RLIMIT_CORE`/`NOFILE`/`CPU`/`AS`, sanitized environment) and its limits
      are tested; `profile-prep-backend` with the backend enabled held all six
      real-backend gates in two consecutive runs (zero xruns, drops or
      overruns), with one earlier run showing a single 2.7 ms late reservation
      worth watching. A standalone from-source V8
      embedder build is now demonstrated with pinned V8 16.0.94 and an AUR
      `libv8` recipe: the opt-in native C++ worker (`-DWITH_V8=ON`,
      `TOMPOUCE_QUERY_BACKEND=native`) matched 42/42 Bakery compositions,
      including 398/398 events on both heavy songs, at 139/140 ms compile-stage
      medians (Node: 128/129 ms). QuickJS stays the default and the acceptance
      gates in [the assessment](docs/v8-assessment.md#native-embedded-v8-worker-prototype-2026-11-20)
      remain open. The default migration is now implemented: with no backend
      env the native worker is discovered beside the executable and used, with
      QuickJS as fallback and `TOMPOUCE_QUERY_BACKEND=quickjs` as explicit
      opt-out; `install.sh` builds and installs the worker when a `v8`
      pkg-config package is present. Hardening gates stay documented in the
      assessment. Preserve existing execution budgets and host behavior.

- [x] Extend Kabelsalat checks beyond the verified `audioin()` effect tails.
      Graph-source `fxr`, gain/shape/filter/pan and 128-frame onset/gate
      startup now have independent web comparisons. Nested `FX(...)` chains now
      have three gated cases (`fx-nested-lpf`, `-room`, `-delay`, correlation
      0.99999997, RMS ratio 1.00033): query-time materialization exposes
      bounded step descriptors; callable chains retain only the web chain's
      default 0.8 gain, while pattern filter/send/pan controls replay. Four `fx-`
      gates cover the graph/effect boundary: the web does not apply that chain
      gain to a `K()` graph source, so the native renderer skips it there
      (`fx-graph-source-lpf` 0.99999997/1.0003 and `fx-graph-out-channels`
      0.99999994/1.0004) while keeping it for `audioin()` worklet effects
      (`fx-worklet-effect-gain` and `fx-worklet-effect-tail`, both
      0.99999994/1.0004). See
      [Kabelsalat effect tails](docs/audio-comparison.md#kabelsalat-effect-tails-and-input-routing).
- [x] Extend shared-effect checks beyond the 24 send/orbit/fixed-IR/lifetime
      cases: two `shared-room-source-` gates cover a panned source
      (`.pan(.7)`, correlation 0.99999998) and a downward-stretched source
      (`.speed(.5)`, 0.999705) feeding the mono IR. Two `shared-room-kernel-`
      gates cover kernel-change automation (`.roomsize` and `.size` patterns),
      both at correlation 0.99999999. Two `shared-*-graph-source` gates connect
      a Kabelsalat graph source to the shared mono IR (0.999999998) and the
      shared delay (0.9999990).
- [x] Shared-effect source eviction and live reconnection. `test_audio` now
      renders a delayed source, fills the current-source pool so the source is
      moved to a retiring graph, and verifies its shared delay samples survive.
      A new source then reconnects to the same orbit while the tail is active;
      the tail remains audible after the dry onset ends. Changing the orbit
      delay time and feedback through preparation keeps the existing delay line
      and reads it at the new offset. A second regression sends a source through
      the fallback room network, evicts it, and verifies reverb tail energy after
      the retiring graph has stopped. These are callback-level PCM checks, not
      new browser captures.
- [x] Nested FX shared/filter/pan routing and live edits. Materialized
      `_fxSteps` now replay bounded `room`, `size`/`roomsize`, `dry`, `delay`,
      `delaytime`, `delayfeedback`, `lpf`/`lpa`/`lpd`/`lps`/`lpr`/`lpenv`/`lpq`,
      the corresponding high-pass and band-pass controls, `pan`, `coarse`,
      `ftype`, `shape`, `crush`, `distort`, `distortvol`, `distorttype`,
      `postgain`, `chorus`, `shapevol`, `phaser` and its rate/depth/center/sweep,
      `tremolo` and its depth/skew/phase/shape, the compressor/pcurve
      controls, FM index/ratio/envelope/wave and numbered `fmi` matrix
      entries, `ir`/`irspeed`/`irbegin`, and `roomfade`/`roomlp`/`roomdim`
      into the event. Outer controls win because the web applies them after
      `FX(...)`; a `K()` graph source still skips the whole chain.
      `test_javascript` checks nested routing, outer precedence and the graph
      boundary; `test_audio` triggers a delayed FX source, renders its shared
      tail, then starts a live room+filter+pan+coarse+shape+distort+chorus edit
      with FM/IR values on the same orbit and verifies the delay tail remains
      audible.
- [x] Match the current site's two FX argument forms. Pattern arguments
      (`FX(gain(.5), lpf(800), pan(.5), coarse(4), ...)`) carry serializable
      controls and replay on the event; callable arguments (`FX(x=>...)`) reach
      the site as empty objects and are ignored, so native now ignores their
      steps and keeps only the chain's default 0.8 gain. New `fx-pattern-`
      gain/lpf/pan/coarse gates pass at correlations 0.99999967+ with RMS
      ratios near 1.0003; the three `fx-nested-` callable cases pass at
      0.99999997/1.00033.
- [x] Fractional IR-rate parity. `convolution_resample_ir` reproduces the web
      `adjustLength` index math, including truncation and the negative-index
      path for rates below unity. `test_convolution_prepare` pins `.5/.75/2/
      -2/0/1`; new browser gates `shared-room-lifetime-rate-half` and
      `-rate-threequarter` measure correlations **0.99999999/0.99999998** at
      the unchanged 0.99 correlation and 0.85-1.15 RMS thresholds.
- [x] Shared-room source-unity diagnostic investigated. `.irspeed(.5)` with a
      unity source renders near-silence in both the deployed player (peak
      0.000305 versus 0.767 at IR speed 1) and native (0.00033). Mono-source,
      longer-clip/release, stereo-IR and dry probes isolate the residual to
      the browser's low-level IR-speed path, not source width or the IR kernel.
      The 1.8 s active window now passes at correlation **0.99029** and RMS
      ratio **1.12166** with the unchanged 0.99/0.85-1.15 thresholds; 1.9 s
      falls to 0.98975. The full 2 s window stays diagnostic at
      0.98935/1.12449 (RMS inside). Per-100 ms windows localize the residue to
      the near-silent IR-speed edges: 0-0.5 s 0.966-0.989 at RMS 1.24-1.13,
      0.5-1.6 s 0.989-0.997 at 1.08-1.13, and 1.7-2.0 s 0.944-0.986 at
      1.30-1.32. The absolute RMS error is 1.65e-5 at peaks below 3.3e-4, so
      only correlation misses, by 0.00065. `custom-ir-tail` (0.2 ms wet-only
      source) gates at **0.999999997/0.99997** over the full 2 s, with unity/
      double-speed variants at **1.0/0.99999** and **1.0/1.00003**. The old
      int16 0.99918/1.032 reading was mostly the 16-bit capture floor; the
      remaining uniform 0.9929 gap was the convolver calibration (native used
      the rounded 2012 draft 0.00125, current Blink uses 10^(-58*0.05)).
      The harness now captures the main render as
      float32 (`float32: true`), and the original .03 full 2 s window gates at
      **0.999996/0.99916** without changing thresholds; the int16
      capture measured 0.98935. The same path at gain 1 also gates on int16
      at **0.999988/1.0030**. The residual was calibration plus the 16-bit
      capture floor, not a room-send envelope. The 1.8 s active window remains gated at 0.99029.
- [x] Seeded Arpoon opening gate. The previously diagnostic random-room
      `arpoon-opening` case now uses the shared `0xc0ffee` generated-room seed
      and passes at correlation **0.99986** and RMS ratio **1.0030** with the
      unchanged 0.99/0.85-1.15 thresholds. Unseeded multi-room sequences remain
      diagnostic because of the browser's incidental chain-ID draw.
- [x] Deterministic fractional switch gates. Generated-room IRs are produced
      asynchronously, so the offline render previously captured the dry source
      only and was zero between haps. The harness's `awaitRooms` option waits
      for every convolver in the main context to receive its buffer before
      `startRendering`; with it the full 2 s `pcm-onset-fractional-roomswitch`
      window gates at **0.998397/0.99724**. The first and second rooms also
      gate at **0.99935/0.98384** and **0.99556/1.01511** (windowStart 1.137 s)
      with the unchanged thresholds. Suppressing `AudioNode.disconnect` did not
      help; the truncation was IR readiness, not node release.
- [x] Generic `.lfo()` gain, cutoff, source-frequency and pan paths. Voice
      targets (gain, source Hz, sample cents, pan) follow the deployed
      `lfo-processor` math (defaults `rate=1 depth=1 dcoffset=-.5` triangle
      `skew=.5 curve=1`, depth scaled by the target value, `sync` as
      cycles-per-second multiples, output clamped to `[20-base, 24000-base]`
      for audio-rate frequency targets at or above 30 Hz, absolute-start
      phase). A bare `.lfo()` targets the control immediately before it, so
      `s("saw").lfo().lpf(800)` is a source-frequency LFO: native renders the
      tutorial vibrato (zero-crossing contour tracks the deployed sweep, e.g.
      35/55/65/80/90/90/80/65/50/40 Hz per 100 ms against
      35/55/65/75/95/90/80/65/55/35 Hz). Sample voices use the deployed
      detune fallback (cents, base 1): gain LFO gates at **0.995/0.99** and
      the cents path at **1.0/1.0002** (`lfo-sample-gain`,
      `lfo-sample-detune`). Pan requires explicit `.pan()` (as upstream
      requires the pan node) and recomputes the equal-power StereoPanner
      split every sample; it gates at **0.99977/1.0003** (`lfo-pan`).
      Voices with active voice slots bypass the SoA batch lanes, which have
      no slot support (previously sample LFOs were silently dropped by the
      lanes). Cutoff maps
      the deployed worklet parameters (`depth=1000`, `dc=-.5`, `min=-480`,
      `max=23500`, triangle, 0.5 Hz) onto the scalar sample-rate filter LFO;
      both the full 0.6 s window (**0.998685/1.00196**) and the steady
      `.05-.6 s` section (**0.9999996/1.00009**) pass the unchanged thresholds;
      the direct-form-I onset model is recorded in the next item.
      A 50 ms native base-cutoff hold was tested
      and rejected: full window 0.6076, steady gate 0.9580. A 50 ms unfiltered
      hold was also rejected: full 0.5459, steady 0.8557. A true 50 ms filter
      bypass with zero state was rejected too: full 0.6215, steady 0.99962.
      A tap on the deployed `BiquadFilterNode` output shows the first 50 ms at
      RMS 0.2039 and peak 0.39985 while the native scalar filter at the LFO
      minimum is nearly silent; the deployed filter passes the source before
      its LFO connection settles. A 50 ms dry-to-wet crossfade was rejected
      too: full 0.6590, steady 0.99977. The connection trace shows the LFO
      `AudioParam` connected last at time 0; the first filter quanta are
      RMS 0.106/0.281/0.372/0.398 then decay to 0.019 by the ninth quantum,
      which is a filter transient rather than the source. A one-quantum base
      hold improves full correlation to 0.8336 but overshoots (RMS 2.52, peak
      1.0) and is rejected. The onset is a more complex graph/filter connection
      response. Other targets keep their static value and log one warning
      naming the unsupported target and the expected order. Each voice target
      takes one slot per entry in encounter order (up to 8) and repeats sum
      in the renderer; each filter LFO type keeps the first entry. Scanning
      continues past the first hit so later unsupported targets still warn. `subControl`
      and non-main `fxi` routings warn instead of misrendering. `test_audio`
      locks the cutoff mapping, the pan LFO swing, SoA bypass and
      dynamic-vs-static PCM. `octave` multiplies the resolved frequency per
      `getFrequencyFromValue`. Filter-specific `lp`/`hp`/`bp` LFOs, vibrato,
      pulse-width LFO and tremolo remain separate supported controls.
- [x] Test/compare prebake isolation. The round-ratio "gain drift" family
      (`lfo-generic-gain` at 0.49960, `wt-sample-lfo-sine` at 0.50014, all saw
      gates near 1.25, `fx-pattern-gain` at 0.40, `kabel-order-gain-*` at the
      pattern gain) was **not** a deployed-player change: the user's enabled
      Switch Angel prebake (`setGainCurve(x => x**2)`, `setDefault('gain',1)`)
      leaked into every native render and test, since neither `ctest-safe.sh`
      nor `compare-audio.mjs` isolated `XDG_CONFIG_HOME`. Ratios equal to the
      pattern gain (or its square) are the signature. `ctest-safe.sh` now
      exports an empty owned `XDG_CONFIG_HOME` (tests needing prebakes
      self-isolate, e.g. `test_prebake`, `test_midi_manifest`), and
      `compare-audio.mjs` runs non-prebake PCM cases under the empty bakery
      dir (prebake cases keep the pinned starter). This also fixed the two
      blocking unit failures, which reproduce the same contamination
      (`test_control_aliases` saw curved gain .49 instead of .7;
      `test_pattern_fx_chain_pcm` compared .32 against curved .4*.8): both
      pass now. Full suite is 55/56; `hydra_webgl` still fails identically on
      the clean tree (headless-WebGL smoke, no C audio involved).
- [x] Generic `.lfo()` full PCM parity. With isolation, gain LFO gates at
      **1.0/1.0002** (`lfo-generic-gain`), pan at **0.99977/1.0003**
      (`lfo-pan`), sample gain at **1.0/1.0004** (`lfo-sample-gain`) and
      sample detune at **1.0/1.0002**, and all level ratios sit near 1.0.
      Non-finite `pow(curve)` output reads the target AudioParam default on
      the deployed node (gain 1.0, frequency 440), verified sample-for-sample
      against the live player for two bases and gated (`lfo-nan-gain`
      **0.99834/1.0018**, `lfo-nan-gain-high` **0.99981/1.0007**).
      Source-frequency LFO was stuck at 0.94 (sine) / 0.73 (saw) with
      matching sweep contours: the deployed `lfo-processor` leaves its first
      128-sample block unwritten (`currentTime <= begin`) while its absolute
      phase stays frozen, so the first-block modulation integrated into a
      permanent ~35-degree phase offset. Voice LFOs now hold static values
      for the render quantum containing the voice start (mirroring the
      scalar filter path's one-quantum base hold): the tutorial example
      `s("saw").lfo().lpf(800)` gates at **1.0/1.0001**
      (`lfo-source-default`), no-filter saw at **0.99988/0.9994**
      (`lfo-source-only`) and sine at **1.0/1.0001**
      (`lfo-source-sine`), all at the unchanged 0.99/0.85-1.15 limits.
      Reference is vendored at `.reference/strudel` (gitignored):
      `packages/superdough/modulators.mjs` (`connectLFO`: `depth=currentValue`
      scaling with 0->1, freq clamp `[20-base, 24000-base]`, phase
      `ffrac(time*freq+phaseoffset)` with `time=retrig>0.5?0:cycle/cps`),
      `helpers.mjs` (`getLfo` defaults), `worklets.mjs` (`LFOProcessor`
      wave/clamp math) and `packages/webaudio/webaudio.mjs` (the offline
      render path passes the onset time as `cycle`, so gated PCM uses
      `time=onset/cps`; live uses `time=whole.begin/cps` — the two disagree
      upstream, native matches the render path). The deployed filter LFO
      (verified in the strudel.cc bundle) clamps absolute frequency to
      [30, 20000], unlike 1.3.0's relative clamp; only the generic path is
      gated so native models the generic `[20-base, 24000-base]` clamp.
      Known LFO-adjacent gaps, all verified against the reference:
      procedural-drum fixed tone (snare 200 Hz tone ignores pitch LFO);
      wavetable-sample cents (position stepping lives inside the wavetable
      voice); stretched source-frequency LFOs bend the pre-vocoder
      source: `s`/`freq`/`note` all target the source `frequency` param,
      so oscillator voices bend Hz per sample while sampled voices take
      the detune fallback in cents (`stretch-sine-freq-lfo-tmp`,
      `lfo-freq-stretch-static-tmp`, `lfo-freq-sample-tmp` at 0.99);
      negative-base `pow(curve)` on filter LFOs through the new curve slot
      (unmeasured); live phase uses the render-path base (the site's own live
      path disagrees with its render path). Newly gated generic targets:
      tremolo rate/depth/skew, coarse, crush, shape, distort, every phaser
      param and postgain, plus static tremolo, static phaser and the inert
      tremolophase match. Generic tremoloshape is a recorded superset:
      the deployed float shape index crashes its worklet to silence while
      native steps the integer wave. Newly gated since: shapevol,
      distortvol, distorttype (amount, matching the deployed node),
      tremolosync, vibmod (cents domain), static + generic pw/pwrate/pwsweep,
      static + generic vowel (all five formants shift by the same Hz
      offset), static + generic wt/warp rate/depth/skew, static wtdc/warpdc
      (including negative dc) and the inert wtdc/warpdc match (the deployed
      node lookup uses `dc` but the worklet exposes `dcoffset`, so the
      connection never forms). Detune static mismatched only for lack of
      phase seeding (0.39 unseeded); seeded it gates at 1.0/1.0006, and
      the generic detune LFO (per-sample freqspread recompute) at
      1.0/1.0006. Generic wt/warp shape stays a recorded superset.
      Newly gated since: dry send is inert (node wired but never
      registered), while delay and room sends modulate per voice
      (`dry-static`, `lfo-dry-inert`, `lfo-delay`, `lfo-room`). Nested
      LFO targets (`lfo`, `lfo_rate`, …) warn on both sides: generic
      nodes register as `lfo_<id>`, so the plain node never exists.
      Newly gated since: generic FM ratio/index LFOs (`fmh-lfo`,
      `fmh-ratio1/05/4`, `fmh-long`, `fmh-rate005/2`, `fmi-lfo`,
      `fmi2-lfo`, `fmi-dud`, all at 1.0). Cross-edge LFO controls
      (`fmi12`) warn on both sides with no registry entry; same-source
      fan-out follows last-edge-wins (`fm-fanout`, `fm-xdud`), op2 ratio
      (`fmh2-lfo`) and a cyclic op1/op2 chain (`fm-cycle`) all gate at
      1.0. Wave and other non-gain/frequency FM controls (`fmwave`,
      `fmwave2`) have no deployed registry entry and warn on both sides
      (static at 1.0; the hap plays on, no per-hap throw). Generic
      delaytime/delayfeedback LFOs modulate the shared orbit line per
      sample (`delaytime-lfo` 0.99999, `delaytime-longrel` 0.99999,
      `delayfeedback-lfo` 0.99984): depth scales by the hap's own value,
      voices sum onto the shared AudioParams, and the LFO outlives the
      voice through the enclosing 128-sample block (the deployed worklet
      renders whole blocks whose start precedes end). The remaining error
      floor is the 16-bit browser capture, not the model. Registered but
      unread controls stay silent no-ops on both sides (`overgain`,
      `busgain` without a bus send, `pcurve`, `djf` without a value):
      explicit static values gate at 1.0 and
      generic LFOs on them warn with static PCM. The transient shaper
      renders its static value per sample (`transient-static`,
      `transient-zero`, `transient-negative` at 1.0): dual envelope
      followers with float32 worklet state, the peakiness ratio, dB
      gains of 18/36, the slow makeup normalizer and the final soft
      clip. The node leaves its first render quantum unwritten (an exact
      sample countdown from the voice start) and sits before the voice
      gain in the deployed chain, so the folded static gain is divided
      out and back around the soft clip. It has no AudioParams, so a
      generic LFO on it warns on both sides and holds the static curve
      (`lfo-transient-tmp`, `transient-lfo-static-tmp` at 1.0); the
      sustain companion parses at the C level but no JS bundle exposes
      its method yet, so sustain stays 0 in every gated render. Pattern-
      layer transient rides the same voice node: the layer's default 0.8
      gain folds through the pre-gain math exactly (`fx-transient-tmp`
      at 1.0). Pattern-layer djf stays inert on both sides (the deployed
      node reads only the main value; native has no such step)
      (`fx-djf-tmp` at 1.0). The wavetable worklet
      defaults freqspread to 0.18, so a missing detune still spreads
      unison voices (was: silent unison). Generic vib-rate LFOs
      bend the vibrato oscillator's frequency per sample
      (`vib-rate-lfo` 1.0): the static rate term keeps the closed form
      while only the LFO deviation integrates from the voice start.
      On sample voices the deployed bufferSource detune is k-rate, so
      native holds the transport ratio per 128-sample block: the block
      reads the quantum-start closed form with the integrated phase,
      which keeps stepping every sample (`lfo-vibrate-tmp` at 1.0;
      plain `vib` on samples already gated the same way).
      Generic spread LFOs bend the shared panspread per sample
      (`lfo-spread` and `lfo-spread-wt` at 1.0). The orbit DJF node
      applies a two-pole DJ filter to the shared mix like the deployed
      worklet (`djf-static`, `djf-static-lo`, `djf-bypass` at 1.0); its
      generic LFO reads the block-start value like the worklet
      (`djf-lfo` at 1.0). Generic wavetable position/warp LFOs ride the
      source params per sample (`lfo-wt`, `lfo-warp` at 1.0).
      Filter-sync, bus-modulator, envelope-segment, stretch, vmod and
      byteBeatStartTime LFO targets have no deployed node (or a
      non-AudioParam one), so both sides warn and hold static PCM
      (`lfo-bytebeat-tmp`, `lfo-wtsync-tmp`, `lfo-lpsync-tmp`,
      `lfo-bpsync-tmp`, `lfo-bmod-tmp`, `lfo-envattack-tmp`,
      `lfo-stretch-tmp`, `lfo-vmod-tmp`; `lfo-delaysync-tmp` drives the
      shared delay line like delaytime). The native 128-sample FM
      quantum held the refill sample's LFO value across the block while
      the deployed modulator frequency AudioParam is a-rate; the fill
      now consumes the per-frame worklet trajectory, and carrier-direct
      index edges were already exact (per-sample path). The FM edge
      registry keeps the last edge per operator, including unconnected
      nodes.
      Remaining: bus-routed sends (an unread send is inaudible on both
      sides and gates as `bus-send-tmp` at 1.0; the bus selector parses
      silently), stretch values (static sample stretch gates at 1.0
      via the offline port: `stretch-up-tmp`, `stretch-down-tmp`. The
      40 ms pre-roll shifting stretch haps early is mirrored on both
      sides, which is why the gates start late. Oscillator stretch
      renders through a streaming per-voice vocoder
      (`stretch-sine-tmp`, `stretch-sine-lfo-tmp`,
      `lfo-stretch-static-tmp` at 0.99); unvalued
      LFOs warn on both sides),
      bmod (inter-voice audio bus system). Bytebeat values gate
      (`bytebeat`, `bytebeat-nooffset-tmp`, `bytebeat-zerooffset-tmp`
      at 1.0, origin- vs restart-based time included); its LFO target
      is a port message rather than an AudioParam, so both sides warn
      and hold static (`lfo-bytebeat-tmp` at 1.0).
      The compressor matches the deployed Blink dynamics_compressor
      model verbatim (read from the Chromium sources): 6 ms lookahead
      pre-delay (the 264-sample structural latency, verified in-page
      with an impulse), peak detector with shaped saturation (exponential
      knee matched in 1st derivative by bisection, constant ratio above),
      per-sample detector smoothing with a 2.5 ms saturation release,
      32-sample envelope divisions with adaptive 4th-order release and
      max-attack-tracked attack, sine-warped gain and the fixed
      perceptual makeup. The node installs on explicit threshold
      (including unity 0). All seven gates pass at 1.0
      (`compressor-static-tmp`, `compressor-unity-tmp`,
      `compressor-late-tmp`, `compressor-knee-tmp`,
      `compressor-ratio-tmp`, `compressor-attrel-tmp`,
      `compressor-tmp`): the late-onset case needed the deployed
      schedule-then-render order, where every node pre-rolls silence
      from render start (native reproduces the convergence at trigger),
      and the envelope divisions align to absolute 32-sample frames.
      Per-channel states approximate the deployed linked detector, exact
      for mono/center material. A panned voice with a compressor in its
      chain selects the deployed stereo crossfeed panner law (the
      compressor always renders two channels, and the StereoPannerNode
      mixes dual-mono inputs differently from mono): native keys the
      same law off the compressor's presence, verified across pan
      positions at unity and deep thresholds at 1.0
      (`compressor-pan-tmp`, `compressor-panlight-tmp`,
      `compressor-panfull-tmp`, `compressor-panunity-tmp`,
      `compressor-pan05-tmp`, `compressor-pan025-tmp`,
      `pan-static-tmp`, `pan-center-node-tmp`,
      `compressor-center12-tmp`). On true-stereo material the deployed
      node links the detector across channels while native keeps
      per-channel states; the difference is a diffuse 0.99976 even
      with fully anticorrelated channels (`compressor-stereo-tmp`,
      `compressor-stereopan-tmp`), and the pan LFO composes with the
      crossfeed matrix at 1.0 (`compressor-panlfo-tmp`).
      Generic `.env()` is parsed, validated and warned but never applied:
      the deployed `connectEnvelope` omits `begin`/`end`, so its worklet
      never leaves the initial state (verified flat on strudel.cc with and
      without explicit `begin: 0, end: 2`); native matches the silence
      exactly (`env-inert-gain` gates static PCM at 1.0/1.0002).
- [x] Cutoff-LFO full onset. The full 0.6 s window passes at
      **0.998685/1.00196** and the steady section at **0.9999996/1.00009**.
      The pattern without `.lfo()` matches the complete window at 0.99999995,
      and the unfiltered source peaks at 0.2336 versus 0.39985 for the LFO
      case, so the onset is a filter overshoot. The per-sample cutoff path now
      uses direct-form-I filter state (Chromium's form), holds the base cutoff
      for the render quantum containing the LFO start, starts the phase at the
      absolute node start, and damps the previous output history by 0.77 at
      the connection. That reproduces the deployed overshoot (native peak
      0.399 versus browser 0.3998). The earlier one-quantum hold alone railed
      the transposed direct-form-II state (0.826, RMS 2.54, peak 1.0); the
      50 ms hold/bypass/crossfade and ramp/state-reset models remain rejected.
      `test_audio` and 53 `source-` cases stay green.
- [x] Real post-source filter/pan FX chain. Pattern `lpf`/`hpf`/`bpf` and
      `pan` stages run in recorded order before source pan, with independent
      left/right filter state. Source filter plus FX filter, multiple FX filter
      arguments and source pan plus FX pan now pass `fx-overlap-` gates at
      correlations 0.9999988+ and RMS ratios near 1.0003. Each FX argument
      applies its own default 0.8 gain, so two-argument chains compose.
      Coarse remains event-level and matches 0.99999997.
- [x] Pattern partials/loop windows. The site flattens `partials` arrays to a
      numeric control and does not apply them as arrays; it also ignores source
      loop windows in pattern FX. Native matches with `fx-pattern-partials`
      (0.9990/0.9939) and `fx-pattern-loop` (0.99999994/1.0003) gates.
- [x] Post-source shape and delay FX. Pattern `shape` runs after source shape
      with the FX waveshaper (`k=2*shape`); `fx-pattern-shape` measures
      0.99978/0.932 and `fx-overlap-source-shape` 0.99979/0.943. Pattern
      delay/IR sends are ignored by the site, so source delay remains
      (`fx-overlap-source-delay` 0.9999996/1.0005).
- [x] Pattern FX room send. FX room presence selects a mono-left room
      feed plus the source R/L ratio, and the ratio is held through the room
      tail. The source-pan feed gain is fitted at 1.423 center, 1.86 at half
      pan and 2.012 at full pan. `fx-overlap-source-room` measures
      0.9999994/0.9938, `fx-overlap-source-room-pan` 0.9999991/1.00056, and
      `test_fx_room_routing` covers routing, ratio and pan gain.
- [x] Source distort/chorus parity. Default `distort` now uses the deployed
      processor shape (`expm1(distort)`, postgain clamped to 0.001..1) and a
      post-source FX distort stage composes with source distortion.
      `fx-source-distort` measures 0.999999999/1.00006; `fx-pattern-distort`
      0.99954/1.127 and `fx-overlap-source-distort` 0.99993/1.065. The
      deployed player exposes no chorus control, so source, pattern and
      overlap chorus are no-ops; their gates pass at 0.9999999+.
- [x] ADSR and speed FX controls. Pattern `attack`/`decay`/`sustain`/
      `release`/`speed` are ignored by the deployed player, leaving source
      values/defaults in force. `fx-pattern-adsr`, `fx-overlap-source-adsr`,
      `fx-pattern-speed` and `fx-overlap-source-speed` all pass at
      0.9999997+ with RMS ratios near 1.0003; `test_javascript` checks the
      event fields stay at their source/default values.
- [x] Note/source/bank and string filter controls. Pattern `note`, `n`, `s`,
      `bank` and string `ftype` are ignored by the deployed player, leaving
      source values in force. `fx-pattern-note`, `-n`, `-s`, `-bank` and
      `-ftype-string` pass at 0.9990+; `test_javascript` checks the source
      frequency, token and filter type stay unchanged.
- [x] FX `distorttype` string variants. The pattern distort stage applies the
      deployed `t = expm1(distort)` argument to every algorithm, and all nine
      variants now pass the unchanged thresholds at 0.9999999+ correlation
      and 1.00011–1.00018 RMS ratio. The chebyshev gap was gain ordering: the
      site applies each FX-stage gain before its effect and the main pattern
      gain after the chain. Native now carries `fx_chain_gain` separately for
      pure FX chains, defaults `distorttype` to the site's index-0 `scurve`,
      and maps numeric values through the worklet key order. Source DSP
      voices keep the established folded chain gain. `test_fx_distort_fold`
      pins the fold curve; `test_fx_graph_gain` pins the gain separation.
      Callable argument replay remains intentionally absent because the
      current site ignores it; revisit if that changes. Very long modulation
      uses a bounded conservative connection deadline; distinguish these
      limits from established PCM parity. See
      [shared sends](docs/audio-comparison.md#shared-sends-and-mono-ir-tail-width).
- [x] Assess remaining visualization options and shared-effect tail attribution:
      documented in [visual feedback](docs/javascript.md#live-coding-and-visual-feedback)
      — browser-only styling is a deliberate ceiling, shared orbit tails and
      the combined Csound stream are intentionally not attributed per pattern,
      and terminal geometry/raster is checked against the web renderer without
      claiming browser-pixel parity.
- [x] Switch Angel external-device integration. The pinned `voc` register
      extension and `window.voc` helper now keep distinct toplevel meanings
      (an explicit setup name is not overwritten by a same-named `register`).
      `test_midi` loads a confined fixture of the pinned CC 34 helpers,
      checks note+CC and pitch-less CC-only events, verifies the helper's
      key mapping (`f#` 0, `g` 13, `c` 64, `a` 38), and delivers note/CC 34
      through an owned ALSA receiver while `.midi('tout')` selects that named
      subscriber.
      Earlier `test_oneshot_grid`, `test_switchangel_fx`,
      `test_switchangel_humanize` and `test_switchangel_bmod` remain. An
      owned engine also loaded the real pinned starter with its installer
      header and confirmed `window.voc` stayed the setup helper, not the
      curried `register` extension.
- [x] Starter bank-specific TR-909 example. Compact Strudel bank names
      `tr505`–`tr808`/`tr909` resolve to the installed `RolandTR*`
      tidal-drum-machines directories. `test_websamp` resolves `tr909` through
      the same `bank_find_dir` path used by audio, checks the target directory,
      and decodes `bd`, `hh`, `sd` and `cp` pieces from the installed manifest;
      an owned engine played `s("bd hh sd hh").bank("tr909")` with decoded
      samples (`bd` len 20547, `hh` len 6888). The starter's active
      `s("wt_digital")` wavetable also resolves from the installed
      uzu-wavetables catalog. The commented TR-909 example now resolves.
- [x] Pinned `roller2`/`bstab` sample path. The public installed manifests
      have no `bstab` default; only the unrelated generic Dirt `stab` bank is
      present. The native profile keeps the starter's three haps and rejects
      `bstab` individually with the existing sample-unavailable warning rather
      than substituting `stab`. `test_switchangel_roller2` checks the
      `bstab`/`supersaw`/`white` query names; `test_websamp` checks that
      `bstab` has no installed default and that generic `stab` exists; and
      `test_switchangel_roller2_missing_sample` gates the commit path: one
      warning, one eviction plus the two sibling source events queued, and no
      `bstab` token. The deployed site's `getSound('bstab')` is also empty, so
      both players drop the same hap. An
      owned engine confirmed the two oscillator voices play alongside the
      rejected sample.
- [x] Full drum-machine bank alias table. `src/banks.c` mirrors the pinned
      web `tidal-drum-machines-alias.json`: compact names such as `Linn`,
      `DMX`, `MPC60`, `SP12`, `HR16`, `D70` and `9000` resolve to their
      installed `Akai*`, `Oberheim*`, `Alesis*`, `Roland*` or `Linn*`
      directories. An explicitly installed directory with the compact name
      still wins. `test_websamp` resolves `Linn`, `DMX` and `9000`, checks the
      target directories and decodes an AkaiLinn bass drum; an owned engine
      played `s("bd sd hh cp").bank("Linn")` with `smp=0`, no sample warning.
- [x] Failed/slow stacked sources no longer suppress siblings. The scheduler
      previously discarded a sibling whose onset crossed while an earlier
      source prepared (a missing `bstab` lookup made this visible), and
      `commit_source_hap` also dropped late jobs before its late-onset path.
      Late siblings now skip duck timers but commit immediately, preserving
      their original end time; ended notes are still skipped. `test_audio`
      simulates the preparation delay with a prep observer and requires the
      failed sample plus both sibling oscillators to queue; an owned engine
      started `roller2`'s `supersaw`/`white` voices as soon as the missing
      sample lookup returned.
- [x] Extend MIDI maps beyond inline per-program definitions: `await midimaps('name')`
      loads a bounded, confined JSON manifest from the user's config store and
      can be reloaded on later evaluations (explicit persistence). Traversal,
      oversized files and malformed JSON are rejected; 32-map/128-entry/32-send
      bounds are unchanged. `tests/test_javascript.c` checks mapped CCs,
      reload and rejection. Documented in [JavaScript/native audio](docs/javascript.md).
- [x] Add web-compatible string-form MIDI sysex with bounded parsing and
      rejection tests, preserving current byte-array framing and send ordering.
      `sysexid("0x77")` and `sysexdata("0x01:0x02")` accept hex (0x) or decimal
      tokens separated by `:`, for both scalar and `midicmd` array forms. The
      deployed REPL throws on its own documented strings, so this is a recorded
      superset; malformed tokens, >255 values and over-long data are rejected
      while the note still commits.
- [x] Owned MIDI note-off delivery under CPU load. `test_note_off_under_load`
      keeps two busy CPU threads running and verifies both the direct
      `midi_notes_for` path and a scheduler-generated
      `note(64).fast(4).midi().clip(0.04)` pattern through an owned ALSA
      receiver: every 20 ms note-off arrives between 19 and 31 ms of audio
      time. This covers generation, queue publication, the consumer and the
      MIDI note-off worker together. The maintained gate covers named CCs,
      inline maps, NRPN, controller/options defaults, duplicate
      scalar/command sends and exact note-on/off timestamp differences. Pinned
      numeric-string coercion drift remains explicit; do not replace the
      runtime or historical fixtures.
      An isolated resident daemon is available for testing through
      `--mcp-socket <path>` (0600 named Unix socket, no TCP port) with
      `scripts/tompoucectl.py` and an optional disabled-by-default systemd user
      unit from `scripts/install-daemon.py`; `test_daemon` covers auth, isolation
      and SIGTERM socket cleanup. The daemon was used to measure relative
      MIDI-to-audio onset latency through a separate SF2 synth (see
      [measured latency](docs/plugin-hosting.md#measured-midi-to-audio-latency));
      an absolute device-latency figure still needs external MIDI injection
      permissions or an in-engine capture hook.
- [x] Physical USB MIDI input verified with the attached AKAI LPK25
      (`32:0`): `midikeys('LPK25')` produced 5–9 concurrent sine voices from
      live key presses in an owned engine. The Behringer UMC404HD (`16:0`)
      exposes MIDI I/O, but no receiving synth or OUT→IN cable is present, so
      physical note-off output timing and device response are left to
      community measurement. See
      [physical output timing](docs/plugin-hosting.md#physical-usbdin-output-timing-community-follow-up)
      for the host-side coverage and remaining hardware setup.

Input beyond CC/note-on has been evaluated against the deployed stack:
note-off, bend, touch and program messages do not become native CC entries.
The web's per-device stores and non-CC store pollution remain documented
divergences. Preserve native merged semantics and clean CC stores.

Scope limits: generated multi-room tails use different random streams; browser
wall-clock duck timers under contention have no exact native audio-clock
equivalent. Slider/expression changes retain event-level coverage where no
bare-REPL counterpart exists. Full-song waveform parity, complete decoder/synth
equivalence, remote-download deadlines, Hydra/browser input-device APIs and
arbitrary npm resolution remain non-goals unless explicitly re-scoped.
Kabelsalat device-input/mouse nodes and custom JavaScript UGens also require
explicit scope and confinement design before implementation. The separate
Hydra task above covers visualizer integration, not general browser input APIs.
OpenAL is opt-in (`TOMPOUCE_AUDIO_BACKEND=OpenAL`) and ships an app-specific
`alsoft.conf` with 64-frame stereo periods; our queue defaults to 256×2 (about
11.6 ms). The render profiler shows "Computer says no" peaking at 128 voices. After the
route-cache, two-lane SSE2, supersaw AVX2 and disabled-DSP changes, average
callback render is about 1.4–1.6 ms with occasional peaks around 3.0–3.3 ms
against the 2.9 ms PipeWire deadline, so rare xruns remain. 128-frame OpenAL
queues stopped/restarted the source before those changes; 256×2, 256×3 and
512×2 measured zero stops. The remaining low-latency path is the block/SoA
voice renderer below. Other non-PipeWire backend underruns remain unmeasured.

## Prebake coverage

- [x] Switch Angel helper reference coverage. The gate now compares **90**
      cases after adding `toMajorKey`, `key_to_cc_value_for_autotune`, `sq`,
      `irando`, `roller`, `comb`, `bend`, `disperse` and `spinor`; `getCue` is
      exercised through the existing `cue`/`oncue` cases. `comb`/`disperse`
      compare after ignoring native's internal `_fxSteps` replay plan, and
      `roller` uses a 1e-12 tolerance for a 1e-16 delay-feedback difference.
- [x] `spinor` zero-delay Kabelsalat feedback. Native graph back-edges are now
      compiled as bounded one-sample feedback (at most 32 edges); only a
      delayed node's first input keeps the existing delay line. `spinor(1)`
      is back in the 90-case reference gate, and `test_native_synth` renders a
      `.sub(fn)` feedback graph for 2,048 samples with finite output.
- [x] Custom Switch Angel `UISlider` widgets. Non-Volume `window.UISlider`
      calls in the pinned starter are neutralized with a console warning that
      names the widget, instead of aborting setup on the missing DOM. The
      Volume call stays skipped and F4 remains the output control. Arbitrary
      user prebakes without the starter marker still fail on DOM use.
      `test_javascript` covers the starter warning path and the user failure.
- [x] Starter sample/wavetable assets. `bstab` stays absent from public
      manifests and keeps the already-tested per-hap rejection without
      substituting `stab`. `stxt`'s `wt_digital_echoes` resolves from the
      installed uzu-wavetables catalog and native renders its PCM;
      `tests/fixtures/uzu-wavetables/` vendors the public-domain
      3x2048-frame file for reproducible comparison.
- [x] Multi-frame wavetable oscillator parity. Native slices `wt_*` samples
      into 2048-sample frames (partial last frame; short files are one frame),
      scans `wt` with frame interpolation, and implements all 21 site warp
      modes, position and warp envelopes, position and warp-rate LFOs with
      tri/sine/ramp/saw/square shapes and skew, `wtsync`/`warpsync`, and
      unison/detune/spread with constant-power panning. It also reproduces the
      worklet's first 128-sample quantum, the 0.3 wavetable gain peak and the
      site's second `clip` application. `prebake-stxt-wavetable` gates at
      0.999712/1.00037; thirteen `wt-sample-` gates are at
      0.999999+/1.0002–1.0004, including seeded `wtphaserand` for explicit,
      default-unison and two-event sequences. The compare harness seeds the
      site worklet's own `Math.random` with 0xc0ffee, and reference mode resets
      the native LCG to the same seed; the live engine reseeds per session.
      `test_audio` measures the native live-style stream over 100000 draws
      (mean 0.501221, variance 0.083511, min 0.000004, max 0.999995).
      `scripts/wtphaserand-randomness-qa.mjs` compares 16 unseeded renders per
      side under a 5% RMS-mean / 10% peak-mean bound (peak is phase-sensitive);
      two samples measured 0.914%/1.355% and 0.591%/4.785%, both sides vary and
      their ranges overlap. This is a statistical-equivalence ceiling, not
      sample-exact unseeded PCM.
- [x] Browser-only starter helpers. `bmod` and `FX` are core pattern APIs and
      are already reference-gated by the starter's `bend`, `comb`, `disperse`
      and `spinor` cases. `document`, `navigator`, `localStorage` and
      `getSuperdoughAudioController` stay undefined so `typeof` feature
      detection is unchanged; a real bare use aborts setup with a message that
      names the helper and its missing facade. `test_javascript` covers the
      feature-detection and both error paths. The commented `djfilt`
      controller example remains an intentional ceiling.
- [x] Prebake PCM breadth. Twelve `prebake-` audio gates now cover glide,
      accent, delay, trancegate, tgate, acid, humanize, glitch, fmtime, strum,
      a 0.5 Volume setting and `stxt` at the unchanged thresholds. Acid seeds
      the supersaw worklet and renders one event. Thirteen `wt-sample-` gates
      cover the multi-frame wavetable oscillator separately.
- [x] Switch Angel external-device breadth. Note + CC 34 `voc` delivery is
      covered through an owned ALSA receiver, with the receiver named to match
      the starter's `midi('tout')` selector. `test_midi` also receives pitch
      bend (value 4096), channel aftertouch (77) and clock/start/stop
      transport; two owned subscribers distinguish the IAC/first-output
      default, `midiport`-selected CC and note-on/off routing, and `"*"`
      broadcast; an unmatched selector drops. An unsubscribed receiver checks
      named/numeric output-list routing and the output-list fallback; explicit
      names reach a Midi-Bridge/PipeWire subscriber that is not a writable
      output, so `managed_carla` selects `.midi('PipeWire')` while the default
      stays web-compatible. Physical DIN/USB note-off timing remains in the
      separate hardware-blocked community follow-up.

## Render and SIMD performance

- [x] Full from-allocation SoA renderer. Target CPU-heavy songs such as
      "Computer says no" staying inside the 128-frame PipeWire deadline without
      xruns. Move voice source, envelope, filter, gate and route state into SoA
      arrays at allocation and retire them from those arrays; do not copy AoS
      voices into lanes at a block boundary.
      - [x] Four-frame routing/send kernel (`src/render_block.c`) with exact C
        and AVX2 paths and `test_render_block`.
      - [x] PCM-exact block callback split/staged route. Routing-only staging is
        neutral, so it is infrastructure rather than a speedup.
      - [x] Close the incremental AoS-grouping trials: four-frame lookahead
        (max ~4.4 ms, two gaps), four-voice AoS gather/scatter (max ~3.55 ms,
        13 over-3-ms callbacks), and block-boundary native SoA copy (max
        ~4.18 ms, one gap). All were PCM-exact and slower.
      - [x] Persistent SoA sample pool admitted at `voice_onset`, with lane
        state kept across staged blocks and owner sync only after fallback
        blocks. It passed the audio/retirement gates but measured slower again
        (max ~4.19 ms, one gap), so it was reverted. Sample-only SoA is
        exhausted; the next attempt must include the DSP low-pass/biquad and
        envelope work in the same lanes.
      - [x] Four-lane low-pass/biquad SoA primitive (`src/voice_soa_dsp.c`)
        with exact C/AVX2 paths, non-finite reset and `test_voice_soa_dsp`.
        Microbenchmark: ~0.42 ms AVX2 vs ~0.84 ms C for 100k frames over four
        lanes (about 2x).
      - [x] Integrate the biquad with source, ADSR, gate and route lanes in a
        four-voice block path. PCM gates passed, but "Computer says no"
        measured max ~4.02 ms with one gap (over-3 ms: 10), slower than the
        scalar path, so the integration was reverted. The block-boundary copy
        and four-voice grouping overhead still dominate.
      - [x] Build persistent LPF DSP lanes from onset with LPE/LFO coefficient
        updates and no per-block state copy. PCM gates passed, but the
        35-second "Computer says no" run measured 41 gaps and max ~3.33 ms, so
        it was reverted. Lane grouping/synchronization and per-frame filter
        updates still cost more than the scalar path.
      - [x] From-allocation SoA voice bank (`src/soa_voice.c`): sample and
        sine/saw/square/triangle sources, position/step, ADSR, gate/release,
        oscillator phase, low-pass with LPE/LFO coefficient updates, identity
        filtering for DSP-bypassed voices, and per-lane output state.
        `test_soa_voice` matches the scalar paths exactly, including four-lane
        group isolation and lane removal.
      - [x] Wire the bank into allocation and route order. Lanes are admitted
        at the next four-frame block boundary, so no state is copied per block;
        the scalar loop routes a lane at its own slot position (or stages it
        through `render_block`), preserving mixing order and pattern-scope taps.
        Retirement copies current lane state before eviction.
      - [x] "Computer says no" on PipeWire 128-frame quanta. The bank covers
        low-, high- and band-pass voices plus the no-filter clamp path, and is
        sized to the whole primary pool (128 lanes) so no qualifying voice is
        denied at peaks. Roughly **86 lanes per block** now cover the
        source/envelope/filter/routing hot path; no primary triangle or sample
        voice remains scalar. Repeated 35-second runs measure average render
        **~1.19-1.20 ms**, maximum **2.30-2.86 ms**, zero callbacks over 3 ms
        and zero gaps. One earlier 53 ms outlier occurred while lock waits
        stayed at 8-22 us, so it was an external stall rather than callback
        work.
      - [x] Compact sorted active-voice list. The callback, onset dispatch,
        SoA admission and staged-route loops now visit only active slots via a
        sorted list, preserving slot/mix order and re-adding retirement slots.
        `test_active_voice_list` covers slot order, removal and reuse; the
        audio/sanitize and example PCM gates still pass.
      - [x] Supersaw from-allocation SoA lanes. The lane points at the
        voice's oscillator state created at allocation, uses the existing AVX2
        supersaw kernel, and owns the source/envelope/filter clocks and stereo
        biquad state. `test_soa_voice` compares the lane output exactly with
        the scalar supersaw source/envelope path; `test_audio` verifies a
        triggered supersaw voice is admitted and renders through its lane.
      - [x] Procedural-HH exclusion measured. Its scalar callback costs about
        **4.85 us per voice per 256 frames** on this box; the target song's
        ~1.3 HH voices/block therefore account for roughly **0.1 us per
        four-frame block**, below the benchmark/measurement noise and far
        below the ~1.2 ms render budget. A lane would also have to preserve a
        shared `rand()`/high-pass stream in slot order, which is not equivalent
        to the SoA group order. Lane admission is not cost-effective; the
        scalar path stays. Vowel, phaser, chorus and distortion are not used by
        this composition and still render scalar; add lanes for them only with
        a matching browser gate and a measured song that needs them.
- [x] Stereo sample-interpolation AVX2 candidate measured. The kernel is
      byte-exact against C in `test_dsp` (including forced direct AVX2 calls),
      but 5,000,000 interpolations measured **14.7 ms C vs 19.3 ms AVX2**
      (0.76x) on this box, so it is not used by the audio path. The scalar C
      path remains; this kernel needs a block/batch layout before it can pay
      for conversion and call overhead.
- [x] Four-lane polyBLEP saw AVX2 kernel. `src/oscillator_simd.c` is
      byte-exact against four scalar `dsp_oscillator` calls in `test_dsp`
      (including forced direct AVX2 calls); 2,000,000 groups measured
      **53.008 ms C vs 13.096 ms AVX2 (4.05x)**. SoA saw lanes now use the
      runtime-selected kernel; `test_soa_voice` remains exact and forced
      `TOMPOUCE_SIMD=c`/`avx2` runs pass.
- [x] Four-lane polyBLEP square AVX2 kernel. `dsp_square4` shares the
      polyBLEP helper and is byte-exact against four scalar
      `dsp_oscillator(1, ...)` calls in `test_dsp` (including forced direct
      AVX2 calls); 2,000,000 groups measured **68.625 ms C vs 18.462 ms AVX2
      (3.72x)**. SoA square lanes (including pulse widths) use the
      runtime-selected kernel; `test_soa_voice` remains exact and forced
      `TOMPOUCE_SIMD=c`/`avx2` runs pass.
- [x] Four-lane ADSR AVX2 candidate measured. `src/envelope_simd.c` is
      byte-exact against four scalar `dsp_envelope` calls in `test_dsp`
      (including forced direct AVX2 calls), but 2,000,000 groups measured
      **7.686 ms C vs 41.063 ms AVX2 (0.19x)**, so it is not integrated. The
      branchy per-lane envelope arithmetic is faster scalar.
- [x] Four-comb fallback-reverb candidate measured. `src/reverb_simd.c` is
      byte-exact against the scalar comb loop (line writes and read samples,
      including forced direct AVX2 calls), but 2,000,000 frames measured
      **88.2-88.6 ms C vs 91.3-92.3 ms AVX2 (0.96-0.97x)**, so it is not
      integrated. The scalar `tanh` call and four independent line addresses
      dominate; the convolution kernel remains the SIMD room path.
- [x] Stereo shared-delay layout and SIMD candidate. The delay line and
      feedback quantum are now interleaved L/R, and `src/delay_simd.c` carries
      a byte-exact C kernel plus an SSE2 candidate. Over 1,000,000 frames the
      old separate-plane scalar path measured **3.66-3.75 ms**, interleaved C
      **2.72-2.75 ms (1.35-1.38x)**, and SSE2 **2.71-2.79 ms (neutral versus
      interleaved C)**, so production uses the C kernel. Forced C/SSE2
      comparisons and the delay PCM gates pass.
- [x] Stretch phase-vocoder FFT kernel. `src/stretch_fft_simd.c` vectorizes
      the complex butterfly stages (length 8 and up) with an interleaved AVX2
      complex multiply; bit reversal, length 2/4 stages and the final divide
      stay scalar. It is byte-exact against C in both directions; 2,000
      forward+inverse pairs measured **60.2-61.5 ms C vs 45.8-47.5 ms AVX2
      (1.29-1.34x)**. Production `fft()` uses it and the stretch PCM gates
      pass.
- [x] Visualizer FFT kernel. `src/visual_fft_simd.c` precomputes the
      per-length twiddles once with `pthread_once` and shares them between the
      C and AVX2 butterflies; stages of length 8 and up are vectorized. 500
      4096-point transforms measured **126.6-128.3 ms legacy (sin/cos per
      butterfly), 15.6-16.5 ms table C, 11.0-11.5 ms AVX2** (about 11.3x
      versus legacy and 1.4x versus table C), byte-exact against the legacy
      loop order.
- [x] Persistent per-voice stereo filter. The byte-exact two-lane
      `DspBiquad2` kernel now keeps coefficients and state in the voice
      instead of rebuilding them per sample. `test_voice_soa_dsp` compares C
      and direct AVX2 calls byte-for-byte; `test_dsp` matches
      `dsp_stereo_filter_step` against two scalar `dsp_process` calls over
      4096 frames. Production triggers enable it for stereo samples the SoA
      bank cannot admit (loops and other fallback voices) and for supersaw;
      the SoA bank keeps its own four-lane path. A 256-block callback
      benchmark measured **1.02-1.04x** over scalar (ASAN 1.00x), while the
      kernel-only 200,000-frame batch is **1.21-1.28x**. Callback runs with
      `TOMPOUCE_SIMD=c` and `TOMPOUCE_SIMD=avx2` both pass the audio gates.
      This is a measured fallback-path gain, not a whole-callback speedup.
- [x] Forward real stretch FFT assessed. A 10 s stretch preparation measured
      ~206 ms; the forward real transform is ~48 ms (23.5%) and the complex
      transform ~74 ms. `src/stretch_real_fft_simd.c` is byte-exact against
      the legacy layout, but AVX2 measured **19.1-19.8 ms versus 14.4 ms for
      C** over 2,000 calls (0.73-0.75x), so production keeps the scalar real
      transform. The visualizer FFT is separately precomputed and vectorized.
- [x] Later SIMD kernels assessed. Saw, square and the visualizer/stretch
      complex FFTs are integrated; sample interpolation, ADSR, reverb combs,
      the stereo delay lane and the forward real stretch FFT were measured and
      rejected; routing/mix was neutral and FM's per-frame sine is scalar
      libm. No remaining candidate has a measured win; add one only after a
      profile shows it is needed.
- [x] `TOMPOUCE_SIMD` runtime policy audited. Production kernels use per-kernel
      `target("avx2,no-fma")` attributes with the C fallback; the only
      `-mavx2` build is the `EXCLUDE_FROM_ALL` benchmark translation unit.
      Existing kernels have byte-exact C/direct-AVX2 comparisons and forced
      `TOMPOUCE_SIMD=c`/`avx2` runs. Keep applying this rule to any new kernel;
      do not add a global `-mavx2` build.

## Jam mode milestones

Jam mode = the user-facing name for multiplayer (`docs/multiplayer.md`,
"the brief"). Code, config, commands and the wire protocol keep their
`collab` names. Status words: **done** = built, tested, green on the
full serial suite; **doing** = actively being worked (uncommitted work is
called out); **next** = queued; **later** = specified in the brief, not
started. Each milestone ends with: focused tests green, `test-security`
(+ `-sanitize`) green where a trust boundary changed, full serial suite
green, docs updated. Milestones map to brief §19 phases.

### M0 — Foundations (done)

- [x] Standalone director: hello/auth/admission-key proof (bound to `pk`),
      rooms, relay with per-slot ACL and Ed25519 checks, binary sealed-frame
      validation, kick/ban with immediate key rotation, tempo/transport owner
      gates, lead selection capped at 1 s, epoch split (`key_epoch` vs
      `clock_seq`), room reaping, rate limits, `room_updated` + `solos_off`.
- [x] Wire codec (`collab_proto.c`) with round-trip, fuzz and security tests.
- [x] Phase-0 client core: `WITH_COLLAB` CMake floor (libcurl ≥ 8.11 `wss`,
      runtime checks), libcurl WebSocket transport with loopback/LAN-only
      plaintext policy, session skeleton, nick load/validate/generate/persist
      plus `--collab-nick`, `--collab`/`--join` flags, staged activation with
      window split and no-rewind late path (`test_scheduler_collab`, incl. the
      local-equivalence check), `AudioEvent.slot`, capability gates wired with
      a test-driven default (`tests/test_collab_cap.c`).
- [x] Decisions D1–D14 and Q1–Q15 recorded in the brief; Nickname spec,
      per-branch solos with owner override, signed gutter authorship.
- [x] Hydra sandbox split (tokenless `web/hydra-frame.html`, per-file CSP,
      `Permissions-Policy`) with companion + WebGL tests green.
- [x] Bakery site live at <https://bakery.andrath.nl/> with setup guides,
      safety/privacy/rules pages and a meta CSP.

### M1 — Room composite compile (done)

- [x] `__compileSlots` in `js/runtime.mjs`: per-slot isolated eval, namespaced
      `"<slot>/<label>"` branch ids, union of soloed branches, `tempoBySlot`,
      `locationsBase`, per-slot `{ok, error}` without failing the room.
- [x] `JsProfile` + `javascript_compile_slots()` in C: remote-profile denials
      (local modules, prebakes, MIDI manifest/input, Csound) as catchable
      errors with no side effects, `force_quickjs`, seeded `Math.random`.
- [x] Extended `tests/test_javascript.c`; `npm --prefix js run build`, rebuilt C
      to re-embed the bundle.
- [x] Acceptance: scope isolation (`const x` in two slots), per-slot errors,
      namespaced hap ids, no weaker-option paths, deterministic seeded random,
      full suite green.
- Notes: attribution rides the hap value via `fmap`, not
      `withState`+`setControls` — the pinned core never merges state controls
      into hap values (verified: even single-program `$:` haps carry no `id`),
      so the latter would silently vanish. `id` is allowlisted in
      `warn_unknown_controls`. `scheduler_collab_sanitize` leaks at exit on
      the clean tree too (indirect-only, no direct leaks, none from the new
      code) — pre-existing, not from this milestone.

### M2 — Live shared eval (done)

- [x] E2E crypto (`src/collab_crypto.c`): master seed (`identity.key`,
      0600), per-room member keys, admission key + bootstrap proof, auth
      signatures, sealed control/frame records with bound AD, eval/profile
      JSON, fingerprints. Derivations pinned in the brief (member subkey =
      LE64(SHA-256(room)) under `"tpcroom1"`, admission = id 0 under
      `"tpcadm01"`, content subkeys 1/2/3 under `"tpcsub01"`). New
      `tests/test_collab_crypto.c` (roundtrips, tamper matrix, independent
      raw-sodium known answers) plus committed
      `tests/vectors/collab-crypto.json` for web parity. Room/wire slot ids
      capped at `CP_SLOTS_MAX` (0..15) to match the director.
- [x] Slot attribution end to end: M1 namespaced hap ids parse into
      `event.slot` in `audio_event_values` (single programs stay 0); the OSC
      gate passes the exact `host:port` target mirroring
      `osc_output_prepare` defaults.
- [x] Room composite + eval-apply in `src/collab.c`: slot table with
      per-slot remote flags, ascending composite, remote profile whenever any
      slot is remote, last-good substitution with one recompile, staging at an
      explicit `at_cycle` through `track_stage_program`, per-slot errors via
      `collab_room_slot_error`, fail-closed rejects. New
      `tests/test_collab_room.c` (composite order + slot tags on the queue,
      last-good survival, reject paths, consent store + persistence).
- [x] Consent store: per-capability exact-target room-scoped allowlist in
      `collab.json` (`collab_allow`/`collab_deny`/`collab_consent_reload`,
      atomic save, default deny, slot 0 exempt). Also fixed the shared
      `mkstemp` template (no `XXXXXX` suffix), which silently broke nick
      persistence too; the transport test now asserts the written file.
- [x] Client eval path over the network: auth with proof, `join` +
      `profile`, `eval_req` send + eval receive (decrypt, author check,
      per-slot seq gate, apply at the shared instant, ack), and the
      live-`eval` acceptance window (§8.7; stale/far-future drops in
      `collab_handle_eval`, replay paths bypass, flow-covered).
- [x] Client flow against the real director (`collab_join_room`,
      `collab_eval_send`, `collab_poll`): sealed nick profile, `joined`
      verify (e2e, epoch, opk) + per-slot `last_eval` replay with one
      staged activation, bogus-seal and duplicate-seq drops, member table
      with verified nicks and `member-N` fallback. New
      `tests/test_collab_flow.c` (Alice on the public API with a live
      engine + scripted raw Bob: join, eval both ways with slot tags on
      the queue, ack relay, drop paths).
- [x] Provisional room→local cycle mapping at join (anchor epoch to the
      local cursor; past instants activate now). M4 replaces it with the
      clock filter (drift, tempo skew, cross-machine delay, late_by).
- [x] `/collab` command family and the F2 `/nick` command (done:
      status/join/host/leave/allow/deny/tempo/solos + top-level `/nick`
      with sealed `profile_update` send); `profile_update` /
      `member_updated` flow (done: director relay added, client verify +
      store, test covers forged-profile fallback); consent UI basics
      (allow/deny) (done).
- [x] Room-wide solo union application incl. `solos_off` (done:
      `__compileSlots` flag, `collab_send_solos_off` owner command,
      director broadcast, client apply; e2e flow test covers off/on).
- [x] No-plaintext-on-LAN rules enforced client-side (verified, no new
      code: `ws://` stays on loopback/RFC1918/link-local without the
      explicit opt-in; the client never sends plaintext bodies — evals and
      profiles are always sealed, and the director rejects a plaintext
      `body` with `e2e_required`, now covered by a flow wire test).
- [x] MIDI output target plumbing (done: gate resolves the exact port —
      `midiport` value, `#N` number, `*` for a managed Carla project with no
      port, or `broadcast` for the default destination — and the flow
      test proves deny-by-default plus allow-`hw:1,0` end to end; caught a
      real test bug where double-quoted mini-parsed strings mangled the
      port).
- [x] Tempo grants (§14.2 owner-signed, needs M3 roles/certificates;
      director enforces owner-only until then).
- [x] Acceptance: loopback two-client test (typing converges ≤ 200 ms,
      same `at_cycle`, `room_us` within 20 ms, bad-signature/tampered frames
      dropped), nick generation/persistence/propagation, `test-security`
      extended. Covered: eval fan-out with the same instant (old + new
      loopback), tamper drops (binary sig + sealed control/frame matrix +
      flow drop paths), nick generation/persistence/propagation (incl. the
      profile_update verify roundtrip), and explicit timing gates. The flow
      now measures both typing directions (0.4/0.6 ms on loopback) and gates
      the fitted room offset/epsilon at 20 ms (`-18 us` / `59 us`); the
      impaired rows retain their own wider bounds. `test-security` targets
      pass.

### M3 — Rooms and identity (done: awareness delivery and snapshot compaction shipped in 43248d3)

- [x] Owner key storage (`rooms/<room>.json`, 0600, load-or-create) and
      per-room member keys (M0/M1).
- [x] Tempo grants (Q2): owner-managed holder lists with `tempo_grant`
      (whole-list replace, empty revokes), owner-signed
      (`tpc-tempo-v1` AD), director-enforced on `tempo_req`, non-owner
      grant attempts rejected, revoke tested end to end. `/collab tempo
      grant` in the TUI. (Grants bind to the room `opk`; full certificate
      chains arrive with invites below.)
- [x] Multiple rooms and slot ownership tracking (leave+join switches
      rooms; per-slot author, owner, mute, verified name). Slot roster (F9
      in Jam mode) + Ctrl+N/B focus + F5-to-focused + focus in status.
      Per-slot write attribution via author ids (flow test asserts owners).
- [x] Invite certificates (§14.2): owner-signed `tpc-invite-v1` minting
      (`collab_invite_create`, `/collab invite`), director table
      (create/list/revoke, `osig` checked at create), `auth{invite}`
      redemption (`osig` + `msig`, expiry/revocation/epoch/uses checked,
      uses consumed atomically), `auth` sig still required first.
      Listener invites redeem but cannot write (`eval_req` + binary relay
      refused with `perm`). `expires` is Unix seconds on both sides.
- [x] Client cert-chain verification (§14.7, §14.11): `opk` pinned from the
      invite link, else trust-on-first-use (fingerprint logged for
      out-of-band comparison); owner (`pk == opk`) and chained members
      verified, preshared members verified only under a weak pin; ghosts
      (no chain under a strong pin) are flagged (`UNVERIFIED` in
      `/collab status`, `[ghost]` in the F7 roster) and their evals are
      dropped. Member certs re-emitted in `joined`/`member_joined`.
      Covered by loopback (redeem, single-use exhaustion, revoke,
      listener bans) and flow (create shape, self/TOFU verify, rejoin via
      invite with pinned `opk`, ghost eval drop) tests.
- [x] Master seed, `POST /v1/rooms`, key epochs in headers.
- [x] Roles/ACLs on the director (§13.5): owner-or-editor `slot_create`
      (listeners refused), `owner?` (room-owner-only assignment) and
      `acl?` (`{write:[ids]}`, ≤16) on create/update, `acl` echoed in
      `slot_created`/`slot_updated`/`joined`, unified writable rule on
      `eval_req`/binary/slider (`owner > slot 0/editor > owner > share`,
      listeners never write), `locked` join gate (owner bypass, `locked`
      error code), `you.role` reports the certificate role. Loopback
      covers share/assign/moderate-refusal/listener-denial/lock.
- [x] Client ACL re-check on receipt against the announced ACL plus
      slot moderation UI (`slot create/mute`, `room_update` lock/quantum).
      `collab_author_may_write` mirrors the director rule (verified,
      owner/editor/listener roles, announced owner veto, shares, slot 0
      shared; unknown slots fail open, unknown authors fail closed) and
      gates `collab_handle_eval` plus an `collab_eval_send`/`collab_can_write`
      pre-check. Slot create/rename/delete/share/mute, lock and quantum
      send APIs; room lock/quantum stored from joined/room_updated with
      getters; room-wide mute filters at the composite output stage.
      TUI `/collab slot new|rename|delete|mute|unmute|share|<n>`,
      `/collab quantum`, `/collab lock`, richer `/collab status`
      (lock, quantum, mute, shares). Flow covers the rule matrix, share
      write/apply/hear, unshare refusal, mute silence + unmute, lock and
      quantum echo, slot delete.
- [x] Resume tokens + reconnect (§10.4): the rotated token from every
      `auth_ok` is remembered per session (cleared only by explicit
      leave); `collab_reconnect()` re-handshakes and re-auths with it,
      replays and re-syncs through the normal join path, and falls back
      to the original admission (owner proof or saved invite) when the
      token is dead. Per-slot author seqs and high-water marks survive
      same-room rejoins so post-resume evals are not mistaken for
      duplicates; they reset on room change or leave. Fatal protocol
      frames now abort the join-wait instead of idling to the deadline.
      `/collab reconnect` in the TUI. Loopback covers drop/resume/sync,
      token rotation and single-use; flow covers public-API resume
      (same member, state preserved) and restart fallback (room
      recreated, empty state, both peers rejoin).
- [x] Opaque store + `--state-dir` (director persistence across
      restarts): one JSON file per room (policy, clock epoch as
      `(c_e, cps)`, slots with ACLs/mutes/names/snapshots/logs/last-evals,
      invites, tempo grants), mode 0600, write-to-temp + rename, flushed
      on mutation at the 1 Hz sweep and on clean shutdown. Members and
      resume tokens are session state and are never persisted, so a
      restart means full re-auth and replay (§10.4 reconnect fallback).
      Load validates strictly and skips corrupt files with a warning.
      Loopback covers crash (SIGKILL, no clean shutdown) and clean
      (SIGTERM, sub-second mutation) restarts: slots, ACLs, shares,
      last-eval authors, binary snapshot/log replay, invite lifecycle
      state, policy, 0600 mode, and no room key in the store.
- [x] Rate limits (§13.6) and size caps (§7.1). Per-member per-kind
      token buckets (eval 2/s+6, tempo/admin 2/s+12, ping 4/s+16,
      profile 1/5s+2, sealed/slider 1/s+5, invite 2/s+10) with a shared
      1/s error throttle and a 30 s sustained-abuse close; each kind
      refills on its own clock so mixed traffic (eval + pings) never
      starves. Bursts were sized from measured honest flurries (loopback
      setup bursts; 3 admin ops within 114 us in the flow test's
      mute/lock/quantum sequence). Control frames over 16 KiB (non-eval),
      binary snapshots over 64 KiB payload, and RX frames over the
      1 MiB/1 MiB+20 hard caps close the connection (1008/1009); the
      eval_req 1 MiB composite boundary is pinned at unit level since no
      scripted client can single-send past ~128 KiB in one frame.
      Director closes now actually terminate (queued errors flush first;
      previously `lws_close_reason` alone never closed) and one message
      flushes per WRITABLE turn (back-to-back writes after a large send
      were observed going out unframed). `test_collab_limits` covers
      buckets/refill/throttle/close/recovery with fake clocks;
      loopback covers per-kind flood→single-rate-error→refill-recovery
      plus the close paths and a 100 KiB eval relay. Client and
      production transports reassemble split frames via `bytesleft`,
      not the CONT bit (libcurl splits without setting it).
- [x] Shared-document Yjs bundle: `js/collab.mjs` wrapper (pinned
      `yjs` 13.6.33, `y-protocols` 1.0.7, `lib0` 0.2.120) bundled by
      esbuild to committed `js/dist/collab.js` (QuickJS prelude shims
      `crypto.getRandomValues` and the y-protocols housekeeping
      interval; remote states never age out on their own until the host
      pumps timers). `test_collab_doc` drives two-doc convergence,
      UTF-16 ranged edits with multi-byte text, the §10.4
      diff/state-vector/merge primitives, snapshot restore, undo/redo
      and awareness set/apply under the vendored QuickJS (also runs
      under node and system qjs).
- [x] Client typing sync host (`src/collab_doc.{c,h}`): the bundled
      `js/dist/collab.js` runs in a dedicated long-lived QuickJS realm
      with a 32 MiB cap and a 10 s per-call budget; one Y.Doc per slot,
      byte<->UTF-16 conversion with boundary snapping, and the full
      `cd_*` API (apply/merge/diff/state-vector/snapshot/undo/redo/
      awareness). `test_collab_doc` covers the bundle scenario plus the
      whole C API (multibyte edits, kind=4 diff/merge/sv roundtrips,
      snapshot restore, error paths).
- [x] Client typing sync end to end: per-slot docs on the collab context,
      local edits -> sealed `kind=1` sends, verified remote `kind=1`/
      `kind=3` apply with byte-offset deltas in a bounded UI outbox.
      `test_collab_flow` checks Alice->Bob seal verification, Bob->Alice
      apply/deltas (including UTF-8), snapshot overlap, empty-edit no-send
      and ghost-update rejection; the focused collab suite is 10/10 and
      `test-security`/`test-security-sanitize` pass.
- [x] Reconnect diffs (`kind=4`): verified snapshot/log replay is merged
      before diffing, local docs and the binary sequence survive transport
      drops, and offline edits converge on the peer. `test_collab_flow`
      covers drop/resume/offline-edit kind=4; `test_collab_doc` covers the
      empty-state-vector lost-store heal.
- [x] Kind=2 awareness wire delivery: dedicated room-wide awareness doc,
      bounded single-record validation, full-u32 member/client binding,
      listener relay without persistence, 10 Hz coalescing, 15 s heartbeat,
      reconnect reannounce and member-left cleanup. Director `snapshot_req`
      compaction freezes `upto` plus an arrival cutoff, preserves later
      low-sequence updates, falls back after 30 seconds and refuses updates
      at the 256-entry hard cap instead of evicting. `test_collab_doc`,
      `test_collab_proto`, `test_collab_crypto` and `test_collab_loopback`
      cover the wire, crypto, relay and compaction boundaries; `test_collab_flow`
      covers the live client `snapshot_req` flood/answer/verify round-trip
      with suffix cleanup.
- [x] Remote cursors: the focused-slot editor publishes
      `{slot,cursor,anchor}` over kind=2 awareness at 10 Hz, draws remote
      carets and selection tints in each member's director-assigned color,
      and puts a short nick tag at the cursor line's right edge.
      `test_collab_flow` checks per-member colors; `test_terminal_render`
      checks wrap/scroll mapping, selection cell ranges and the stain
      primitive.
- [x] Director native TLS (`--cert`/`--key`), client certificate chain and
      hostname verification (never disabled), optional mTLS
      (`--client-ca` + client cert/key), and plaintext refused on non-loopback
      binds unless `--insecure-lan` is explicit. `test_director_tls` generates
      an isolated CA/server/client fixture and covers trusted/untrusted chains,
      hostname mismatch, mTLS acceptance/rejection, plaintext-on-TLS and
      wildcard/private bind refusal; added to `test-security`. Focused
      collab/TLS suite: 11/11; `test-security` and
      `test-security-sanitize` pass.
- [x] Invite link joins: strict bounded `https://`/`tompouce://` parsing,
      canonical base64url/base32 validation, duplicate/unknown-parameter and
      embedded-NUL rejection, `join_handler` host allowlist/confirmation
      policy, and consent showing host/room/owner fingerprint without secrets.
      `--join`, `:join`, `/join` and `/collab join <link>` share the same join
      helper. `test_collab_link` covers codec/policy/CLI consent;
      `test_collab_link_tui` drives all three TUI aliases in a real PTY.
      Focused collab/TLS/link suite: 13/13; `test-security` and
      `test-security-sanitize` pass; `WITH_COLLAB=OFF` builds cleanly.
- [x] Owner-link restore: `/o/<room>` owner seeds authenticate the joined
      session, pin `opk`, persist atomically to the room's 0600 owner-key file,
      survive explicit leave and remain available for admission fallback after
      a director restart. Existing different/corrupt owner keys fail before
      network activity. `test_director_tls` covers real TLS join, file mode/
      contents, re-restore and restart fallback; `test_collab_link` covers
      conflict/mismatch preflight and `test_collab_link_tui` covers owner
      consent. The `tompouce://` OS handler itself is M6/Phase 5 per §6.4.
- [x] Shared-document editor UI: focused slot loading, UTF-8-safe local diff
      capture, ordered remote delta apply with cursor/selection remapping,
      read-only mutation guards, local-origin Yjs undo/redo, and local buffer/
      history stash-restore on leave or room change. `test_editor` covers
      minimal diffs, delta validation/application, remapping, undo suppression
      and read-only guards; `test_collab_flow` covers public Yjs undo/redo.
      Focused editor/collab/TLS suite: 14/14; `test-security` and
      `test-security-sanitize` pass; `WITH_COLLAB=OFF` builds cleanly.
- [x] Slider events (cap `sliders`) (§9.4): sealed type-6 records carry the
      slot-relative source site, value and a rational `at_cycle` computed
      with the eval lead and a 1/8-cycle grid when live, room quantum
      otherwise. The generator applies them to the query-time bank at that
      cycle with window splitting; no program re-evaluation. Author and
      receiver checks include verified member, slot ACL, epoch, finite
      bounded values and a bounded activation window. Director relays
      `author`; lobbies use plaintext records by design. Covered by crypto codec
      round-trip/rejection cases, the scheduler cycle-boundary regression,
      and a live director flow with both slider directions.
- [x] Two-PTY Jam session coverage: `tests/test_jam_session_tui.py` starts a
      managed local director, joins a second TUI with a short code, runs shared
      evals both ways, verifies per-slot typing sync in the real editor, a
      tempo change, `/collab reconnect` and `/collab leave`. The leave step
      caught that `collab_member_ids()`/`collab_member_count()` still counted
      members flagged `left`, so the F7 roster kept showing departed members;
      both accessors now skip them.
- [x] Acceptance: brief §19 Phase 2 list (listener cannot write, ghost member
      detected, single-use invites, kick → rekey, 10-minute fuzz clean).

### M4 — Clock sync and latency (done, brief Phase 3)

- [x] `collab_clock.c`: offset/drift estimation, audio↔monotonic↔room-cycle
      mapping, correction policy; epoch tempo changes; `L_out` + `L_user`.
      (done: pure offset/drift estimator + `test_collab_clock` landed,
      client `ping`/`pong` sampling and auto-schedule (16-ping join burst,
      2 s cadence, 500 ms step cadence) wired with `test_collab_flow`
      auto + explicit round-trips; audio↔monotonic fit (MAD-robust LS,
      silent-pin, trust gate) and `cc_correction` slew/re-anchor policy
      unit-tested; generator (m,a) sampling, S(c)->m(S)->a(m) mapping,
      anchor alignment and per-window correction (dead band, capped slew,
      re-anchor incl. tempo epochs) wired with `test_collab_flow`
      alignment and tempo re-anchor round-trips; status UI wired;
      tempo `next`-announcement pre-staging landed; director-sent
      `ping_req` landed; loopback runs impaired through `netem_proxy.py`;
      `TOMPOUCE_COLLAB_CLOCK_SKEW` hook landed with divergent-clock flow
      coverage; soak gate landed as a `TOMPOUCE_SOAK_SECONDS`-gated flow
      phase (off in ctest; nightly runs 1800 s); two-machine procedure
      landed in `docs/collab.md`; full 120 s matrix landed via
      `scripts/netem-matrix.sh`).
- [x] Tempo epoch application (§8.5-8.6): applied clock epochs update the
      joined epoch (c, t_us, cps, seq); the generator re-anchors at the
      next integer cycle on change and calls `audio_set_bpm(cps*240)` at
      the split so engine/effect tempo and F4 agree with the room.
      `test_collab_flow` covers a 0.9/restore-0.7 tempo re-anchor
      round-trip including engine-tempo agreement.
- [x] Status-line `±ε` and the F4 block: `collab_clock_status()` segment
      (`…` syncing/unfitted, `⚠` past 25 ms epsilon or 200 ppm drift, else
      `⇄` plus ±epsilon) in the Jam status text, clock/audio lines in
      `/collab status`, and a Jam clock line in the F4 state pane.
      `test_collab_flow` asserts the live `⇄` segment.
- [x] `L_out` + `L_user` plumbing (§8.5): new
      `audio_output_latency_seconds()` (OpenAL exact buffer math,
      JACK/ALSA via `Pa_GetStreamInfo`, PulseAudio via server query under
      the mainloop lock, PipeWire graph delay under its thread loop; NaN
      when inactive/unmeasured/negative), ±500 ms per-backend trim in
      `collab.json` with `/collab latency [ms]` management, and
      `collab_latency_total_us()` (measured or 20 ms default, plus trim,
      1 s cache with prompt trim invalidation); the generator schedules
      against `a_sch` with the real total. `test_audio_output` covers
      NaN-when-idle plus the PortAudio accept/negative/closed matrix via
      fakes; new `test_collab_latency` covers trim bounds/persistence/
      reload/total math; `test_collab_flow` covers a +50 ms trim round-trip
      end to end.
- [x] Tempo `next`-announcement pre-staging (§8.5): the announce stores
      a staged epoch without switching; the generator applies it exactly
      at `c_b` with no poll in between (applied broadcast lands as a
      no-op triple-equal), then re-anchors through the normal
      epoch-changed path. `test_collab_flow` covers the staged switch
      with a shared continuous test audio clock so the (m,a) fit stays
      trusted across the realtime/nopoll boundary.
- [x] Director-sent `ping_req`/`pong_req` round (§8.2 Phase 3): the
      director pings each joined member every 2 s on its own clock; the
      client echoes `d0` immediately. The director keeps the last-32
      minimum per member, halves it for the one-way delay (650 ms cap,
      >5 s implications discarded as clock garbage), and broadcasts the
      room maximum as `clock.max_delay_ms`. Client `t0` values no longer
      feed the room's delay at all. The 1 s lead cap is unchanged.
      Covered by `test_collab_loopback` (ring min/slide/cap/garbage/max
      units plus a live ping-reply-clock round-trip) and
      `test_collab_flow` (client stores the broadcast maximum).
- [x] Acceptance: `test_collab_clock` (netem matrix landed at filter
      level: LAN/broadband/long p95 pair-difference plus absolute error
      within the §17.3 targets, asymmetric bias documented near asym/2
      with epsilon cover, burst stalls gated with zero re-anchors and
      sub-5 s recovery), userspace `netem_proxy.py` landed with its
      echo-server self-test, loopback drives both scripted clients
      through it on the broadband row (client-measured ping RTT proves
      the impairment is in-path, director-measured `max_delay_ms`
      reflects the 40 ms round trip, eval lead follows). The full
      1800 s steady-state run (two warmup evals) held p95 16 us / max
      19 us / eps 57 us / drift 0.2 ppm with 0 re-anchors; 63 soak evals
      activated at the same instant and the run exited 0.
      `TOMPOUCE_COLLAB_CLOCK_SKEW` hook covers divergent clocks (+10 s at
      +200 ppm: offset absorbed to microseconds, drift measured,
      alignment and trust hold); the two-machine alignment procedure is
      in `docs/collab.md`; the full 120 s end-to-end matrix
      (`scripts/netem-matrix.sh`) passes all five rows: LAN p95 0.5 ms,
      broadband 3.6 ms, long 3.9 ms, asymmetric bias ≈15.5 ms
      documented, burst six stalls with zero re-anchors.

### M5 — Samples and sharing (done, brief Phase 4)

- [x] Bank-set digest, sealed manifest exchange, SHA-256 verification,
      `websamp_prefetch()`, mismatch warnings. (done: `cs_bank_digest()`
      canonical lock-file SHA-256 plus installer lock-file copy landed
      with `test_collab_samples`; `cs_manifest_build()` sealed-manifest
      record plus `cs_manifest_parse/hash/check` landed with round-trip,
      strictness and avalanche coverage; sealed type-5 announce on
      synced/member-joined plus per-member mismatch store landed with
      `test_collab_flow` matching/diverging coverage; file-level
      `{"v":1,"entries":[...]}` publish/store/query landed with
      `test_collab_flow` 2→1-entry update, unknown-version drop and
      per-file hash-check coverage; `websamp_prefetch()` (policy +
      download path, cache-hit fast path, `websamp_cached_path()` lookup,
      call/ok counters) plus the pre-activation hook in
      `collab_room_apply()` (union of remote authors' manifests, miss
      still stages on the lazy-load path) landed with
      `test_websamp_security` hermetic fetch/cache/policy coverage and
      `test_collab_flow` prefetch-trace assertions; per-entry mismatch
      store (`collab_samples_entry_mismatches()`,
      `collab_samples_any_mismatch()`, fresh-manifest and
      matching-check recovery) surfaced in the status bar
      (`⚠samples`) and `/collab status` (per-member bank verdicts,
      prefetch counters, entry list) landed with `test_collab_flow`
      match/flip/clear lifecycle coverage. The producer is wired: after
      each staged room eval `collab_samples_publish_loaded()` snapshots
      the explicit sample slots through `websamp_manifest_entries()`
      (cached files only), publishes only when the snapshot changes, and
      `test_collab_flow` proves Alice's sealed manifest reaches Bob.
      `__compileSlots` now accumulates sample maps from every slot
      instead of keeping only the last slot's).
- [x] Optional user-sound sharing through the director blob store as
      ciphertext, self-hosted only (D6). (done: `user_sounds_slot_count()`
      plus `user_sounds_slot_file()` per-slot resolution landed with
      hermetic `user_sounds` coverage against a fixture store;
      `cs_blobmap_build/parse/find()` sealed sha256→blob-id record landed
      with round-trip, ordering, strictness and lookup coverage; in-memory
      opt-in blob store (`director/blob_store`, 2 MiB/file and 16 MiB/room
      caps, replace accounting, per-room drop/reset, `--blob-store` flag
      default off) landed with hermetic `blob_store` cap/isolation
      coverage; peer fetch transport (`PUT/GET /v1/blob/<id>?room=…`
      with resume-token bearer auth, read-only token checks, per-room and
      per-id validation, 2 MiB and room-cap enforcement, blobs dropped
      with the room) landed with end-to-end `blob_http` coverage
      (disabled-mode 404s, auth failures, cap rejects, byte-exact
      round trip and replace, token still valid for WS resume); per-member
      blob-map receive/store (`collab_samples_publish_blobs()`,
      `collab_samples_blobmap()`, member_joined re-announce, sealed
      `{"v":1,"blobs":[...]}` type-5 branch) landed with `test_collab_flow`
      2→1-entry update, unknown-version drop and `cs_blobmap_find()`
      fetch-key coverage; client fetch (`collab_samples_fetch_blob()`:
      ws→http derivation under the transport policy, resume bearer, 2 MiB
      bound, size+SHA-256 verify-before-surface) landed with
      `test_collab_flow` byte-exact, unknown-id, tampered-bytes and
      oversize-claim coverage; hook wiring (`collab_samples_fetch_blob()`
      on URL-miss via the author's sealed blob map), verified-bytes
      import (`user_sounds_import_bytes()` hash-addressed, confined,
      atomic index.json, next-slot-only), and bounded missing-sound
      list with `⚠samples` status bar plus `/collab status` detail all
      landed with `test_user_sounds` importer coverage and
      `test_collab_flow` hook import + missing coverage. The producer now
      uploads each opted-in sound as sealed subkey-3 bytes, publishes the
      blob map, and names the slot in the manifest; `/collab share` and
      `/collab unshare` are the per-room opt-in. `test_collab_flow` covers
      upload, decrypting fetch and import; the PTY case covers the TUI
      command).
- [x] Companion asset allowlist (`/assets/<room>/`, unveil-style boundary):
      `companion.py` serves only plain allowlisted file types from a
      resolved per-room directory, refusing traversal, symlinks, hidden
      names and unknown rooms; Host/CSP checks still apply. Covered by
      `RoomAssetsTest` in `test_companion.py`.
- [x] Acceptance: pre-activation prefetch proven by trace, mismatch and
      differing-locks warnings, no names/URLs/digests in director
      logs/store (sealed records, opaque blob ids; transport and store
      tests cover the reject paths).

### M6 — Web front end (done, brief Phase 5)

- [x] `web-collab/`: create-room, owner console, invite landing, join-with-code,
      QR, CSP/SRI, assets embedded in the director. (done: static
      `web-collab/` join landing with strict fragment parsing, non-secret
      consent summary, native tompouce:// hand-off, SRI manifest generated
      by `build.mjs`; create-room page with pinned libsodium-wrappers-sumo
      for local owner-key generation; owner console with local invite minting
      and copyable revoke/lock commands; pages served from the director
      binary via embedded `/j/*` and `/o/*` routes with the full CSP header
      set. `web_collab` browser harness verifies CSP/SRI, fingerprint
      vectors, create + owner invite flow and zero fragment traffic. QR
      codes are now shown on the invite landing page via pinned MIT
      `qrcode-generator@2.0.4` (bundled with SRI, matrix verified in the
      browser harness); the QR encodes the same tompouce:// hand-off for a
      second device, not for a TUI scanner. Join-with-code is implemented:
      director `GET /v1/codes/<code>` serves only the passphrase-wrapped
      blob with bounded KDF parameters and an indistinguishable decoy for
      unknown codes; the landing page unwraps locally with pinned
      libsodium and verifies the code/passphrase flow in the browser
      harness. Owner actions now call a challenge-authenticated API:
      `GET /v1/owner-challenge`, `POST /v1/invites`, invite revoke and room
      lock, signed with Ed25519 over domain-separated messages; no owner
      seed is sent. `test_director_api` covers the signature contract and
      the browser harness verifies all three calls. No M6 work remains).
- [x] Invite lifecycle (expiry, single/multi-use, revocation, epoch binding)
      and join codes (`GET /v1/codes`, decoys, KDF limits). (done: the
      director-side `GET /v1/codes/<code>` endpoint, bounded in-memory code
      store, decoy response and KDF limits landed with `test_director_codes`
      store coverage and browser-harness unwrap coverage; owner-console
      wiring, expiry/use accounting and revocation handled by the
      authenticated API and existing WS redeem checks).
- [x] `tompouce://` handler: `--join`, installer/AUR/AppImage registration,
      always-prompt rule; `/collab invite --qr`; `docs/collab.md` user guide.
      (done: `--join` validates links and prompts
      unless a host is explicitly allowlisted (`test_collab_link`/
       `collab_link_tui`); the installer, AUR and AppImage desktop entries
       now register `x-scheme-handler/tompouce` with `Exec=... --join %u`,
       so every scheme launch goes through consent. `test_install` covers
       the registration. `/collab invite --qr` renders the canonical link
       through a pinned QR encoder on a private stdin pipe (no secret in
       argv or logs), with `qr_render` vectors and TUI argument coverage;
       `docs/collab.md` now has the Jam user guide).
- [x] Acceptance: browser-harness end-to-end join, server-blindness recording
      proxy (no `K`/seeds/phrases/fragments in traffic or logs), CSP lint,
      shared C/web test vectors. (done: `web_collab` harness covers the
      invite landing's CSP/SRI, fingerprint vector and no-fragment-traffic
      proof; shared C/web link vectors live in
      `tests/fixtures/collab-link-vectors.json` and are checked by both
      `collab_link` and `collab_link_vectors`; `collab_acceptance` drives
      a real browser through a recording proxy in front of a spawned
      director and verifies no fragment secret reaches traffic or logs.
      All three acceptance items are now covered).

### M7 — Hardening and launch (done, brief Phase 6)

- [x] Kick/ban with key rotation, `/collab rotate`, snapshot re-upload,
      pending-rotation UX; complete consent UX; strike rule; `state.json` and
      save-file protections; `/collab lock`; ban by key and source prefix.
      (done:
      `/collab rotate` mints a fresh room key, seals one envelope per
      member, signs the sorted entries with the owner key, bumps the
      director epoch, broadcasts the rekey, clears old-epoch ciphertext
      and asks for fresh snapshots; clients install their envelope,
      clear pending state and show `⚠rotate`. `test_collab_crypto` and
      `test_collab_flow` cover the signature/envelope and epoch flow.
      Kick/ban use owner-signed v2 certificates (action-bound), a bounded
      in-memory removal/ban list persisted in the room store, and kick
      admission is blocked until the next epoch. A 30 s grace keeps the
      previous frame key accepted after rotation; old-epoch frames are
      relayed but not persisted. Permanent bans record the target's
      normalized `/24` or `/56` source prefix; new keys from it are
      refused while the owner key, current members and owner-used
      prefixes are exempt. Strike accounting resets after its 10 s window
      and is unit-tested in `director_load`. The first denied remote
      capability now raises an interactive allow/deny prompt for its exact
      target (OSC, MIDI, LV2, samples, Csound, Hydra); `Y` allows for the
      room, `n`/Esc denies for the rest of the process, and grants keep
      their persisted `allow` form scoped by director and room id. While
      any remote body is present every
      event slot is gated, so shared slot 0 and forged hap ids cannot
      bypass a gate. `test_collab_flow` covers the pending request,
      refusal suppression and allow; `test_collab_room` covers remote slot
      0 and the forged-id path; `join_code_tui` covers the prompt and
      answer end to end. T6 below covers state/save protections.)
- [x] Public-instance controls: adaptive 16/18/20-bit PoW, `POST /v1/rooms`,
      `--trust-proxy` per-prefix buckets (30 PoW/min, 5 creations/day), the
      20-active-rooms-per-prefix cap, `/about` asset hashes, public `/about`
      routing on castor, the 256 MiB store backstop and director event-log
      redaction are implemented; idle expiry, metrics and health exist.
- [x] Config file (`--config`, installer `--config`), `store_total_bytes`
      backstop and unified `room_creation = open-pow|invite-only|closed`
      (`--room-creation`, `--store-total-bytes`).
- [x] Invite-only room creation: single-use 64-hex tokens from
      `creation_tokens_file`, enforced on `POST /v1/rooms`; the client sends
      `TOMPOUCE_COLLAB_CREATION_TOKEN`.
- [x] SIGHUP config reload: atomic `room_creation`, `store_total_bytes` and
      token-file rotation, used tokens stay used, invalid reloads are
      rejected without changing live settings; OpenBSD rc.d and systemd
      templates send `SIGHUP` on reload.
- [x] Director load shedding: the 1 Hz sweep samples event-loop lag;
      above 50 ms new `auth`/`join` frames get `error busy` and
      `POST /v1/rooms` gets 503 `busy` while existing rooms continue.
      `/metrics` exposes lag, shedding and refused joins; per-connection
      TX queues stay capped at 64 MiB and the session table at 4096.
- [x] Runtime transport limits: `max_connections` (1..4096) and
      `max_queued_bytes` (4096..64 MiB) in the config file, CLI and SIGHUP
      reload.
- [x] Configurable room limits: `max_rooms` (16..512),
      `room_idle_days` (1..365), `max_members_per_room` (1..16) and
      `invites_per_room` (1..64) in the config file, applied at startup and
      on SIGHUP. `max_members_per_room` is a hard ceiling at join time and
      for owner `room_update`, not just a new-room default. `director_config`
      covers parsing/bounds and `director_admin` covers the runtime cap, idle
      override, member ceiling and invite cap.
- [x] Remaining director configuration is explicitly scoped out: listen
      address, state directory, TLS and blob storage stay service flags;
      eval lead/compile allowance and invite TTL are client-side policy;
      per-slot/per-room store byte caps are not enforced yet, so they are
      not exposed.
- [x] Bounded director fuzz/load harness (`director_fuzz`): 64 sessions
      and 64 KiB per-connection queues under the test compile, 100k mutated
      control/binary frames by default, session/queue/RSS assertions, and
      `TOMPOUCE_FUZZ_SECONDS` for a longer soak. The
      `test-director-fuzz-sanitize` target runs the same harness under
      ASan/UBSan; a 30 s run handled 28.9M frames with a 488 KiB RSS delta.
- [x] §13.7 review: `docs/security-review.md` maps T1–T35 to tests or
      written rationale, with the remaining partial/open rows called out.
- [x] Dedicated mDNS/UDP discovery parser fuzz (`collab_lan_fuzz`): includes
      the parser source, mutates a real announcer packet plus random DNS/UDP
      frames, and exercises the DNS readers, response/service-query parsers
      and UDP JSON path. 200k normal frames and a 10 s ASan/UBSan run
      (6.1M frames) are clean.
- [x] 30-minute director soak: 2,250,180,166 frames (1.25M frames/s),
      RSS high-water delta 4,992 KiB, exit 0.
- [x] T6 collab-origin persistence: `state.json` is skipped in Jam
      rooms; `/collab save` and joined MCP saves write the marker;
      autoloaded tagged state is skipped and explicit loads warn.
      `test_songfile` and `test_editor` cover the markers/restore path.
- [x] T8 quarantine/resync: `resync_req` asks another writer for a full
      snapshot, the status line and F9 show `⚠resync`, and the state clears
      when the snapshot applies. `test_collab_flow` forces the timeout and
      verifies the peer recovery.
- [x] Live-instance recovery harness: `tests/test_collab_live.c` creates a
      disposable room, syncs a >64 KiB document, forces a deadline and
      verifies kind 5 recovery plus owner room deletion. It skips without
      `TOMPOUCE_LIVE_URL`; documented in `docs/hosting.md` §8.1.
- [x] LAN discovery first slice: director node name/fingerprint + mDNS
      announcement, UDP 5354 fallback, `GET /v1/rooms`, `/collab scan
      [node]`, public-lobby join and private-room labels without ids.
      `test_collab_lan` and `test_collab_lan_join` cover the round-trip.
- [x] LAN private invite links: `collab_invite_link` emits `http://` for a
      `ws://` director (native links use `p=1`), `cl_parse_link` preserves
      the plaintext scheme, and `/collab invite editor --link` prints the
      link for `/collab join <link>`.
- [x] Finish LAN hosting: `/collab scan` opens an interactive node and
      public-room picker (Up/Down/PgUp/PgDn, Enter, Esc); private rooms
      refuse without an invite. Managed local director, `/node servername`
      (runtime admin-socket rename), the short join-code handshake
      (`--code`/`/collab join-code`, client wrap/unwrap, director code-store
      linkage) and IPv6 mDNS are done. `tests/test_scan_picker_tui.py`
      covers selection through the PTY.
- [x] §13.7 dynamic-input checks: `web_collab` renders a hostile
      director-provided lobby name literally with no elements or handlers,
      and `join_code_tui` opens F7 with two identical nicks and asserts two
      distinct rendered key fingerprints (T31/T35).
- [x] Relayd front-door checks: `scripts/relayd-staging-check.py --quota`
      passed against `bakery.andrath.nl` on 2026-12-07. It covered TLS 1.3,
      rejection of TLS 1.2, HSTS/CSP, aggregate health/metrics, the `/v1`
      WebSocket upgrade and a per-prefix `/v1/pow` 429. Proxy log redaction
      still needs operator-side verification (below).

### M8 — Flok bridge (done, stretch, brief Phase 7)

- [x] Client-side Flok bridge (§16.2) with the always-on remote profile and
      the public-session warning; docs state phase is not aligned with
      browser peers. (done: `js/collab.mjs` carries the bounded Yjs/pubsub
      adapter, `src/collab_flok.c` opens `/doc/<session>` and `/pubsub`,
      drives sync, maps `strudel` docs to slots 1..15, publishes edits/evals
      and reports text/eval callbacks. `/collab flok <ws-url> <session>`
      warns that Flok sessions are public, then wires the docs into
      `collab_room_apply` with every slot remote and logs per-slot profile
      denials; `/collab flok off` restores the local editor.
      `js/test-collab-flok.mjs` covers the protocol;
      `tests/test_collab_flok.py` covers the bridge against a minimal
      Flok-compatible server; `tests/test_collab_flok_real.py` and
      `tests/test_collab_flok_tui.py` pass against the published
      `flok-server` 1.3.0 with a browser-side peer, including the local:
      denial under the forced remote profile. Flok still has no shared
      clock, so each side keeps its own; that limitation is documented.)

### Cross-cutting (ongoing)

- [x] Docs synced for the shipped Jam mode: the design brief, `docs/collab.md`,
      README, GitHub Pages (`site/`), the Bakery guides and the wiki now
      describe the implemented flow, current commands and verification.
      Wiki mirror pushed (`29d8dda`); Pages deployment succeeded.
- [x] Bakery ops go through Salt only (no hand edits on castor): relayd
      `/about /j /o /v1` + WebSocket routing is Salt-applied and live-checked;
      URL/path log redaction and response headers (`Permissions-Policy`,
      `frame-ancestors`) are checked. The 2026-12-08 audit found httpd's
      `log style forwarded`; the Salt fix uses `no log` on the default
      redirect server and `log style connection` in `listen.conf`, and the
      post-fix canaries leave no room id or `Referer` in the logs. Reference
      spec in §18.4 (verified against the live castor configs and the OpenBSD
      8.0 man pages). Director-side headers already ship from `web_http.c`.
- [ ] Remaining `VERIFY` items and the audio-comparison gates stay green;
      small committed JS bundles stay out of `git diff` whitespace checks
      per `AGENTS.md`. `docs/collab.md#verify-results` records every
      appendix-B item. All items are now recorded: V10 retired, V6 not
      applicable (no yffi), and V14 verified after the Salt log fix: the
      front door passes and post-fix HTTP/HTTPS canaries leave no room id or
      `Referer` in the access log or relayd syslog. Two pre-fix room-id
      entries remain in the current access log until rotation. V2 is
      verified on this host: real TUI streams measured PipeWire 2.7 ms,
      PortAudio ALSA 23.2 ms, PortAudio JACK 0.0 ms and OpenAL 11.6 ms;
      PulseAudio used the documented 20 ms fallback when its timing query
      returned no data. V12 is verified: the symbols exist in 1.0.16, but 1.0.20
      is retained for the `crypto_core_ed25519_is_valid_point()` security
      fix. V11 is verified by
      `bench-collab-compile`: a 16-slot remote-profile compile was p95
      95.1 ms across three runs, well inside the 350 ms allowance.
      V13 is verified with a source-built libwebsockets 4.5.8 configured
      with `-DLWS_WITH_HTTP2=OFF`; the installed distro package defines
      `LWS_WITH_HTTP2` and is rejected by the
      `-DTOMPOUCE_REQUIRE_LWS_NO_HTTP2=ON` guard. Certificate reload is
      covered by `director_tls`.

## Code quality

- [x] Code style sweep. Audit the C sources against AGENTS.md: KNF style,
      `switch`/`case` instead of large `if`/`else` chains, C11 facilities where
      they fit, focused functions and state owned by its module. Converted:
      `audio.c` note parsing, drum token/instrument dispatch, LFO wave/target,
      oscillator DSP selection and pattern distortion variant/table dispatch;
      `tui.c` search-mode keys, the `/command` table/switch, the file-palette
      and command-input keys, and the main editor key dispatch;
      `mcp.c` tool plus `music_track` action dispatch; `dsp.c` FM shape
      selection; `sampler.c` drum slots; `websamp.c` note names; `midi.c` ALSA
      event dispatch. A contiguous-run audit converted the main dispatch
      chains; two local ladders remain in `src/collab_link.c` (fragment
      parameter bits) and `src/js_audio.c` (LFO target selection), not
      broad action dispatch.

## Terminal blockers awaiting upstream

Large paste flood/drop and split-UTF-8 hangs await Notcurses
[#2948](https://github.com/dankamongmen/notcurses/issues/2948), related to
[#2548](https://github.com/dankamongmen/notcurses/issues/2548), and
[#2947](https://github.com/dankamongmen/notcurses/issues/2947).
Retain system Notcurses and its protocol ownership; do not add local fixes while
upstream fixes are pending. Keep `tests/test_paste_stress.py` reproductions
separate from maintained acceptance cases and report failures honestly.

- [x] Low priority: verified the split-UTF-8 fix for
      [#2947](https://github.com/dankamongmen/notcurses/issues/2947) (PR #2954,
      commit `2cb71b8`, milestone 3.1.0) in an owned build: the upstream
      `input-utf8-split` ctest passes and the 4096 × U+65E5 pipe finishes
      (exit 0), while the same input against the parent commit hangs (timeout
      124). The system Notcurses and its protocol ownership are untouched, and
      the `tests/test_paste_stress.py` reproductions stay separate from
      maintained acceptance cases. The confirmation was posted to the issue by
      the reporter ([comment](https://github.com/dankamongmen/notcurses/issues/2947#issuecomment-7023660207)).
      The paste flood/drop issue [#2948](https://github.com/dankamongmen/notcurses/issues/2948)
      remains open and must be tracked separately.
