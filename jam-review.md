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
