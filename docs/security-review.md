# Jam mode §13.7 security review

Scope: commit `d714985`, the public hosted director plus the client and web
landing pages. The threat numbering and residual risks are from
`docs/multiplayer.md` §13.7.

Status meanings:

- **Covered** — an automated regression test exercises the mitigation.
- **Partial** — the mitigation exists and is covered where noted, but a
  threat-relevant path still depends on code review, a manual/browser run,
  or a long-running soak.
- **Open** — the design mitigation is not implemented or has no evidence yet.

| ID | Threat | Evidence | Status / residual |
|---|---|---|---|
| T1 | Remote code reads local files or modules | `test_javascript` remote-profile denials for `local:` modules, prebakes, MIDI manifests/input and Csound; `test_prebake` path traversal/store checks. | Covered. Host-function bugs remain the residual risk. |
| T2 | Remote code sends OSC/MIDI to local devices or LAN | `test_collab_room` capability allowlist and exact-target checks; `test_osc`, `test_midi`. | Covered. A user-approved broad target remains the residual. |
| T3 | Remote code triggers sample fetches that leak IP or SSRF | `test_websamp_security` public-address/redirect checks; `test_websamp` cache and URL handling. | Covered. Approved hosts still see the client IP. |
| T4 | CPU or memory exhaustion through code | `director_load` strike window; `test_collab_limits` rate buckets; JS memory/stack/instruction limits in `src/javascript.c`. | Partial. No dedicated QuickJS CPU/memory-exhaustion test; short dropouts before a strike remain. |
| T5 | Remote code runs in Chromium through `/hydra` | `test_collab_cap`, `test_collab_room` Hydra consent/source rules; `test_companion` opaque iframe/CSP. | Covered. Opt-in browser execution remains sandbox-bounded by design. |
| T6 | Remote code autoloaded later without the profile | `state.json` is loaded by `tui_load_state`; there is no `collab_origin` marker or autoload warning yet. | Open. This is the remaining T6 design item; no test claims it. |
| T7 | Malformed frames crash client or director | `test_collab_proto` parser/size/depth rejection; `director_fuzz` mutated control/binary frames, queue and RSS bounds; 10 s soak at 12.5M frames/s with 0 RSS growth. | Partial. The 30-minute soak and a director ASan/UBSan fuzz run are still manual. |
| T8 | Malicious Yjs updates crash or hang the CRDT | `test_collab_doc` QuickJS/C host updates and malformed paths; `cd_*` deadline in `src/collab_doc.c`. | Partial. No timeout/quarantine test; a timed-out slot is still lost until its owner supplies a snapshot. |
| T9 | Forged edits to another member's slot | `test_collab_crypto` signatures/AD; `test_collab_flow` signed eval/ACL, duplicate-seq and ghost drops. | Covered. Shared slot 0 and operator ACL widening remain accepted residuals. |
| T10 | Eavesdropping or tampering in transit | `test_collab_transport`, `director_tls` CA/hostname/mTLS and plaintext policy. | Covered. A compromised CA exposes metadata, not sealed content. |
| T11 | Curious or malicious operator | `test_collab_crypto`, `test_collab_flow`, `test_collab_loopback` E2E membership/rekey flows. | Covered for content and membership. Metadata, timing and DoS remain residual. |
| T12 | Invite or link leak | `test_collab_link`, `test_collab_loopback` invite create/redeem/revoke/reuse; stale-epoch rejection in flow. | Covered for protocol behavior; social leakage remains T21. |
| T13 | Clock manipulation by the director | `test_collab_clock` skew, slew, backward epochs and clamp. | Covered. Bad timing cannot reach code. |
| T14 | Credential/key leakage through logs | `test_director_log` redaction of tokens, keys, URLs/fragments, IPs and key blocks; director access-log policy in `docs/hosting.md`. | Covered. |
| T15 | Spam or flooding | `test_collab_limits` buckets and drops; `director_quota` per-prefix quotas; kick/ban tests. | Covered. |
| T16 | Resource exhaustion on the director | `director_quota` room caps/quotas, `director_load` session/queue caps, `director_admin` store accounting, `director_fuzz` RSS bound, `director_tls`/load-shedding live tests. | Partial. Distributed DoS still needs network-layer mitigation. |
| T17 | Replay of old frames | `test_collab_crypto` signed AD/seq; `test_collab_flow` duplicate/late eval rejection and old-epoch handling. | Covered. A stale `last_eval` can still be served until the next eval. |
| T18 | Malicious director serves huge/deep JSON | `test_collab_proto` parser caps and depth checks. | Covered. |
| T19 | Ghost member injected by the operator | `test_collab_flow` pinned-opk ghost scenario; `test_collab_loopback` invite/certificate admission. | Covered. A real invite holder who is also the operator remains possible. |
| T20 | Malicious JavaScript from the web front end | `web-collab/build.mjs` SRI manifest; `director_health` `/about` asset hashes; CSP headers in `director/web_http.c`; `test_companion` CSP for `/hydra`. | Partial. No automated browser test asserts the landing page's CSP/SRI behavior end to end. The operator-host caveat is unfixable for users who distrust the host. |
| T21 | Link interception or leakage | `test_collab_link` strict parsing/no-fragment, `test_collab_loopback` expiry/single-use/revocation/rekey. | Covered for protocol; shoulder-surfing/clipboard leakage remains social. |
| T22 | Forwarded multi-use link | `test_collab_loopback` max-use invite and listener default. | Covered. Social forwarding remains. |
| T23 | Passphrase brute force | `web-collab/code.mjs` enforces `argon2id13` and the generated-passphrase length; no KDF-parameter regression test. | Partial. A code plus passphrase disclosed together is still the residual. |
| T24 | Join-code enumeration | `director_codes` bounded store/validation and decoys; `test_director_quota` live checks five decoy responses, the sixth `429` and an independent bucket for another `/24`; `director/codes.c` applies the bucket under `--trust-proxy`. | Covered. No practical residual beyond code-space guessing. |
| T25 | Room spam and quota exhaustion | `director_quota` PoW/quota/prefix caps; `director_config` closed/invite modes; store backstop in `director_admin`. | Covered for single-source abuse. A botnet paying PoW remains residual. |
| T26 | Abuse content on a hosted, E2E system | `director_admin` room delete; `docs/hosting.md` abuse-contact/ToS policy. | Partial. The operator cannot judge ciphertext; takedown is by room id. |
| T27 | Kicked member keeps reading | `test_collab_flow` kick, rekey, old-epoch grace; `test_collab_loopback` pending rotation. | Covered. Past content and the grace window remain non-forward-secret. |
| T28 | Downgrade to plaintext | `test_collab_crypto`/`test_collab_flow` E2E-required and plaintext-flag rejection, lobby exception. | Covered on an unmodified client. |
| T29 | `tompouce://` link abuse | `test_collab_link` strict grammar/caps and `test_collab_link_tui` confirmation prompt. | Covered. A user who confirms the prompt remains the residual. |
| T30 | Owner key loss or theft | `test_collab_room` per-room owner file mode 0600 and key persistence; `test_collab_crypto` key generation. | Covered. No recovery by design; create a new room. |
| T31 | XSS in the web front end | `web-collab/*.mjs` uses `textContent` and builds SRI; CSP ships from the director. | Partial. No browser XSS regression test; vendor-library bugs remain. |
| T32 | Metadata exposure | `test_director_log`; opaque ids in `docs/hosting.md`; no analytics. | Partial. Metadata is inherent and documented; proxy logs are operator-controlled. |
| T33 | PoW/rate-limit bypass behind shared NAT | `director_quota` `/24` and `/56` buckets, burst/refill and prefix-normalization tests. | Covered. Large-NAT corner cases remain. |
| T34 | Weak randomness | libsodium `randombytes_buf` throughout; `test_collab_crypto` key/IV uniqueness and `test_collab_loopback` nonce generation. Browser code refuses missing `crypto.getRandomValues`. | Covered for the C paths; browser primitive depends on the platform. |
| T35 | Nick spoofing | `test_collab_loopback` sealed profile and `test_director_lobby_nicks` nick visibility; `test_collab_flow` signed rename. | Partial. Duplicate-nick fingerprint display is a UI rule, not a test. |

## Remaining review work

- Run `TOMPOUCE_FUZZ_SECONDS=1800 ./build/tests/test_director_fuzz` and
  record its frame/RSS result.
- Add a director build under ASan/UBSan and run the frame-level harness.
- Add focused tests for T6 (`collab_origin` autoload warning), T8
  (CD deadline/quarantine), T20/T31 (landing-page CSP/SRI and XSS), T23
  (Argon2id parameter refusal) and T35 (duplicate-nick fingerprint
  display) as those items land.
- T4/T16/T20/T26/T32 remain partially dependent on operator policy,
  long-running tests or inherent metadata exposure.
