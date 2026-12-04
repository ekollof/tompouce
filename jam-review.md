# Jam slider hardening review

Reviewed `7840d37` and the room-clock, staged-evaluation, and director paths
used by collaborative sliders. The changes are in the working tree for
review.

## Findings and changes

| Severity | Finding | Change |
| --- | --- | --- |
| High | The client treated a director-supplied `owner` role as an ownership grant. Slider writes to an unannounced nonzero slot also inherited a permissive fallback. | Ownership now requires the verified room owner key. Slider authorization also requires a known owner or share for a nonzero slot, except for the verified room owner. A member reported as departed cannot send live slider records. |
| High | The generator read the slider queue count before locking. Concurrent insertion or drain could invalidate the insertion index and the length passed to `memmove`. | Queue validation, insertion, boundary selection, and due-event application use the same mutex. A queue generation invalidates in-flight drains on room reset or key rotation. |
| Medium | A frame could be queued again after consumption. A director rate rejection could also leave the sender with a live change or rewritten source that peers never received. | A bounded, room-scoped replay cache remembers authenticated records through the receive window. The sender queues the same verified relay as peers and only then confirms the editor literal. Directors advertise `slider-echo` so clients can detect support. |
| Medium | The codec accepted incomplete validation of numeric tokens and trailing input. The surrounding cycle parser cast the denominator before bounding it and could accept a fractional denominator. | The codec requires one complete version-1 object, exact integer routing fields, one finite value, a site below the slot source cap, and an allowed power-of-two denominator. Rejected records leave outputs untouched. Control envelopes reject duplicate keys and embedded NULs, while the receive path checks alignment by integer divisibility. |
| Medium | Query lookahead could consume a slider at the end of the old program's segment. An event-level tempo change could extend a query past a slider or staged-program boundary. | The generator applies due values at the start of the segment that owns the signed cycle. Tempo re-queries honor the next hard boundary. Sliders wait for the room audio mapping when joined. |
| Medium | Composite slots reused the same local slider IDs. C also interpreted stored byte origins as UTF-16 offsets when mapping a slot back to its source. | The runtime namespaces slider bindings by composite UTF-16 origin. C maps them back to slot-relative bytes, and keyboard and mouse controls require a mapping into the active writable editor slot. |
| Medium | The relay accepted oversized or malformed slider envelopes, and transport diagnostics could include peer metadata. | The director checks membership, write permission, base64 size, and sealed epoch or plaintext schema. It sets the author from the connection and retains the existing shared message-rate bucket. Logs use application error codes and generic transport diagnostics. The director never opens the sealed record. |

## Boundaries

- The clock and slot ACL announcements still come from the director. A sealed
  record authenticates its room, key epoch, type, slot, and author key. The
  protocol has no signed ACL revision, evaluated-source revision, or transport
  incarnation in the slider record.
- Replay tracking is in memory and bounded. The cycle window and key epoch
  reject records outside their current scope. A process restart or a room-clock
  rewind after a fingerprint has expired can reopen an old cycle window.
- A record received after its query window has already been accepted can affect
  the next eligible query. Previously accepted notes keep the controls they were
  scheduled with. Slider application runs on the generator thread outside the
  audio callback.
- The plaintext lobby path shares authorization and receive-window checks.
  The TLS lobby fixture covers plaintext relay, refusal of an unowned slot,
  confirmation of the author’s literal, and queue cleanup on leave.

## Verification

- Rebuilt the Strudel bundle, engine, director, and requested test targets
  with warnings treated as errors.
- Passed all 10 focused CTest cases covering sealed flow, the record and wire
  codecs, staged scheduling, the editor, JavaScript, the room clock, links,
  live sliders, and the TLS director with a plaintext lobby.
- Passed `test-security`, `test-security-sanitize`, and the authored
  whitespace check.
- Passed the installer smoke test in a disposable prefix using the existing
  private Csound dependency. The user-local launcher resolves to
  `~/.local/lib/tompouce/tompouce`. Installation verification used the
  disposable binary and kept the review changes in the checkout.
- The full suite and the known `test_collab_loopback` link failure were
  outside the verification run.

## 2026-12-04 Jam recovery review

Reviewed `dd0ed50` and `1a6f9a5` including the CRDT host, room replay,
director rate and storage paths, key rotation, the editor, and the open
items in the security matrix.

### Findings and changes

| Severity | Finding | Change |
| --- | --- | --- |
| High | Recovery and compaction shared kind 3. A recovery snapshot from the chosen compactor could replace the stored checkpoint and satisfy its pending cutoff without checking the frozen marks. | `director/session.c` and the wire codec now use a negotiated kind 5 reply for recovery. The director accepts a single current-epoch reply from the selected writer within five seconds and forwards it only to the requester. Kind 5 never replaces the stored checkpoint or advances compaction. |
| High | A CRDT decode or apply failure during replay aborted sync for the whole room, including slots with valid history. | `src/collab.c` quarantines the failing slot, frees its replay and continues the rest of room sync. The earlier write and reload changes apply to the quarantined replay slot too. |
| High | Key rotation cleared the old ciphertext and invoked the snapshot scheduler with an empty log. The compaction threshold then suppressed snapshot requests. | `director/room.c` and `director/session.c` queue refreshes independently of log size. Empty cutoffs require an explicit epoch refresh and the new epoch. Recovery frames still bypass the store. |
| Medium | Local edits could rebuild an empty replica during quarantine using positions from the old editor. Applying recovery deltas to that editor could duplicate old text. | `src/collab.c` and `src/tui.c` make quarantined slots read-only, merge incoming updates without sending their offsets to the old editor, and reload the editor from the recovered document. |
| Medium | Recovery retry timestamps reset after another timeout, and the director could keep picking an unresponsive writer. | The client preserves its retry deadline through repeated quarantine. The director rate-limits attempts before choosing a writer, tries other compatible writers, and clears pending recovery when the responder or requester leaves or the slot or epoch changes. |
| Medium | Slotless replay and awareness operations could quarantine the most recently touched document on timeout. Replay array insertion also released a value after QuickJS had consumed it on failure. | `src/collab_doc.c` clears the active-slot attribution for slotless work, follows QuickJS ownership on insertion failure, and consumes pending exceptions. |
| Medium | A snapshot request could quarantine the responder's own live document when read-only encoding timed out. | Snapshot and state-vector encoding can fail within their existing budget while leaving the source document usable. |
| Medium | Duplicate roster names had no key fingerprint, and the sender's roster cache kept its old name after a successful profile update. | `src/collab.c` updates the local profile cache. `src/tui.c` renders a short key fingerprint where displayed roster names collide. |
| High | Kind 5 recovery snapshots shared the snapshot size cap in the codec and crypto layers, but the director's receive path still rejected any binary frame above the 64 KiB live-update cap unless it was kind 3. A full recovery snapshot over 64 KiB closed the connection. | `director/session.c` now admits kind 5 up to the 1 MiB snapshot cap. `test_collab_flow` sends a >64 KiB kind 5 frame and verifies the connection stays usable. |

### Boundaries

- The director cannot validate the completeness of a sealed snapshot. A
  selected writer can withhold state or return valid but stale data. Automatic
  recovery needs a compatible writer with usable state, or successful replay.
  Live recovery does not repair malformed bytes already in the durable log.
  A policy for evicting opaque history would require additional protocol
  evidence. The existing replay admission cap can still refuse a join
  before CRDT decoding. Unsent local text can still be lost.
- Mixed versions retain editing and compaction. Kind 5 requires
  `doc-resync` in the director and both clients. Older binaries skip the
  recovery handshake.
- T20 covers the landing page's delivered CSP and integrity behavior. T31
  still needs broader dynamic-input browser checks. T35 verifies key
  attribution at the roster label boundary, with terminal rendering
  coverage still open. Operator-controlled hosting and upstream library
  behavior remain trust boundaries.

### Verification

- Rebuilt the checkout engine, director and test binaries with warnings
  treated as errors.
- Passed 18 focused cases through `scripts/ctest-safe.sh`, including
  `collab_flow`, `collab_doc`, `director_fuzz`, `director_tls`,
  `web_collab` and `editor`. The sealed flow covers write refusal,
  kind 5 recovery, a >64 KiB kind 5 frame, malformed replay isolation,
  rekey refresh requests and duplicate-name key attribution. Chromium verifies a positive
  join-code redemption, KDF parameter refusal, inline-script blocking
  and rejection of an incorrect integrity digest on a served module.
- Passed `test-security`, `test-security-sanitize` and `git diff --check`.
- A separate `collab_loopback` run reproduced the known locked-room
  expectation failure, `never saw auth_ok`. Its expectation is intact.
