# Reproducible three-host LAN Jam test

[`scripts/collab-lan-tmux-qa.py`](../scripts/collab-lan-tmux-qa.py) drives the same interactive tmux workflow used
for LAN timing and synchronization checks. It is a diagnostic, not a CTest
gate: it needs three reachable hosts on one LAN and passwordless SSH between
them.

## Run

```sh
python3 scripts/collab-lan-tmux-qa.py --hosts local,host-b,host-c
```

The first host manages the director; `local` is a pseudo-host for the machine
running the script, and any other name is reached over SSH. Override the host
list and repository locations when needed:

```sh
python3 scripts/collab-lan-tmux-qa.py \
  --hosts local,host-b,host-c \
  --local-repo /path/to/tompouce \
  --remote-repo '~/Work/tompouce' \
  --commit origin/master
```

Useful options:

- `--startup-wait SECONDS` changes the pause before the Notcurses DA1
  workaround (default 25 seconds).
- `--output DIR` keeps console logs in a chosen directory.
- `--keep` preserves temporary worktrees, XDG directories and tmux sessions
  for inspection.

## What it verifies

1. Fetches the requested commit and creates a temporary worktree on each host.
2. Configures with `-DWITH_DIRECTOR=ON` and builds `tompouce` plus
   `tompouce-director`.
3. Starts one TUI per host in a uniquely named tmux session, with isolated
   config, data, state and bank directories and no audio device.
4. Runs `/collab host --local` on the first host.
5. Creates an editor invite and joins the other hosts through its LAN link.
6. Waits for clock settlement and checks three members, sub-5 ms epsilon and
   zero re-anchors.
7. Scans from a guest and checks that IPv4/IPv6 and mDNS/UDP announcements
   produce one node while the private room id stays hidden.
8. Applies an owner evaluation and a guest evaluation and waits for
   `eval_seq 1` and `2` on every host.
9. Leaves the room and verifies that the managed director process exits and
   its TCP port closes.
10. Quits all TUIs and removes its worktrees and temporary state unless
    `--keep` was supplied.

The script prints a compact clock summary and writes each host's scrubbed
console log to the output directory, including on failure.

## Isolation and safety

The harness never connects to an installed Tompouce session. It uses its own
git worktrees, XDG roots and tmux session names, and only removes paths it
created. Existing checkouts, installed clients, audio routing and desktop
settings are left alone.

Notcurses 3.0.17 with tmux 3.8 can wait indefinitely for the sixel DA1 reply
`CSI ? 1 ; 2 ; 4 c`. The harness sends the canonical VT102 response
`CSI ? 1 ; 2 c` after startup, matching the repository's PTY tests. See
Notcurses issue #2736 and PR #2937.

## Manual fallback

If SSH automation is unavailable, reproduce the same sequence with three
terminals:

```text
# host
/collab host --local
/collab invite editor 4 --link

# guests
/collab join <printed-link>

# each host
/collab status
```

For timing, leave the room idle for at least 20 seconds before recording
epsilon, drift, maximum delay and re-anchor count. Evaluate once from the owner
and once from a guest, and confirm the same `eval_seq` on all three clients.
