#!/usr/bin/env python3
"""Reproducible three-host Jam LAN QA using owned tmux sessions.

The harness never attaches to or changes an installed Tompouce session. It
creates temporary git worktrees, isolated XDG directories and uniquely named
tmux sessions on each host, then removes them unless --keep is given.
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass
import os
from pathlib import Path
import re
import shlex
import socket
import subprocess
import sys
import tempfile
import time
from urllib.parse import urlsplit


@dataclass
class Host:
    name: str
    repo: str
    worktree: str
    root: str
    session: str
    created_worktree: bool = False


def ssh_command(host: str, args: list[str]) -> list[str]:
    """Build an ssh argv that reconstructs ``args`` exactly on the remote host.

    ssh joins its arguments and lets the remote shell parse the result, so a
    literal string argument containing ``&&``, spaces or quotes would run in
    the wrong place. Quote every argument so the remote shell sees the exact
    argv, including multi-word strings.
    """
    remote = " ".join(shlex.quote(part) for part in args)
    return ["ssh", "-o", "ConnectTimeout=10", host, remote]


def run(args: list[str], *, host: str | None = None, input_text: str | None = None,
        check: bool = True, timeout: int = 120) -> subprocess.CompletedProcess:
    command = list(args)
    if host and host != "local":
        command = ssh_command(host, command)
    return subprocess.run(command, input=input_text, text=True,
                          capture_output=True, check=check, timeout=timeout)


def shell(host: str | None, command: str, *, check: bool = True,
          timeout: int = 120, input_text: str | None = None) -> subprocess.CompletedProcess:
    # run() handles remote quoting, so pass the command through raw.
    return run(["sh", "-c", command], host=host, check=check,
               timeout=timeout, input_text=input_text)


def tmux(host: str | None, *args: str, check: bool = True) -> subprocess.CompletedProcess:
    return run(["tmux", *args], host=host, check=check, timeout=30)


def send_text(host: str | None, session: str, text: str) -> None:
    tmux(host, "send-keys", "-t", session, "-l", text)


def send_key(host: str | None, session: str, key: str) -> None:
    tmux(host, "send-keys", "-t", session, key)


def capture(host: str | None, session: str) -> str:
    result = tmux(host, "capture-pane", "-p", "-J", "-S", "-80", "-t", session)
    return result.stdout


def wait_for(host: str | None, session: str, needle: str, timeout: float = 30) -> str:
    deadline = time.monotonic() + timeout
    last = ""
    while time.monotonic() < deadline:
        last = capture(host, session)
        if needle in last:
            return last
        time.sleep(0.2)
    raise AssertionError(f"{host or 'local'}: timed out waiting for {needle!r}\n{last[-3000:]}")


def read_log(host: str | None, root: str) -> str:
    result = shell(host, f"cat {shlex.quote(root + '/console.log')}", check=False)
    return result.stdout if result.returncode == 0 else ""


def wait_log(host: str | None, root: str, pattern: str, timeout: float = 30) -> str:
    deadline = time.monotonic() + timeout
    last = ""
    while time.monotonic() < deadline:
        last = read_log(host, root)
        if re.search(pattern, last):
            return last
        time.sleep(0.2)
    raise AssertionError(f"{host or 'local'}: timed out waiting for log {pattern!r}\n{last[-3000:]}")


def parse_status(log: str) -> dict[str, float | int]:
    status: dict[str, float | int] = {}
    for line in log.splitlines():
        match = re.search(r"Jam: clock eps ([0-9.]+)ms drift ([+-]?[0-9]+)ppm", line)
        if match:
            status["eps_ms"] = float(match.group(1))
            status["drift_ppm"] = int(match.group(2))
        match = re.search(r"Jam: max delay ([0-9.]+)ms", line)
        if match:
            status["max_delay_ms"] = float(match.group(1))
        match = re.search(r"Jam: window re-anchors ([0-9]+)", line)
        if match:
            status["reanchors"] = int(match.group(1))
        match = re.search(r"Jam: epoch .* eval_seq ([0-9]+)", line)
        if match:
            status["eval_seq"] = int(match.group(1))
    return status


def parse_scan(log: str) -> list[str]:
    return [line for line in log.splitlines()
            if re.match(r"\s*(lan [0-9]+:|lan node [0-9]+:|room [0-9]+:)", line)]


def wait_for_regex(host: str | None, session: str, pattern: str,
                   timeout: float = 30) -> str:
    deadline = time.monotonic() + timeout
    last = ""
    compiled = re.compile(pattern)
    while time.monotonic() < deadline:
        last = capture(host, session)
        if compiled.search(last):
            return last
        time.sleep(0.2)
    raise AssertionError(
        f"{host or 'local'}: timed out waiting for {pattern!r}\n{last[-3000:]}")


def extract_invite(pane: str) -> str:
    # The invite modal wraps the link at the pane width and tmux -J does not
    # rejoin rows the application drew itself, so stitch continuation rows.
    lines = [line.rstrip() for line in pane.splitlines()]
    for index, line in enumerate(lines):
        start = re.search(r"https?://", line)
        if not start:
            continue
        text = line[start.start():]
        cursor = index
        while not re.search(r"&e=[0-9]+", text) and cursor + 1 < len(lines):
            continuation = lines[cursor + 1].strip()
            if not continuation:
                break
            text += continuation
            cursor += 1
            if len(text) > 4096:
                break
        match = re.search(r"https?://\S+?&e=[0-9]+", text)
        if match:
            return match.group(0)
    raise AssertionError(f"invite link not found in pane:\n{pane[-3000:]}")


def note(message: str) -> None:
    print(message, flush=True)


def safe_name(value: str) -> str:
    # Dots break tmux target parsing (session.window), so keep only
    # shell/tmux-safe name characters.
    return re.sub(r"[^A-Za-z0-9_-]+", "-", value).strip("-") or "host"


def prepare_worktree(host: Host, commit: str, build: bool) -> None:
    shell(host.name, f"git -C {shlex.quote(host.repo)} fetch origin -q")
    exists = shell(host.name, f"test -d {shlex.quote(host.worktree)}", check=False)
    if exists.returncode == 0:
        raise AssertionError(f"{host.name}: worktree already exists: {host.worktree}")
    shell(host.name,
          f"git -C {shlex.quote(host.repo)} worktree add --detach "
          f"{shlex.quote(host.worktree)} {shlex.quote(commit)}")
    host.created_worktree = True
    if build:
        shell(host.name,
              f"cmake -S {shlex.quote(host.worktree)} -B {shlex.quote(host.worktree + '/build')} "
              "-DWITH_DIRECTOR=ON")
        shell(host.name,
              f"cmake --build {shlex.quote(host.worktree + '/build')} "
              "--target tompouce tompouce-director --parallel 4", timeout=1800)


def launch_tui(host: Host, startup_wait: float) -> None:
    shell(host.name, f"mkdir -p {shlex.quote(host.root)}/config "
          f"{shlex.quote(host.root)}/share {shlex.quote(host.root)}/state "
          f"{shlex.quote(host.root)}/banks")
    tmux(host.name, "kill-session", "-t", host.session, check=False)
    tmux(host.name, "new-session", "-d", "-s", host.session, "-x", "160", "-y", "48")
    command = (
        f"cd {shlex.quote(host.worktree)} && "
        f"env -u TMUX TERM=xterm-256color "
        f"XDG_CONFIG_HOME={shlex.quote(host.root + '/config')} "
        f"XDG_DATA_HOME={shlex.quote(host.root + '/share')} "
        f"XDG_STATE_HOME={shlex.quote(host.root + '/state')} "
        f"TOMPOUCE_BANKS={shlex.quote(host.root + '/banks')} "
        "TOMPOUCE_AUDIO_BACKEND=unknown "
        f"./build/tompouce --noconfirm --console-log {shlex.quote(host.root + '/console.log')}"
    )
    send_text(host.name, host.session, command)
    send_key(host.name, host.session, "Enter")
    time.sleep(startup_wait)
    # Notcurses 3.0.17 + tmux 3.8 can wait forever on the sixel DA1 reply.
    # Retry the literal reply: an early attempt can be eaten by the shell
    # before the TUI enters raw mode. The repository PTY harness uses the
    # same canonical VT102 response.
    deadline = time.monotonic() + 40
    while True:
        send_text(host.name, host.session, "\x1b[?1;2c")
        time.sleep(1)
        pane = capture(host.name, host.session)
        if "Type code" in pane:
            break
        if time.monotonic() >= deadline:
            raise AssertionError(f"{host.name}: TUI did not start\n{pane[-3000:]}")
    send_key(host.name, host.session, "C-a")
    send_key(host.name, host.session, "BSpace")


def command(host: Host, text: str) -> None:
    send_key(host.name, host.session, "F2")
    time.sleep(0.4)
    send_text(host.name, host.session, text)
    send_key(host.name, host.session, "Enter")


def evaluate(host: Host, code: str) -> None:
    send_key(host.name, host.session, "Escape")
    send_key(host.name, host.session, "C-a")
    send_key(host.name, host.session, "BSpace")
    send_text(host.name, host.session, code)
    send_key(host.name, host.session, "C-r")


def director_pids(host: Host) -> list[int]:
    pattern = f"[t]ompouce-director.*{re.escape(host.root + '/state/tompouce/local-director')}"
    result = shell(host.name, f"pgrep -af {shlex.quote(pattern)} || true", check=False)
    pids = []
    for line in result.stdout.splitlines():
        fields = line.strip().split(None, 1)
        if fields and fields[0].isdigit():
            pids.append(int(fields[0]))
    return pids


def stop_tui(host: Host) -> None:
    tmux(host.name, "send-keys", "-t", host.session, "C-q", check=False)
    time.sleep(1)
    tmux(host.name, "kill-session", "-t", host.session, check=False)


def cleanup(hosts: list[Host], keep: bool) -> None:
    if keep:
        return
    for host in hosts:
        stop_tui(host)
        shell(host.name, f"rm -rf {shlex.quote(host.root)}", check=False)
        if host.created_worktree:
            shell(host.name,
                  f"git -C {shlex.quote(host.repo)} worktree remove --force "
                  f"{shlex.quote(host.worktree)}", check=False)


def wait_eval_applied(hosts: list[Host], seq: int, timeout: float = 30) -> None:
    """Poll /collab status until every host reports the expected eval_seq.

    Evaluation is asynchronous, so a single status command can run before the
    director's broadcast is applied and leave no matching log line.
    """
    pattern = re.compile(rf"eval_seq {seq}\b")
    deadline = time.monotonic() + timeout
    missing: list[str] = []
    while time.monotonic() < deadline:
        for host in hosts:
            command(host, "/collab status")
        time.sleep(2)
        missing = [host.name for host in hosts
                   if not pattern.search(read_log(host.name, host.root))]
        if not missing:
            return
    raise AssertionError(
        f"eval_seq {seq} not applied on: {', '.join(missing)}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--hosts", required=True,
                        help="comma-separated hosts; first host manages the director")
    parser.add_argument("--local-repo", default=str(Path.cwd()))
    parser.add_argument("--remote-repo", default="~/Work/tompouce")
    parser.add_argument("--commit", default="origin/master")
    parser.add_argument("--startup-wait", type=float, default=25,
                        help="seconds before sending the Notcurses DA1 workaround")
    parser.add_argument("--keep", action="store_true",
                        help="keep temporary roots, worktrees and tmux sessions")
    parser.add_argument("--output", type=Path,
                        help="directory for console logs (default: a new /tmp directory)")
    args = parser.parse_args(argv)

    names = [name.strip() for name in args.hosts.split(",") if name.strip()]
    if len(names) < 2 or len(names) > 3:
        parser.error("--hosts needs two or three hosts")
    if len(set(names)) != len(names):
        parser.error("--hosts contains duplicates")

    output = args.output or Path(tempfile.mkdtemp(prefix="tompouce-lan-qa-"))
    output.mkdir(parents=True, exist_ok=True)
    run_id = f"{os.getpid()}-{int(time.time())}"
    hosts: list[Host] = []
    for name in names:
        if name == "local":
            repo = str(Path(args.local_repo).expanduser().resolve())
        else:
            raw_repo = args.remote_repo
            repo_command = (f"cd {raw_repo} && pwd" if raw_repo.startswith("~")
                            else f"cd {shlex.quote(raw_repo)} && pwd")
            repo = shell(name, repo_command).stdout.strip()
            if not repo.startswith("/"):
                raise AssertionError(f"{name}: could not resolve repo {raw_repo!r}")
        hosts.append(Host(
            name=name,
            repo=repo,
            worktree=f"/tmp/tompouce-lan-qa-wt-{safe_name(name)}-{run_id}",
            root=f"/tmp/tompouce-lan-qa-run-{safe_name(name)}-{run_id}",
            session=f"lanqa-{safe_name(name)}-{run_id}",
        ))

    note(f"QA output: {output}")
    try:
        for host in hosts:
            note(f"[{host.name}] prepare {host.worktree}")
            prepare_worktree(host, args.commit, True)
        for host in hosts:
            note(f"[{host.name}] launch TUI")
            launch_tui(host, args.startup_wait)

        owner = hosts[0]
        note(f"[{owner.name}] /collab host --local")
        command(owner, "/collab host --local")
        wait_for(owner.name, owner.session, "hosting", timeout=30)
        wait_log(owner.name, owner.root, r"hosting .*local director", timeout=30)
        pids = director_pids(owner)
        assert len(pids) == 1, f"expected one managed director, got {pids}"

        note(f"[{owner.name}] create invite")
        command(owner, "/collab invite editor 4 --link")
        invite = extract_invite(wait_for(owner.name, owner.session, "Private invite"))
        send_key(owner.name, owner.session, "Escape")
        port = urlsplit(invite).port
        assert port, invite

        for guest in hosts[1:]:
            note(f"[{guest.name}] join {urlsplit(invite).hostname}:{port}")
            command(guest, f"/collab join {invite}")
            wait_for_regex(guest.name, guest.session, r"JAM:\d+", timeout=30)

        time.sleep(20)
        for host in hosts:
            command(host, "/collab status")
        time.sleep(2)
        statuses = {}
        expected_members = len(hosts)
        for host in hosts:
            log = wait_log(host.name, host.root,
                           rf"Jam: member {expected_members}", timeout=30)
            statuses[host.name] = parse_status(log)
            assert statuses[host.name].get("reanchors") == 0, statuses[host.name]
            assert statuses[host.name].get("eps_ms", 999) < 5, statuses[host.name]
        note(f"clock: {statuses}")

        guest = hosts[1]
        note(f"[{guest.name}] scan flattening")
        command(guest, "/collab scan")
        wait_log(guest.name, guest.root, r"lan 1:", timeout=30)
        command(guest, "/collab scan 1")
        guest_log = wait_log(guest.name, guest.root, r"room 1: private room", timeout=30)
        scan = parse_scan(guest_log)
        nodes = [line for line in scan if re.match(r"\s*lan [0-9]+:", line)]
        assert len(nodes) == 1, scan
        assert any("invite required" in line for line in scan), scan
        room_id = re.search(r"state connected room ([a-z2-7]{26})", guest_log)
        assert room_id, "room id missing from guest status"
        assert room_id.group(1) not in "\n".join(scan), scan
        send_key(guest.name, guest.session, "Escape")

        note(f"[{owner.name}] owner eval")
        evaluate(owner, 'note("c3 e3 g3")')
        wait_eval_applied(hosts, 1)
        note(f"[{guest.name}] guest eval")
        evaluate(guest, 'note("a2 e3")')
        wait_eval_applied(hosts, 2)

        note(f"[{owner.name}] leave and verify director shutdown")
        command(owner, "/collab leave")
        wait_for(owner.name, owner.session, "local director stopped", timeout=30)
        deadline = time.monotonic() + 10
        while director_pids(owner) and time.monotonic() < deadline:
            time.sleep(0.2)
        assert not director_pids(owner), "managed director survived leave"
        try:
            with socket.create_connection((urlsplit(invite).hostname, port), timeout=1):
                raise AssertionError("managed director port still open after leave")
        except OSError:
            pass

        note("PASS: managed local director, 3-host sync, eval and cleanup")
        return 0
    finally:
        for host in hosts:
            try:
                (output / f"{safe_name(host.name)}.log").write_text(read_log(host.name, host.root))
            except OSError:
                pass
        cleanup(hosts, args.keep)


def _format_error(error: Exception) -> str:
    if isinstance(error, subprocess.CalledProcessError):
        parts = [str(error)]
        if error.stdout:
            parts.append("stdout:\n" + error.stdout[-2000:])
        if error.stderr:
            parts.append("stderr:\n" + error.stderr[-2000:])
        return "\n".join(parts)
    return str(error)


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (AssertionError, subprocess.SubprocessError) as error:
        print(f"FAIL: {_format_error(error)}", file=sys.stderr)
        raise SystemExit(1)
