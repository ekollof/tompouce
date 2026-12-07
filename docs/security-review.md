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
| T6 | Remote code autoloaded later without the profile | `state_save` refuses to persist while in a Jam room; `/collab save` and MCP saves while joined write `"collab_origin": true`; `tui_load_state` skips a tagged state file and explicit loads log a warning. `test_songfile` and `test_editor` cover the marker and restore skip. | Covered for autosave/restore. A manual `/load` still evaluates after the warning; `/trust` consent is not implemented. |
| T7 | Malformed frames crash client or director | `test_collab_proto` parser/size/depth rejection; `director_fuzz` mutated control/binary frames, queue and RSS bounds; 30-minute soak at 1.25M frames/s (2.25B frames) with a 4,992 KiB RSS high-water delta. `test-director-fuzz-sanitize` runs the same harness under ASan/UBSan (30 s: 28.9M frames, 488 KiB RSS delta). `collab_lan_fuzz` mutates a real announcer packet and feeds random DNS/UDP data through the mDNS readers, response/service-query parsers and UDP JSON path; `test-lan-fuzz-sanitize` covers a 10 s ASan/UBSan run (6.1M frames). | Covered for the fuzzed parser paths; crash-free claims remain bounded by the corpus. |
| T8 | Malicious Yjs updates crash or hang the CRDT | `test_collab_doc` checks deadline attribution, quarantine and recreation. `test_collab_flow` checks write refusal, dedicated recovery replies and reconnect when one slot's sealed CRDT replay is invalid. | Partial. A bad writer or an oversized shared document can still prevent recovery. A quarantined slot needs a compatible writer or usable reconnect replay. Unsent local edits can be lost. |
| T9 | Forged edits to another member's slot | `test_collab_crypto` signatures/AD; `test_collab_flow` signed eval/ACL, duplicate-seq and ghost drops. | Covered. Shared slot 0 and operator ACL widening remain accepted residuals. |
| T10 | Eavesdropping or tampering in transit | `test_collab_transport`, `director_tls` CA/hostname/mTLS, plaintext policy and SIGHUP certificate reload (live session survives, new handshake gets the replacement). `scripts/relayd-staging-check.py` verifies TLS 1.2/1.3 and HSTS through the deployed proxy. | Covered. A compromised CA exposes metadata, not sealed content. |
| T11 | Curious or malicious operator | `test_collab_crypto`, `test_collab_flow`, `test_collab_loopback` E2E membership/rekey flows. | Covered for content and membership. Metadata, timing and DoS remain residual. |
| T12 | Invite or link leak | `test_collab_link`, `test_collab_loopback` invite create/redeem/revoke/reuse; stale-epoch rejection in flow. | Covered for protocol behavior; social leakage remains T21. |
| T13 | Clock manipulation by the director | `test_collab_clock` skew, slew, backward epochs and clamp. | Covered. Bad timing cannot reach code. |
| T14 | Credential/key leakage through logs | `test_director_log` redaction of tokens, keys, URLs/fragments, IPs and key blocks; director access-log policy in `docs/hosting.md`. | Covered. |
| T15 | Spam or flooding | `test_collab_limits` buckets and drops; `director_quota` per-prefix quotas; kick/ban tests. | Covered. |
| T16 | Resource exhaustion on the director | `director_quota` room caps/quotas, `director_load` session/queue caps, `director_admin` store accounting, `director_fuzz` RSS bound, `director_tls`/load-shedding live tests. | Partial. Distributed DoS still needs network-layer mitigation. |
| T17 | Replay of old frames | `test_collab_crypto` signed AD/seq; `test_collab_flow` duplicate/late eval rejection and old-epoch handling. | Covered. A stale `last_eval` can still be served until the next eval. |
| T18 | Malicious director serves huge/deep JSON | `test_collab_proto` parser caps and depth checks. | Covered. |
| T19 | Ghost member injected by the operator | `test_collab_flow` pinned-opk ghost scenario; `test_collab_loopback` invite/certificate admission. | Covered. A real invite holder who is also the operator remains possible. |
| T20 | Malicious JavaScript from the web front end | `web_collab` loads the director landing page in Chromium and checks that CSP rejects an inline script and SRI rejects a served module with an incorrect digest. `director_health` checks `/about` asset hashes and `test_companion` checks CSP for `/hydra`. `scripts/relayd-staging-check.py` requires exactly one CSP with the jam directives through the deployed proxy. | Covered for the checked policy. The operator serves the page and its declared integrity values. |
| T21 | Link interception or leakage | `test_collab_link` strict parsing/no-fragment and plaintext `http://`/`p=1` round-trip, `test_collab_loopback` expiry/single-use/revocation/rekey. | Covered for protocol; LAN invite links carry secrets in the fragment and must travel through a private channel; shoulder-surfing/clipboard leakage remains social. |
| T22 | Forwarded multi-use link | `test_collab_loopback` max-use invite and listener default. | Covered. Social forwarding remains. |
| T23 | Passphrase brute force | `web_collab` redeems a valid join code and verifies browser refusal of the wrong KDF algorithm, out-of-range memory and iteration limits, and fractional iteration counts. | Covered for the parameter checks. A code and passphrase disclosed together still grant access. |
| T24 | Join-code enumeration | `director_codes` bounded store/validation and decoys; `test_director_quota` live checks five decoy responses, the sixth `429` and an independent bucket for another `/24`; `director/codes.c` applies the bucket under `--trust-proxy`. `scripts/relayd-staging-check.py --quota` exercises the same 429 through a local trusted-proxy director. | Covered. No practical residual beyond code-space guessing. |
| T25 | Room spam and quota exhaustion | `director_quota` PoW/quota/prefix caps; `director_config` closed/invite modes; store backstop in `director_admin`. | Covered for single-source abuse. A botnet paying PoW remains residual. |
| T26 | Abuse content on a hosted, E2E system | `director_admin` room delete; `docs/hosting.md` abuse-contact/ToS policy. | Partial. The operator cannot judge ciphertext; takedown is by room id. |
| T27 | Kicked member keeps reading | `test_collab_flow` kick, rekey, old-epoch grace; `test_collab_loopback` pending rotation. | Covered. Past content and the grace window remain non-forward-secret. |
| T28 | Downgrade to plaintext | `test_collab_crypto`/`test_collab_flow` E2E-required and plaintext-flag rejection, lobby exception; `test_collab_link` parses `http://`/`p=1` links, which `ctr_ws_policy_ok` restricts to loopback/private LAN addresses unless `TOMPOUCE_COLLAB_INSECURE=1`. | Covered on an unmodified client. A public host still requires TLS. |
| T29 | `tompouce://` link abuse | `test_collab_link` strict grammar/caps and `test_collab_link_tui` confirmation prompt. | Covered. A user who confirms the prompt remains the residual. |
| T30 | Owner key loss or theft | `test_collab_room` per-room owner file mode 0600 and key persistence; `test_collab_crypto` key generation. | Covered. No recovery by design; create a new room. |
| T31 | XSS in the web front end | `web-collab/*.mjs` uses `textContent`. `web_collab` tests inline-script refusal under the director's CSP and renders a hostile director-provided lobby name literally, with no elements or handlers created. | Partial. Dynamic lobby-name input is covered; vendor-library bugs remain. |
| T32 | Metadata exposure | `test_director_log`; opaque ids in `docs/hosting.md`; no analytics. LAN discovery exposes node names, fingerprints and public lobby ids; private room ids are omitted from `GET /v1/rooms`. `scripts/relayd-staging-check.py` asserts `/healthz` and `/metrics` carry no room id and only aggregate counts. | Partial. Metadata is inherent and documented; proxy logs are operator-controlled, and LAN presence is visible by design. |
| T33 | PoW/rate-limit bypass behind shared NAT | `director_quota` `/24` and `/56` buckets, burst/refill and prefix-normalization tests. | Covered. Large-NAT corner cases remain. |
| T34 | Weak randomness | libsodium `randombytes_buf` throughout; `test_collab_crypto` key/IV uniqueness and `test_collab_loopback` nonce generation. Browser code refuses missing `crypto.getRandomValues`. | Covered for the C paths; browser primitive depends on the platform. |
| T35 | Nick spoofing | `test_collab_flow` checks signed renames and verifies that matching roster names select fingerprints derived from each member's key. `join_code_tui` opens the F7 roster with two identical nicks and asserts two distinct rendered fingerprints. `test_director_lobby_nicks` checks lobby nick visibility. | Covered for the roster label behavior. Names remain cosmetic. |

The optional Flok bridge is a separate trust boundary: Flok has no auth
or E2E, so anything bridged is visible to the Flok server and anyone with
the session name. `/collab flok` warns before connecting and every bridged
doc is staged with `remote=1`, so the remote-profile gates apply. This is
documented in §16.2 and is outside the E2E room guarantee.

## Remaining review work

- T4/T16/T26/T32 remain partially dependent on operator policy,
  long-running tests or inherent metadata exposure.
