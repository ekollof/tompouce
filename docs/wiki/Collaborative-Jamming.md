# Jamming together (Jam mode)

Tompouce has a Jam mode for playing together over the network:
each player runs their own Tompouce, and a small room server (the *director*)
keeps everyone's code and timing in sync. Everyone hears the same mix because
every client evaluates the same shared program at the same shared instant.

The public room server is [Bakery](https://bakery.andrath.nl/), with
step-by-step [setup guides](https://bakery.andrath.nl/guides/) for hosting a
room, joining with a link or join code, picking a nickname, playing on a LAN,
and recovering from a dropped connection.

Private rooms are end-to-end encrypted. The director relays ciphertext and
never learns the room key; invite links carry the key in the URL fragment,
which browsers never send to a server. Public lobbies are plaintext and reset
when empty. See [how encryption works](https://bakery.andrath.nl/safety/),
[privacy](https://bakery.andrath.nl/privacy/) and
[rules & abuse](https://bakery.andrath.nl/abuse/).

## Status

Jam mode is implemented and verified. Working today:

- the standalone director (`tompouce-director`, built with `-DWITH_DIRECTOR=ON`)
  and the local sidecar used by `/collab host --local`;
- encrypted transport, room admission, roles/ACLs, reconnect and opaque
  persistence;
- rooms, owner-signed invites, invite/owner-link joins and join codes;
- shared-document typing, reconnect diffs, remote cursors and selections;
- shared evaluations with staged activation and a no-rewind late path;
- shared samples and sliders with per-target capability consent;
- clock synchronization with epsilon, drift, maximum delay and audio fit;
- dual-stack LAN discovery over mDNS with a UDP fallback;
- the Bakery web front end, invitation pages, owner console and guides;
- native director TLS with certificate verification and SIGHUP reload;
- the sandboxed `/hydra` visualizer;
- the Flok bridge, with the documented limitation that Flok has no shared
  clock, so each side keeps its own.

The full test suite, the three-host LAN matrix, the Bakery staging checks and
the two-client TUI session pass. Verification details live in
[`docs/collab.md`](https://github.com/ekollof/tompouce/blob/master/docs/collab.md);
the design reference is
[`docs/multiplayer.md`](https://github.com/ekollof/tompouce/blob/master/docs/multiplayer.md).
Rehearse on the network you plan to use, and treat public lobbies as public.

## Host and invite

For a local network, let Tompouce manage the director:

```text
/collab host --local
/collab invite editor --link
```

Tompouce starts `tompouce-director` on a free LAN port, connects to it and
hosts a private room. Other machines discover it with `/collab scan`;
invite links use this machine's LAN address. `/collab leave` or TUI shutdown
stops the managed director. The normal installer includes the sidecar.

To run a director manually, build with collab support (libcurl 8.11 or newer
with WebSocket support) and `-DWITH_DIRECTOR=ON`:

```sh
cmake -S . -B build -G Ninja -DWITH_DIRECTOR=ON
cmake --build build --target tompouce-director tompouce --parallel 4
./build/tompouce-director --listen 127.0.0.1:7420
```

Connect a client, then host from the TUI:

```sh
./build/tompouce --collab ws://127.0.0.1:7420/v1 --collab-nick your-name
```

```text
/collab host
/collab invite editor --link
```

`/collab host` reconnects to the last director automatically. Leave the
current room first; hosting while joined is rejected before a new room is
created. Share the printed invite link only through a private channel.

## Join

`--join LINK` validates an invite or owner link, shows the host, room and owner
fingerprint, asks for consent, then connects and joins. Owner links also save
the owner key as a mode-0600 room file. `:join LINK`, `/join LINK` and
`/collab join LINK` use the same flow in the TUI.

Automated runs can pass `--noconfirm` or set `TOMPOUCE_NOCONFIRM=1` to skip both
startup and interactive consent prompts. The explicit host allowlist still
applies.

## LAN play

A LAN director needs no public server, DNS or Avahi. The shortest path is
`/collab host --local` on the host machine. To run the sidecar manually:

```sh
tompouce-director --listen 0.0.0.0:7420 --insecure-lan \
    --node-name living-room \
    --lobby living-room=<26-char-base32-room-id>
```

On each client:

```text
/collab scan
/collab scan 1
/collab join 1
```

The scan lists one entry per director fingerprint and port, even when the same
director announces IPv4 and IPv6 over both mDNS and UDP. It prefers mDNS and
then IPv4 for the room-list endpoint. Public lobbies show their room id;
private rooms show `invite required` and must be joined with an invite link.

Discovery never carries room keys or invite secrets. Use a trusted network:
public lobbies and LAN control traffic are plaintext, while private-room
content remains end-to-end encrypted.

For a repeatable three-host timing and synchronization run, use
[`scripts/collab-lan-tmux-qa.py`](https://github.com/ekollof/tompouce/blob/master/scripts/collab-lan-tmux-qa.py).
It creates isolated worktrees and tmux sessions, runs `/collab host --local`,
joins two guests, checks clock/eval synchronization and verifies cleanup. See
[the LAN testing guide](https://github.com/ekollof/tompouce/blob/master/docs/collab-lan-testing.md).

## Clock and collaborators

`/collab status` reports clock epsilon, drift, maximum delay and the audio fit.
A healthy LAN room is normally well below 1 ms epsilon with zero re-anchors;
Bakery is typically a few milliseconds. Remote cursors and selections appear
only for the focused slot, with short nickname tags at the cursor lines.

Three-host LAN and Bakery smoke runs on 2026-12-06 applied owner and guest
evaluations on every client with zero re-anchors. The manual alignment
procedure and results log are in
[`docs/collab.md`](https://github.com/ekollof/tompouce/blob/master/docs/collab.md).

## Giving feedback

Jam mode is shaped by people actually trying to play together. Bugs go in
[Issues](https://github.com/ekollof/tompouce/issues) with reproduction steps;
musical experiments, session reports and ideas go in
[Discussions](https://github.com/ekollof/tompouce/discussions). Latency feel,
solo behavior and recovery are the areas where player feedback matters most
right now.
