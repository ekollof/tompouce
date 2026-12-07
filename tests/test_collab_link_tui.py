"""TUI :join consent prompt, using an isolated PTY and config directory."""
import base64
import fcntl
import os
import pty
import select
import signal
import socket
import struct
import subprocess
import tempfile
import termios
import time
from pathlib import Path

from terminal_screen import screen_text

ROOT = Path(__file__).resolve().parents[1]
BINARY = os.environ.get("TOMPOUCE_TEST_BINARY", str(ROOT / "build" / "tompouce"))
ROOM = "mfrggzdfmztwq2lknnwg23tpoa"


def b64(data):
    return base64.urlsafe_b64encode(data).decode().rstrip("=")


def b32(data):
    return base64.b32encode(data).decode().lower().rstrip("=")


def invite_link():
    opk = bytes(range(0x40, 0x60))
    invite_id = bytes(range(16))
    isk = base64.urlsafe_b64decode(
        "ICEiIyQlJicoKSorLC0uLzAxMjM0NTY3ODk6Ozw9Pj8prLrhQbzK8LIuGpTTTQvHNh5SbQv-EsiXlLyTIpZt1w"
        + "=="
    )
    key = bytes(range(0x80, 0xA0))
    return (
        f"tompouce://join/127.0.0.1:1/{ROOM}"
        f"#v=1&o={b64(opk)}&n={b32(invite_id)}&i={b64(isk)}&k={b64(key)}&e=0"
    ), b64(key)


def owner_link():
    seed = bytes(range(0x30, 0x50))
    seed_b64 = b64(seed)
    opk = bytes.fromhex("8bb04e1c1b83dddf311f5bcddf7c50ede3c0802f47ec796e2a131cf41298d9f3")
    key = bytes(range(0x80, 0xA0))
    room = "b" * 25 + "4"
    return (
        f"tompouce://join/127.0.0.1:1/o/{room}"
        f"#v=1&s={seed_b64}&k={b64(key)}&e=0"
    ), (seed_b64, b64(key))


def wait_for(master, process, output, needles, state, timeout=8):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        ready, _, _ = select.select([master], [], [], 0.1)
        if ready:
            try:
                chunk = os.read(master, 65536)
            except OSError:
                chunk = b""
            if chunk:
                output.extend(chunk)
        if not state["negotiated"] and b"\x1b[c" in output:
            os.write(master, b"\x1b[1;1R\x1b[?1;2c")
            state["negotiated"] = True
        screen = screen_text(bytes(output))
        if all(needle in screen for needle in needles):
            return
        if process.poll() is not None:
            raise AssertionError(f"tompouce exited early: {screen!r}")
    raise AssertionError(f"timed out waiting for {needles!r}: {screen_text(bytes(output))!r}")


def main():
    guide = (Path(__file__).resolve().parents[1] / 'docs/collab.md').read_text()
    assert '## User guide (current build)' in guide
    assert 'experimental' in guide
    assert '--qr' in guide
    link, secret = invite_link()
    owner, owner_secrets = owner_link()
    with tempfile.TemporaryDirectory(prefix="tompouce-link-tui-") as root:
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 32, 120, 0, 0))
        env = dict(
            os.environ,
            TERM="xterm-256color",
            XDG_CONFIG_HOME=root,
            XDG_CACHE_HOME=root,
            XDG_STATE_HOME=root,
            TOMPOUCE_BANKS=root,
            TOMPOUCE_AUDIO_BACKEND="unknown",
        )
        env.pop("TMUX", None)
        env.pop("STY", None)
        with socket.socket() as sentinel:
            sentinel.bind(("127.0.0.1", 0))
            sentinel.listen()
            port = sentinel.getsockname()[1]
            startup_link = link.replace("127.0.0.1:1/", f"127.0.0.1:{port}/")
            for args in (["--ui", "--collab", f"ws://127.0.0.1:{port}/v1"],
                         ["--mcp", "--ui", "--noconfirm", "--join", startup_link]):
                failed = subprocess.run([BINARY, *args], input=b"", capture_output=True,
                                        start_new_session=True, timeout=5, env=env, cwd=root)
                assert failed.returncode == 1, failed.stderr
                assert b"terminal initialization failed" in failed.stderr, failed.stderr
                assert failed.stdout == b"", failed.stdout
                assert not select.select([sentinel], [], [], 0)[0], "connected before TUI init"
        process = subprocess.Popen(
            [BINARY, "--code", ""], stdin=slave, stdout=slave, stderr=slave,
            env=env, cwd=root,
        )
        os.close(slave)
        output = bytearray()
        state = {"negotiated": False}
        try:
            wait_for(master, process, output, [b"Type code"], state)
            os.write(master, b"\x1bOQ/collab share fixture\r")
            wait_for(master, process, output, [b"join a room first"], state)
            for command in ("/join ", ":join ", "/collab join "):
                os.write(master, f"\x1bOQ{command}{link}\r".encode())
                wait_for(master, process, output, [
                    b"host=127.0.0.1:1", ROOM.encode(), b"owner=", b"role=invite",
                    b"y/Enter = yes",
                ], state)
                assert secret.encode() not in screen_text(bytes(output))
                assert all(value.encode() not in screen_text(bytes(output))
                           for value in owner_secrets)
                os.write(master, b"n")
                wait_for(master, process, output, [b"Jam join cancelled"], state)
            os.write(master, f"\x1bOQ/join {owner}\r".encode())
            wait_for(master, process, output, [
                b"host=127.0.0.1:1", b"role=owner", b"y/Enter = yes",
            ], state)
            assert all(value.encode() not in screen_text(bytes(output))
                       for value in owner_secrets)
            os.write(master, b"n")
            wait_for(master, process, output, [b"Jam join cancelled"], state)
            # QR flag is parsed before the owner check; bad extra tokens
            # still show the documented usage.
            os.write(master, b"\x1bOQ/collab invite editor --qr\r")
            wait_for(master, process, output, [b"join a room first"], state)
            os.write(master, b"\x1bOQ/collab invite editor 1 1 --qr extra\r")
            wait_for(master, process, output, [b"usage: /collab invite"], state)
            # Submit both commands in one PTY write so screen parsing on
            # the test side cannot consume the first scan's whole window.
            os.write(master, b"\x1bOQ/collab scan\r\x1bOQ/collab scan\r")
            wait_for(master, process, output,
                     [b"Scanning LAN", b"LAN scan already running"], state)
            os.write(master, b"\x11")
            deadline = time.monotonic() + 8
            while process.poll() is None and time.monotonic() < deadline:
                ready, _, _ = select.select([master], [], [], 0.1)
                if ready:
                    try:
                        output.extend(os.read(master, 65536))
                    except OSError:
                        pass
            assert process.poll() == 0, f"tompouce did not exit cleanly: {process.poll()}"
            assert secret.encode() not in screen_text(bytes(output))
            assert all(value.encode() not in screen_text(bytes(output))
                       for value in owner_secrets)
        finally:
            if process.poll() is None:
                process.send_signal(signal.SIGTERM)
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
            os.close(master)
    noconfirm_skip(link)
    print("collab link tui ok")


def noconfirm_skip(link):
    """TOMPOUCE_NOCONFIRM=1 skips the join consent prompt (closed port
    refuses fast, so the join attempt fails deterministically)."""
    with tempfile.TemporaryDirectory(prefix="tompouce-noconfirm-") as root:
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 32, 120, 0, 0))
        env = dict(
            os.environ,
            TERM="xterm-256color",
            XDG_CONFIG_HOME=root,
            XDG_CACHE_HOME=root,
            XDG_STATE_HOME=root,
            TOMPOUCE_BANKS=root,
            TOMPOUCE_AUDIO_BACKEND="unknown",
            TOMPOUCE_NOCONFIRM="1",
        )
        env.pop("TMUX", None)
        env.pop("STY", None)
        process = subprocess.Popen(
            [BINARY, "--code", ""], stdin=slave, stdout=slave, stderr=slave,
            env=env, cwd=root,
        )
        os.close(slave)
        output = bytearray()
        state = {"negotiated": False}
        try:
            wait_for(master, process, output, [b"Type code"], state)
            os.write(master, f"\x1bOQ/join {link}\r".encode())
            wait_for(master, process, output, [b"join failed"], state)
            screen = screen_text(bytes(output))
            assert b"y/Enter = yes" not in screen, screen
        finally:
            if process.poll() is None:
                process.send_signal(signal.SIGTERM)
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
            os.close(master)
    print("collab link tui noconfirm ok")


if __name__ == "__main__":
    main()
