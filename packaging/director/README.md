# Tompouce director service files

Rendered copies of these files are installed by `install.sh --director`
into `<prefix>/share/tompouce-director/` with the install's binary path,
`--listen` address and `--state-dir` baked in. When run as root the
installer also places the platform-appropriate file where the service
manager expects it (and only prints the enable command — nothing is
enabled automatically).

| File | Platform | Installed to (as root) |
|---|---|---|
| `tompouce-director.service.in` | Linux, system | `/etc/systemd/system/tompouce-director.service`, then `systemctl daemon-reload` and `systemctl enable --now tompouce-director` |
| `tompouce-director.user.service.in` | Linux, user | `~/.config/systemd/user/tompouce-director.service`, then `systemctl --user daemon-reload` and `systemctl --user enable --now tompouce-director` |
| `tompouce_director.openbsd` | OpenBSD | `/etc/rc.d/tompouce_director`, then `rcctl enable tompouce_director` and `rcctl start tompouce_director` (via Salt on castor — no hand edits) |
| `tompouce_director.freebsd` | FreeBSD | `/usr/local/etc/rc.d/tompouce_director`, then `sysrc tompouce_director_enable=YES` and `service tompouce_director start` |
| `tompouce-director.sysv` | SysV (Debian-style) | `/etc/init.d/tompouce-director`, then `update-rc.d tompouce-director defaults` and `service tompouce-director start` |

Configuration today is the flags baked into `ExecStart`/`daemon_flags`/
`command_args` (`--listen`, `--state-dir`, `--admin-socket`,
`--trust-proxy`; `--cert`/`--key` for native TLS instead of a proxy) plus
an optional `--config PATH` key=value file (`room_creation`,
`store_total_bytes`, `max_connections`, `max_queued_bytes`,
`creation_tokens_file`). Pass `--config` to the
installer to bake it into the service; the file must already exist and be
readable by the service account. The OpenBSD rc.d and systemd templates
send `SIGHUP` on `reload`; a rejected reload keeps the previous settings.
The installer also places
`tompouce-directorctl` next to the director; it
talks to the operator socket, not TCP. `--trust-proxy` is only valid with
a loopback `--listen` and enables the per-prefix quotas when the local
proxy sets `X-ClientIP`/`X-Forwarded-For`. On OpenBSD the service wires
stderr to `/dev/log` when it is not a tty, so connection, room and
moderation lines reach syslog without an rc.d change; `--no-syslog`
disables that. For everything in front of the
director (TLS proxy, front-door paths, log posture) see
`docs/hosting.md`.
