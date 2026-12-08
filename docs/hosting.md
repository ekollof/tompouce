# Hosting the director and the front door

This document is the proxy/front-door companion to the director
configuration (§18.3 of `multiplayer.md`). The director itself always
listens on loopback (`127.0.0.1:7420` by default) in plaintext; everything
in front of it — TLS termination, the static front door, path routing,
logging posture — lives here. Salt owns the live castor files; this
document is the reviewable spec.

## 1. Architecture (same for every proxy)

| Client path | Served by | Notes |
|---|---|---|
| `/j/*`, `/o/*` | director `:7420` | Room and owner pages; room ids travel in the path (fragments never leave the browser, paths do) |
| `/v1/*`, `/v1` | director `:7420` | JSON API; bare `/v1` is the native WebSocket endpoint (`wss://host/v1`) |
| `/`, `/guides/`, `/safety/`, `/privacy/`, `/abuse/` | director `:7420`, or a static server | The director serves the front-door pages itself; castor splits them out to httpd (see §3) |
| `/.well-known/acme-challenge/*` | static (ACME) | Must keep working through every proxy below |

Self-hosts proxy everything to the director. Castor is the exception:
relayd routes only the jam paths to the director and leaves the front
door on httpd.

## 2. Requirements every proxy must meet

- **Timeouts**: idle ≥ 120 s everywhere (the clock ping runs every 2 s,
  §8.2 of `multiplayer.md`). The reference configs below use 600 s.
- **WebSocket upgrade** must pass through on the director paths
  (at minimum `/v1`; harmless to enable everywhere the director serves).
- **No URL/path logging**: `/j/<room>` and `/o/<room>` carry the room id
  in clear. No `Referer` logging either (it leaks the visited room).
  Kept deliberately: client IPs (abuse control, ≤ 7-day retention),
  `Host`, `User-Agent`.
- **Client address passthrough**: set `X-ClientIP` and append
  `X-Forwarded-For`. The director consumes them with `--trust-proxy`
  and then applies per-prefix quotas (see §9). Both headers must be set
  by the proxy, not trusted from the client.
- **TLS**: 1.2+ with 1.3 preferred, HSTS, automatic ACME certificates.
- **No TLS-terminating third party** (CDN/"proxy" mode) in front of the
  public instance: it could serve altered pages and sees metadata (T20).
- **Pass the director's response headers through unchanged** — especially
  `Content-Security-Policy`. The director sets its own strict policy on
  every response (with `script-src 'self' 'wasm-unsafe-eval'` and
  `connect-src 'self'`, which the jam pages need). Browsers enforce *all*
  policies present, so a proxy that sets, replaces or appends a second
  `Content-Security-Policy` on proxied paths can only break pages — same
  for any `<meta http-equiv>` policy in served HTML (see §3). Only add
  headers the director does not set itself (HSTS, X-Frame-Options and
  friends, as in the examples below).

## 3. OpenBSD relayd + httpd (castor reference)

Verified against the live castor configs and the OpenBSD 8.0
`relayd.conf`/`httpd.conf` man pages. Current castor state: one shared
`tlsssl` protocol, `httpp` on port 80 for ACME plus redirect, per-domain
`tls keypair` lines. Apply the delta via Salt, then run the checks in §8.

New table, plus two relay-level lines in both `default_tls` and
`default_tls6`, next to the existing `forward to <local> port 8080` (which
stays the default path):

```
table <director> { 127.0.0.1 }
    forward to <director> port 7420
    session timeout 600
```

The extra `forward to` is required before filter rules may name the table.
`default_tls6` shares the protocol, so IPv6 is covered automatically.

In protocol `tlsssl`, add the WebSocket option and the jam routes. The six
patterns are pairwise disjoint, so no `quick` is needed, and the header
set/remove rules keep applying to all traffic:

```
    http { websockets }
    match request path "/j/*" forward to <director>
    match request path "/o/*" forward to <director>
    match request path "/v1/*" forward to <director>
    match request path "/v1" forward to <director>
    match request path "/healthz" forward to <director>
    match request path "/metrics" forward to <director>
    match request path "/about" forward to <director>
```

Path matching ignores the query string but is case-sensitive; anything else
(including case variants) keeps falling through to httpd, which has no such
files — fail closed to static.

Privacy: delete `match url log` from both `httpp` and `tlsssl` (port-80
hits log the same URLs before the redirect), and `match header log
"Referer"` from both. This also ends URL-path logging for castor's other
HTTPS vhosts: they share the protocol and per-vhost log control does not
exist. That tradeoff is deliberate (see §2) and affects only the
operator's own domains.

httpd needs a matching privacy change. The 2026-12-08 castor audit
found `log style forwarded` in the default server and
`/etc/http.d/listen.conf`, so a port-80 `/j/<room>` request was written
to `/var/www/logs/access.log` before the redirect. The live fix uses
`no log` on the default redirect server and `log style connection` in
`listen.conf`. Connection style drops `Referer` but still records
request paths for the vhost it is attached to, so Jam paths must stay on
the director; use `no log` there for strict isolation. After the change,
port-80 and HTTPS canaries were absent from the access log and relayd
syslog, with zero `Referer`; two pre-fix room-id entries remain in the
current access log until it rotates. Relayd itself has no
`match url log` or `Referer` header log. It keeps serving the
front door on 127.0.0.1:8080 (the Hugo root itself is deployed
separately). One header is owed on the static responses (Salt-side):
the front page loads `/live.js` for the live-counts widget, so a strict
`Content-Security-Policy` must allow both the script and its
`fetch("/healthz")` — an inline `<script>` would be blocked by any
`default-src 'none'` without `script-src`, and a policy without
`connect-src` would block the fetch, leaving "Live stats are
unreachable" permanently. Scope it per-site in the bakery httpd block,
not as a protocol-global relayd rule: a global set *replaces* the
director's CSP on jam responses, stripping `connect-src 'self'` and
`'wasm-unsafe-eval'` (jam pages break), and it would leak onto the other
vhosts (AdSense, Matomo and the contact form on lucyscarlett break):

```
match response header set "Content-Security-Policy" value "default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' data:; connect-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'"
```

`script-src 'self'` covers the external `/live.js`. To pin the file
instead of (or in addition to) trusting same-origin scripts, add its
hash — recompute after any widget change (`openssl dgst -sha256 -binary
bakery-site/public/live.js | openssl base64 -A`):

```
'sha256-Jz/8pbDT/LPb0pd94iFpxbPxVKvzt15Gidf85WnbpX4='
```

Second enforcement point: browsers apply the *intersection* of the
response header and any `<meta http-equiv="Content-Security-Policy">`
in the page, so a directive missing from either one blocks even when the
other allows it. The Hugo theme carries such a meta tag
(`bakery-site/layouts/_default/baseof.html`); it must keep at least
`script-src 'self'` and `connect-src 'self'` in sync with the header
above. (This exact failure shipped once: the meta tag predated the
widget and vetoed it while every header checked out.) `frame-ancestors`
and `Permissions-Policy` are ignored in `<meta>` — those live in the
headers only.

## 4. Setting up the director (per platform)

Same binary everywhere (§18.1 of `multiplayer.md` keeps it portable:
POSIX C11, no Linux-only APIs). One binary, no account database — rooms,
keys and the opt-in blob store live under `--state-dir`.

Recommended: the installer builds the director, installs the binary plus
the service files below, and prints the enable steps — nothing is enabled
automatically:

```
./install.sh --director [--prefix /usr/local] [--listen 127.0.0.1:7420] \
  [--state-dir /var/lib/tompouce-director] [--service auto] \
  [--lobby NAME=ID ...] [--lobby-idle SECONDS] \
  [--admin-socket PATH] [--config PATH] [--trust-proxy]
```

Re-running the installer is the upgrade path. It replaces both
`tompouce-director` and `tompouce-directorctl` atomically; do not delete
the running binaries first. The service keeps using the old inode until
it is restarted, so a failed upgrade never leaves a missing binary.

`--lobby` is repeatable (max 8) as `NAME=ID` or a bare id (auto-named
`lobby-N`); `--lobby-idle` sets the empty-room reset timeout. Both are
baked into the installed service files (systemd `ExecStart`,
rc.d `daemon_flags`/`command_args`, SysV `ARGS`), so a reinstall after
changing them is enough — or edit the service file in place.
`--config PATH` bakes `--config` into the same service flags; the file
must already exist and be readable by the service account.
`--trust-proxy` is valid only with a loopback `--listen`; enable it when
the local proxy sets `X-ClientIP`/`X-Forwarded-For` and you want the
per-prefix quotas from §9.

```
tompouce-director --listen 127.0.0.1:7420 \
  --state-dir /var/lib/tompouce-director \
  --lobby tokyo=zjyvrutwenxlbn4tg7vm5ltlz4 \
  --lobby paris=fzeox4piiu52iat4d45cptoggm \
  --lobby cairo=6sln23hpc3wi2sbdtova463jza \
  --lobby lima=im4sbpg6g6mkhszgtqa3tf5wne \
  --lobby-idle 300
```

`--lobby [NAME=]ROOMID` is repeatable (max 8; bare ids auto-name
`lobby-N`). Names are 1–32 lowercase `[a-z0-9-]` chars and show up in
`joined.lobby_name` plus the public `GET /v1/lobbies` directory, so
clients can offer named joins. ROOMID is a 26-char base32 id with zero
pad bits — the strict form in §7.1; `--lobby-idle SECONDS` is the
empty-room reset timeout (default 300, 60–86400). Lobbies are plaintext
and reset when empty and idle — see §18.5 before exposing them.

`--service` takes `systemd`, `systemd-user`, `openbsd`, `freebsd`,
`sysv` or `none` (`auto` picks by platform; a non-root Linux install
falls back to the user unit). System locations are only written as root;
otherwise the rendered files land in
`<prefix>/share/tompouce-director/services/` with copy-paste enable
commands. The manual steps underneath are the fallback — and what the
installer does.

Three platform gotchas, all handled by flags:

- `install.sh` itself is bash (`#!/usr/bin/env bash`), and OpenBSD's base
  `sh` is pdksh — so `bash` is in the installer's OpenBSD/FreeBSD
  dependency lists. If Salt (or you) invokes the installer, use bash
  explicitly on those machines.
- `xxd` has no standalone OpenBSD port (only version-pinned `vim-*`).
  Only `xxd -i -n SYMBOL` is ever used (`cmake/Embed.cmake`), so a minimal
  shim suffices: pass it with `--xxd /path/to/xxd`. Without the flag the
  installer requires `xxd` on `PATH`, and CMake needs either that or
  `-DXXD_EXECUTABLE=` (which `--xxd` forwards).
- Ports libwebsockets is 4.3.2, below the 4.5.8 floor — the installer
  fails closed with the floor message. Build ≥ 4.5.8 from a release
  tarball into a prefix and hand it to the installer with
  `--lws-prefix /opt/lws` (adds its `lib/pkgconfig` to `PKG_CONFIG_PATH`
  and `CMAKE_PREFIX_PATH` for the configure, the floor checks and the
  build). The tarball build itself stays manual/Salt-side; the Salt
  reference fetches a `source_hash`-pinned tarball and runs `ldconfig -m`
  afterwards.

Build dependencies (all platforms): a C11 compiler, CMake ≥ 3.20,
pkg-config, ninja or make, a `xxd` binary on `PATH` (the embed step
needs it), plus `libwebsockets ≥ 4.5.8` with OpenSSL-compatible TLS,
`libsodium ≥ 1.0.20`, `libcjson` and CA certificates. CMake fails with a
clear message when libwebsockets is too old or built against mbedTLS. For
the public director, build libwebsockets with `-DLWS_WITH_HTTP2=OFF` and
configure Tompouce with `-DTOMPOUCE_REQUIRE_LWS_NO_HTTP2=ON`; the packaged
build may enable HTTP/2 (check `lws_config.h` or the configure warning).
That configuration is verified here with libwebsockets 4.5.8 and
`test_director_tls`.
Node
≥ 22 is only needed when the web pages change (`npm --prefix web-collab
run build` regenerates the committed `web-collab/dist/`).

Build and smoke-test (all platforms):

```
cmake -S . -B build -DWITH_ENGINE=OFF -DWITH_DIRECTOR=ON
cmake --build build --target tompouce-director
./build/tompouce-director --version
curl -s -o /dev/null -w "%{http_code}\n" http://127.0.0.1:7420/j/create
# 200 once the director runs with the loopback listen below.
curl -s http://127.0.0.1:7420/healthz
# {"status":"ok","rooms":0,"members":0,"connections":0} — aggregate counts
# only, no ids or names. (`/metrics` serves the same aggregates as
# Prometheus text; eval rate, store bytes and event-loop lag stay
# Phase 6.)
curl -s http://127.0.0.1:7420/about
# Version and SHA-256 of every embedded Jam asset. `/j/about` serves the
# same page through the existing `/j/*` proxy rule. The public `/about`
# path needs its own proxy match; when one proxy fronts several vhosts,
# match the director's `Host` so other sites keep their own `/about`.
```

The director accepts a strict key=value file with `--config PATH`;
command-line flags override it. The currently implemented keys are:

```
room_creation = open-pow
store_total_bytes = 0
max_connections = 4096
max_queued_bytes = 67108864
max_rooms = 512
room_idle_days = 14
max_members_per_room = 16
invites_per_room = 64
# Set an absolute path for room_creation = invite-only:
# creation_tokens_file = /etc/tompouce/jam-tokens
```

`store_total_bytes = 0` disables the global store cap. `max_connections`
accepts 1–4096, `max_queued_bytes` accepts 4096 bytes–64 MiB, `max_rooms`
accepts 16–512, `room_idle_days` accepts 1–365,
`max_members_per_room` accepts 1–16 and caps new rooms as well as owner
`room_update`; `invites_per_room` accepts 1–64.
`room_creation = closed` refuses both `/v1/pow` and `/v1/rooms`.
`room_creation = invite-only` still issues PoW challenges, but
`POST /v1/rooms` additionally requires a `token` field matching one line
of `creation_tokens_file`. Each token is a 64-character hex string and is
single-use for the lifetime of the director process; put one token per
line, with blank lines and `#` comments allowed. The file is capped at
64 KiB and 256 tokens. Tokens are bearer secrets: keep the file
unreadable to others and readable by the director service account
(for example 0600 owned by the service user, or `root` plus the service
group at 0640). Rotate the file and send `SIGHUP` to load it; tokens
already consumed stay consumed, including when one is removed and later
re-added. The client sends
`TOMPOUCE_COLLAB_CREATION_TOKEN=<64 hex>` on its next `/collab host`;
after that token is used, unset it before creating another room.
`store_total_bytes` is a backstop over the JSON room files (the opaque
snapshot/log records); a save that would exceed it fails and leaves the
previous file in place. Existing state still loads if the limit is
lowered below its current size, but no new room can grow until it fits.
`--max-connections` caps new transports; lowering it on reload leaves
existing sessions connected until they close. `--max-queued-bytes` bounds
each connection's outstanding TX queue; a peer that exceeds it is failed
and closed while other rooms continue. `--room-creation`,
`--store-total-bytes`, `--max-connections`, `--max-queued-bytes` and
`--creation-tokens-file` provide one-run overrides.

`SIGHUP` re-reads the `--config` file and applies `room_creation`,
`store_total_bytes`, `max_connections`, `max_queued_bytes`, `max_rooms`,
`room_idle_days`, `max_members_per_room`, `invites_per_room` and a rotated
`creation_tokens_file`. Reloads are
all-or-nothing: a parse error, an unreadable/invalid token file, or
`invite-only` without a token file is logged and rejected while the
previous settings and token list stay active. Command-line overrides
still win over the reloaded file. With `--cert`/`--key`, the same SIGHUP
reloads the server certificate and key through libwebsockets; live TLS
connections keep their existing session and new handshakes use the
replacement. Without `--config` but with `--cert`, only the certificate
is reloaded; without either, SIGHUP is ignored. The OpenBSD rc.d and systemd service templates expose a reload
action that sends `SIGHUP` (`rcctl reload tompouce_director` or
`systemctl reload tompouce-director`); the FreeBSD/SysV templates still
use the process directly (`kill -HUP`).
Minimal viable run:

```
tompouce-director --listen 127.0.0.1:7420 --state-dir /var/lib/tompouce-director
```

With a config file:

```
tompouce-director --listen 127.0.0.1:7420 \
  --state-dir /var/lib/tompouce-director \
  --config /etc/tompouce/director.conf
```

Keep it on loopback and put a proxy from §5–§7 in front for TLS, or pass
`--cert`/`--key` for native TLS. The director refuses a non-loopback bind
without TLS unless `--insecure-lan` is given.

### Debian / Ubuntu

```
sudo apt install build-essential cmake ninja-build pkg-config xxd \
  libwebsockets-dev libsodium-dev libcjson-dev ca-certificates
```

If the distro libwebsockets is older than 4.5.8 the configure step tells
you — build libwebsockets from source (see the fallback below) rather
than working around the floor. Service supervision is the systemd unit
specified in §18.1 of `multiplayer.md` (ships alongside the binary;
`DynamicUser`, `StateDirectory=tompouce-director` mode 0700):

```
sudo systemctl enable --now tompouce-director
```

### Fedora / RHEL

```
sudo dnf install gcc cmake ninja-build pkgconf-pkg-config xxd \
  libwebsockets-devel libsodium-devel cjson-devel ca-certificates
```

Same 4.5.8 floor and same systemd unit as above. Package names verified
against Fedora Packages; the libwebsockets-version caveat above still
applies on older releases.

### Arch

```
sudo pacman -S base-devel cmake ninja pkgconf \
  libwebsockets libsodium cjson ca-certificates
```

Same floor, same systemd unit. Headers ship in the main packages, so
there are no `-dev` splits to hunt down. There is no standalone `xxd` in
the official repos — if the build complains about a missing XXD,
`sudo pacman -S vim` provides it (same on the BSDs: `vim` from ports
covers `xxd` there).

### OpenBSD (castor reference)

Base cc plus ports (verified on castor; note castor has cmake and
pkg-config but no ninja, so use the default Unix Makefiles generator):

```
doas pkg_add cmake pkg-config libsodium cjson libwebsockets
```

Caveat, verified just now: OpenBSD 8.0 ports ship libwebsockets 4.3.2,
below the 4.5.8 floor, so the configure step will refuse. Build
libwebsockets from a ≥ 4.5.8 release tarball with
`-DLWS_WITH_HTTP2=OFF` into `/usr/local`, then configure as above with
`-DTOMPOUCE_REQUIRE_LWS_NO_HTTP2=ON`. Service supervision is the `rc.d` script specified in §18.1 of
`multiplayer.md` (ships alongside; dedicated `_tompouce-director` user,
state dir `/var/tompouce-director` mode 0700, `login.conf` caps instead
of the systemd resource lines, `rc_reload=YES`; SIGHUP reloads config and
the TLS certificate). On castor everything goes through Salt — no hand
edits on the machine.

On OpenBSD the director locks `unveil(2)` and applies `pledge(2)` before
loading persisted rooms or serving requests. The configured state directory
is writable, and the admin socket can be removed at shutdown. The config
file, creation-token file, and TLS cert/key are available read-only for
reload. Startup-only files such as the admission key and the client CA
are loaded before sandboxing.

To switch to `invite-only` by SIGHUP, declare `creation_tokens_file` at
startup even if room creation initially uses another mode. Restart to
change its path. To rotate reloadable files, replace the files at the
same paths. Changing a symlink to point at a new target or recreating a
directory in those paths requires a restart.

### FreeBSD

```
sudo pkg install cmake ninja pkgconf libwebsockets libsodium cjson \
  ca_root_nss
```

Reference-grade (no live FreeBSD host validated yet): adapt the OpenBSD
`rc.d` script to `/usr/local/etc/rc.d/tompouce_director` with an
`rcvar` (`tompouce_director_enable`), then `sysrc
tompouce_director_enable=YES` and `service tompouce_director start`.

## 5. Caddy (self-hosted reference)

Single proxy: the director serves the front door, the API and the
WebSocket on one port, so one `reverse_proxy` covers everything.
WebSocket upgrade and ACME are automatic. On castor this role belongs to
relayd (§3); do not run Caddy there.

```caddy
bakery.andrath.nl {
    reverse_proxy 127.0.0.1:7420 {
        flush_interval -1
        # Pass the director's response headers through untouched. In
        # particular do NOT add a `header Content-Security-Policy ...`
        # rule here: Caddy would replace the director's policy and the
        # jam pages would break (see §2). HSTS and friends are safe:
        # header Strict-Transport-Security "max-age=31536000; includeSubDomains"
    }
    log {
        output file /var/log/caddy/jam.log {
            roll_size 50MiB
            roll_keep 3
            roll_keep_for 168h
        }
        # Goal: no request URI (it carries room and invite ids),
        # no headers, masked IPs, 7-day retention via roll_keep_for.
        # Syntax per the Caddy `log` directive docs; re-check on upgrade.
        format filter {
            fields {
                request>uri delete
                request>headers delete
                request>remote_ip ip_mask 24 32
                request>client_ip ip_mask 24 32
            }
            wrap json
        }
    }
}
```

## 6. nginx (self-host reference)

Reference-grade: follows the §2 table, not yet validated with `nginx -t`
on a live host. Single proxy, like Caddy — one upstream, ACME excepted.
WebSocket headers are sent unconditionally (the standard recipe; harmless
on plain HTTPS).

```nginx
upstream director { server 127.0.0.1:7420; }

# Access log WITHOUT request URIs (room ids) or Referer.
log_format jam '$remote_addr - $remote_user [$time_local] '
               '"$request_method - $status $body_bytes_sent" '
               '"$http_user_agent"';

server {
    listen 443 ssl;
    server_name bakery.andrath.nl;
    ssl_certificate /etc/letsencrypt/live/bakery.andrath.nl/fullchain.pem;
    ssl_certificate_key /etc/letsencrypt/live/bakery.andrath.nl/privkey.pem;
    ssl_protocols TLSv1.2 TLSv1.3;
    add_header Strict-Transport-Security "max-age=31536000; includeSubDomains" always;
    # Do NOT add_header Content-Security-Policy on proxied locations:
    # nginx would send it *alongside* the director's own policy and
    # browsers enforce both (see §2). The static-root variant below is
    # the only place a CSP belongs — the §3 static policy.
    access_log /var/log/nginx/jam.log jam;

    location /.well-known/acme-challenge/ { root /var/www/acme; }

    location / {
        proxy_pass http://director;
        proxy_http_version 1.1;
        proxy_set_header Upgrade $http_upgrade;
        proxy_set_header Connection "upgrade";
        proxy_set_header Host $host;
        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
        proxy_connect_timeout 10s;
        proxy_read_timeout 600s;
        proxy_send_timeout 600s;
    }
}
```

Serving the front door from a separate static root instead is also fine:
keep the ACME exception, add `location /j/`, `/o/`, `/v1/` and exact
`location = /v1` blocks with the same `proxy_*` lines, and point
`location /` at the static root. The log format stays URI-free either way.
A static root takes the §3 static CSP (header plus the `<meta>` sync
note there); the proxied locations never take one.

## 7. Apache httpd (self-host reference)

Same status as nginx: follows the §2 table, not yet validated with
`apachectl configtest` on a live host. Needs `proxy`, `proxy_http`,
`proxy_wstunnel` (2.4.47+ for `upgrade=`), `headers`, `ssl`, `rewrite`.
Single proxy, like Caddy: everything except ACME goes to the director.

```apache
<VirtualHost *:443>
    ServerName bakery.andrath.nl
    SSLEngine on
    SSLCertificateFile /etc/letsencrypt/live/bakery.andrath.nl/fullchain.pem
    SSLCertificateKeyFile /etc/letsencrypt/live/bakery.andrath.nl/privkey.pem
    SSLProtocol -all +TLSv1.2 +TLSv1.3
    Header always set Strict-Transport-Security "max-age=31536000; includeSubDomains"
    # No Header set/add Content-Security-Policy here: `set` would replace
    # the director's own policy and `add` would stack a second one —
    # browsers enforce both, so either breaks the jam pages (see §2).
    # The static-split DocumentRoot below is the only place that takes
    # the §3 static policy.
    ProxyTimeout 600
    ProxyPreserveHost On
    # Access log WITHOUT request line (room ids) or Referer:
    LogFormat "%h %l %u %t \"%m - %>s %b\" \"%{User-Agent}i\"" jam
    CustomLog logs/jam.log jam

    Alias /.well-known/acme-challenge /var/www/acme
    <Directory /var/www/acme>Require all granted</Directory>
    ProxyPass "/.well-known/" "!"

    RewriteEngine On
    RewriteCond %{HTTP:Upgrade} websocket [NC]
    RewriteRule "^/v1(.*)$" "ws://127.0.0.1:7420/v1$1" [P]
    ProxyPass "/" "http://127.0.0.1:7420/"
    ProxyPassReverse "/" "http://127.0.0.1:7420/"
</VirtualHost>
```

Same static-split option as nginx: keep the ACME exception, `ProxyPass`
only `/j/`, `/o/`, `/v1/` (plus the `/v1` WebSocket rewrite) to the
director, and point `DocumentRoot` at the static front door. The `LogFormat`
stays URI-free either way. A static `DocumentRoot` takes the §3 static
CSP (header plus the `<meta>` sync note there); the proxied paths never do.

## 8. Verification (every proxy, every deploy)

1. Route proof: `GET https://host/j/<26-char-room>` (any 26 lowercase
   base32 chars, e.g. all `a`) must answer 200 with the director's
   headers (`content-security-policy:` carrying `frame-ancestors 'none'`);
   `GET https://host/` must answer with the front-door headers (director
   or static server, depending on the split). (`/j/x` 404s without those
   headers — that only proves *something* answered, so use the valid
   room form for the header proof.)
   Exactly one `content-security-policy` header must be present on every
   response: two means the proxy stacked its own onto the director's
   (or a page meta contradicts the header) and browsers enforce both.
   Uptime check: `GET https://host/healthz` returns 200 with JSON status
   (`{"status":"ok","rooms":N,"members":N,"connections":N}` — aggregate
   counts, no ids or names). `GET https://host/metrics` returns 200
   Prometheus text (same gauges plus uptime, build version, per-kind
   rate-limit drops, connection/TX caps, event-loop lag, load-shedding
   state and refused joins); both send `Access-Control-Allow-Origin: *`.
   When the 1 Hz sweep is more than 50 ms late, new `auth`/`join` frames
   get `error busy` and `POST /v1/rooms` gets 503 `{"error":"busy"}`;
   existing rooms and frames keep flowing until the next on-time sweep.
2. A WebSocket handshake against `/v1` upgrades (101).
3. ACME still green (the challenge path is untouched by the jam rules).
4. Logs: send a canary `/j/<room>` request over both HTTP (port 80) and
   HTTPS, then grep the relayd syslog and `/var/www/logs/access.log` for
   the room id and `Referer`; both must be absent. On castor the default
   redirect server is `no log` and `listen.conf` uses
   `log style connection`; pre-fix entries stay in the current log until
   it rotates.
5. Timeouts: an idle WebSocket survives past 120 s.

### 8.0 Automated front-door check

`scripts/relayd-staging-check.py` runs the TLS, header and quota checks
against a deployed host. It never creates a room and never sends a
fragment:

```sh
scripts/relayd-staging-check.py --url https://staging.example
```

It requires TLS 1.2 or 1.3 (reports 1.3 when offered), HSTS, exactly one
CSP on every response with the jam directives on `/j/<room>` and
`/o/<room>`, the front-door policy on `/`, `no-store` and the security
headers on jam pages, aggregate-only `/healthz` and `/metrics` with CORS,
the `/v1` WebSocket upgrade, and a 404 for a malformed `/j/` room. The
2026-12-07 run against `bakery.andrath.nl` passed with TLS 1.3, HSTS,
one CSP, a 101 WebSocket, and the optional PoW quota check. Proxy log
redaction still requires operator access to the logs.

`--quota` additionally waits for a fresh `/v1/pow` bucket and expects a
429 within 31 requests. Use it only on staging: it consumes one `/24`
bucket for about a minute. The same path is exercised locally against a
`--trust-proxy` director with:

```sh
scripts/relayd-staging-check.py --url http://127.0.0.1:7420 \
    --allow-http --skip-front --no-ws --quota --client-ip 203.0.113.7
```

`--client-ip` is for that direct local check only; a deployed run must let
relayd set `X-ClientIP`/`X-Forwarded-For`.

### 8.1 Live collab recovery smoke test

`tests/test_collab_live.c` exercises the current client and director against
a running instance, not a local fixture. It creates a disposable room through
the public PoW endpoint, mints a one-use editor invite, joins a second
isolated client, synchronizes a 70 KiB document (larger than the 64 KiB live
update cap), forces the owner's shared-document deadline, verifies that the
editor answers with a kind 5 recovery snapshot and that the owner reloads the
recovered document, then deletes the room with the owner-only `room_delete`
control.

```sh
TOMPOUCE_LIVE_URL=wss://bakery.andrath.nl/v1 \
    ./build/tests/test_collab_live
```

or through CTest:

```sh
TOMPOUCE_LIVE_URL=wss://bakery.andrath.nl/v1 \
    ctest --test-dir build -R '^collab_live$' --output-on-failure
```

The test is labelled `live`; without `TOMPOUCE_LIVE_URL` it prints a skip and
exits successfully, so the default suite never creates a room. `--url URL`
overrides the environment, `--timeout SECONDS` bounds the run (default 120),
and `--keep-state` keeps the isolated XDG tree and prints its path.

Each client runs with its own `XDG_CONFIG_HOME` and `XDG_CACHE_HOME` under a
temporary directory, so the user's config, engine, audio and desktop state
are untouched. The invite link is written 0600 inside that tree and unlinked
by the editor. The test removes the tree unless `--keep-state` is set.
It checks the room's owner challenge before and after the delete request.
If a run cannot finish, the
owner attempts a final room deletion; a transport failure before that can
leave the room until the director's idle sweep, so inspect and remove the
kept tree once the failure is understood.

For an invite-only instance, export
`TOMPOUCE_COLLAB_CREATION_TOKEN` before the run. The public
`POST /v1/rooms` quota is per source prefix (five per day with
`--trust-proxy`). Delete-on-success releases the active-room slot, but the
daily creation quota still applies; use a staging director or a creation
token for high-frequency runs.

### 8.2 LAN discovery and room list

For a managed local director, run this in Tompouce instead of starting a
separate process:

```text
/collab host --local
```

Tompouce starts `tompouce-director` on a free LAN port, connects to it and
hosts a private room. The sidecar is advertised through the same discovery
paths below, invite links use the host's LAN address, and `/collab leave`
or TUI shutdown stops it. Source builds need `-DWITH_DIRECTOR=ON`; the
normal installer includes the sidecar. A reproducible three-host tmux workflow
is available in `scripts/collab-lan-tmux-qa.py`; see
`docs/collab-lan-testing.md`.

To run the director manually, it advertises itself over mDNS
(`_tompouce-collab._tcp.local`) and answers a bounded UDP broadcast fallback
on port 5354. No public server, DNS or Avahi dependency is needed. Dual-stack
announcements sharing the director fingerprint and port are flattened to
one scan result, preferring mDNS and then IPv4 for the room-list endpoint.

```sh
tompouce-director --listen 0.0.0.0:7420 --insecure-lan \
    --node-name living-room \
    --lobby living-room=<26-char-base32-room-id>
```

The client scans and joins a public lobby from the discovered room list.
`/collab scan` opens the interactive picker; the numbered form remains
scriptable:

```text
/collab scan          # pick a node, then a public room
/collab scan 1
/collab join 1
```

Use `--node-name` on a manually run director. A client that owns a managed
local director uses `/node servername <name>`, which renames it in place
through the private admin socket and re-announces without a restart. Open
UDP 5353 for the IPv4/IPv6 mDNS groups, UDP 5354 for the
IPv4 broadcast/IPv6 fallback group, and TCP to the director port on the LAN
interface. A wildcard `--listen 0.0.0.0:PORT` or `--listen [::]:PORT` binds both
address families. Wildcard binds advertise an available private IPv4 address
and an available IPv6 ULA or link-local address. A
specific IPv4 or IPv6 address restricts both the listener and the
announcement to that family. An explicit link-local IPv6 bind needs an
interface zone, for example `--listen '[fe80::1%eth0]:7420'`.

`GET /v1/rooms` is unauthenticated metadata on `--insecure-lan` listeners.
It includes the node name/fingerprint,
public lobby ids, and private-room labels/counts with `invite:true`. It
never contains room keys or invite secrets. A public lobby is plaintext;
private rooms are E2E. Browser requests to the room list and WebSocket on
these listeners use a numeric host or localhost and a matching Origin
when the browser sends one. On a LAN, `/collab invite editor --link` shows
an `http://` invite link in a private view. Its fragment carries the room key and invite
secret; share it only through a private channel, and join it with
`/collab join <link>` (plaintext `ws://` on the LAN). Alternatively use
`/collab invite editor --code` and `/collab join-code <host:port> <code>`
with the generated passphrase; the director stores only the wrapped
invite and checks its expiry, uses, revocation and epoch. Discovery exposes node
presence, names, fingerprints and lobby ids. The fingerprint is announced
without authentication. Use a trusted network for plaintext control traffic.

## 9. Known gaps

- `--trust-proxy` consumes `X-ClientIP` (preferred) or the last
  `X-Forwarded-For` token only when the TCP peer is loopback, and only
  with a loopback `--listen`. It then applies per-prefix token buckets:
  `/24` for IPv4, `/56` for IPv6. `GET /v1/pow` allows 30 per minute
  (burst 30); `POST /v1/rooms` allows 5 per day (burst 5). Without the
  flag the headers are ignored and these quotas stay off rather than
  throttling every client under the loopback address. Relayd on castor
  already sets both headers. PoW difficulty is adaptive: 16 bits idle,
  18 after four successful creations in a minute, 20 after eight (the
  current client cap). With `--trust-proxy`, `POST /v1/rooms` also
  enforces 20 active non-lobby rooms per prefix; the creator prefix is
  persisted with the room and capacity is released by deletion or idle
  expiry.
- Caddy/nginx/Apache configs above are reference-grade, checked against
  documentation rather than a live `caddy validate` / `nginx -t` /
  `apachectl configtest`; relayd/httpd are validated against castor plus
  man pages.
- OpenBSD syslog noise, not a crash: every accepted TCP connection logs
  `tompouce-director: vfprintf %s NULL in "%s|%s"`. That is OpenBSD libc
  reporting a NULL `%s` argument (it substitutes `(null)` and continues);
  the format is libwebsockets' per-connection tag
  (`lws_create_new_server_wsi`, NULL `desc` from its own listen-accept
  path), not a director format string — the director never passes NULL
  to printf, and empty rooms are rejected cleanly with `schema`
  errors. Harmless, but filter it in log monitoring if it bothers; the
  real fix belongs upstream (guard the NULL `desc`).
- The Hugo front door itself (`/htdocs` on castor) is deployed separately.

## 10. Operator census, bans and the admin socket

When two clients disagree about room state ("we joined but we don't see
each other"), aggregate `/healthz` cannot tell you which members the
director actually holds. The director exposes a permission-gated Unix
socket for the census and moderation; there is no operator TCP listener.
By default it is `<state-dir>/admin.sock`, created 0600 inside the 0700
state directory. `--admin-socket PATH` accepts an absolute path whose
parent is a real directory owned by the director account and writable
only by that account. `--no-admin-socket` disables the socket.

The installer places `tompouce-directorctl` next to the director:

```
tompouce-directorctl rooms
tompouce-directorctl rooms --json
tompouce-directorctl bans --room <room-id>
tompouce-directorctl unban --room <room-id> --pk <base64-public-key>
tompouce-directorctl delete --room <room-id>
tompouce-directorctl node-name --name <name>
tompouce-directorctl health
```

On OpenBSD, run it as the service user (`doas -u _tompouce-director
tompouce-directorctl rooms`) or as root. The client defaults to
`$TOMPOUCE_DIRECTOR_SOCKET`, then the platform state directory; use
`--socket PATH` for a custom `--state-dir`.

`rooms` returns every used room with its lobby name (or `false`), member
ids, certificate roles, listener flags, seconds since last activity,
used slots, pending invites, epoch, clock/key epochs, quantum and lock
state. `bans` lists permanent bans and temporary kick bans (with the
rekey epoch at which they expire); permanent entries also show the source
prefix captured with the key, if any. `unban` removes one matching ban and
persists immediately when a state directory is configured; a failed save
is reported and the in-memory change is reverted. Unbanning does not
admit the member: they still need an owner or invite proof to join.
`delete` removes an empty, non-lobby room and its state file immediately;
it refuses rooms with live members and configured lobbies. `health` is a
liveness stub.

The protocol is one newline-delimited JSON request per connection; there
is no token, HTTP or TCP surface. The public listener continues to 404
`/debug/*`, and the old debug listener is gone.

The director narrates sync-relevant events on stderr. On OpenBSD the
service has no stderr redirection from rc.d, so the director connects
fd 2 to `/dev/log` automatically when stderr is not a tty; the shipped
`syslog.conf` rule sends those lines to `/var/log/tompouce-director.log`.
`--syslog` forces the connection (useful on Linux), `--no-syslog` keeps
stderr separate, and an interactive run keeps the terminal.

```
tompouce-director: connect connections=1
tompouce-director: create room=<id>
tompouce-director: join room=<id> lobby=tokyo member=1 role=editor members=1
tompouce-director: join room=<id> member=2 role=editor members=2
tompouce-director: eval room=<id> member=2 slot=0 seq=1
tompouce-director: tempo room=<id> cps=0.500000 clock_seq=3
tompouce-director: kick room=<id> by=1 target=2 ban=0 members=1
tompouce-director: leave room=<id> member=1 explicit members=0
tompouce-director: leave room=<id> member=2 retained members=1
tompouce-director: delete room=<id> by=1
tompouce-director: disconnect connections=0
tompouce-director: error room=<id> member=1 code=perm msg=...
```

Connections, room creation/deletion, joins, explicit leaves, transport
drops, resume-timeout reaps, replacements, evals (slot + director seq),
tempo applications, kicks and bans, room config changes and every
refused request show up with room and member ids plus live member
counts. Nicknames are E2E sealed and never logged; `members=` and the
member/role ids are the director's view. Event lines pass through a
redactor: labeled secrets, long base64/hex tokens, URLs and fragments,
IPv4/IPv6 literals and private-key blocks become `[redacted]`; room and
member ids and counters remain readable. When two clients disagree about
room state ("we joined but we don't see each other"), compare this log
against their F7 rosters: members present here but missing there means
the client dropped the roster, not the join. The log carries ids, roles
and counters only — the same rule as the operator census: never keys,
tokens, sealed blobs, profiles, addresses or slot content. It stays on
the box; the proxy access logs keep their existing no-room-id rule.

Rules that keep this safe, all enforced in code and covered by
`director_admin`:

- The socket path must fit `sockaddr_un`; a pre-existing non-socket is
  never replaced, a stale socket is removed, and the new socket is
  created under `umask 0077` then chmodded 0600.
- At most eight clients, a 4 KiB request buffer and a 2 s idle deadline;
  responses are written nonblocking so a stalled client cannot block the
  event loop.
- The census never carries resume tokens, sealed blobs, certificates,
  nick plaintext, peer addresses, slot bodies or keys — member ids,
  roles and counters only. `bans` carries public keys and epochs only.
- The socket never appears on a network interface. Never bind-mount,
  forward or proxy the state directory into a public-facing service.
