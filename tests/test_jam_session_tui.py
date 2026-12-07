"""Two-PTY Jam session: host, join, evals, typing sync, tempo, reconnect.

The owner starts a managed local director and mints a short code; a second
TUI redeems it. Both then exercise the user-facing room path: shared evals,
per-slot typing sync in the real editor, a tempo change, reconnect and leave.
All state is isolated; the director child is owned by the owner TUI.
"""
import fcntl
import os
import pty
import re
import select
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
from terminal_screen import screen_text  # noqa: E402

BINARY = os.environ.get('TOMPOUCE_TEST_BINARY',
                        str(ROOT / 'build' / 'tompouce'))
F2 = b'\x1bOQ'
F5 = b'\x1b[15~'
F7 = b'\x1b[18~'
CTRL_N = b'\x0e'


class Term:
    def __init__(self, root, name):
        self.name = name
        self.root = root
        self.closed = False
        self.master, self.slave = pty.openpty()
        fcntl.ioctl(self.slave, termios.TIOCSWINSZ,
                    struct.pack('HHHH', 32, 140, 0, 0))
        env = dict(os.environ, TERM='xterm-256color', HOME=root,
                   XDG_CONFIG_HOME=root, XDG_CACHE_HOME=root,
                   XDG_STATE_HOME=root, TOMPOUCE_BANKS=root)
        env.pop('TMUX', None)
        env.pop('STY', None)
        self.proc = subprocess.Popen([BINARY], stdin=self.slave,
                                     stdout=self.slave, stderr=self.slave,
                                     env=env, cwd=root)
        self.output = bytearray()
        self.negotiated = False

    def drain(self, seconds):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            if select.select([self.master], [], [], 0.02)[0]:
                try:
                    self.output.extend(os.read(self.master, 65536))
                except OSError:
                    return
                if not self.negotiated and b'\x1b[c' in self.output:
                    os.write(self.master, b'\x1b[1;1R\x1b[?1;2c')
                    self.negotiated = True

    def text(self):
        return screen_text(bytes(self.output)).decode(errors='replace')

    def wait(self, needle, timeout=20):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            self.drain(0.05)
            text = self.text()
            if needle in text:
                return text
            if self.proc.poll() is not None:
                raise AssertionError(
                    f'{self.name} exited waiting for {needle!r}: {text!r}')
        raise AssertionError(
            f'{self.name} missing {needle!r}: {self.text()[-4000:]!r}')

    def send(self, data, pause=0.15):
        os.write(self.master, data)
        self.drain(pause)

    def command(self, text):
        self.send(F2)
        self.send(text.encode() + b'\r', 0.3)

    def replace_editor(self, code):
        self.send(b'\x01')
        self.send(b'\x1b[200~' + code.encode() + b'\x1b[201~', 0.3)

    def close(self):
        if self.closed:
            return
        self.closed = True
        if self.proc.poll() is None:
            self.send(b'\x11')
            end = time.monotonic() + 8
            while self.proc.poll() is None and time.monotonic() < end:
                self.drain(0.05)
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
        os.close(self.master)
        os.close(self.slave)


def roster_count(text):
    match = re.search(r'occupants .*?\((\d+)\)', text)
    return int(match.group(1)) if match else None


def main():
    if not Path(BINARY).is_file():
        print('jam session TUI skipped: binary missing')
        return
    with tempfile.TemporaryDirectory(prefix='jam-session-a-') as root_a, \
            tempfile.TemporaryDirectory(prefix='jam-session-b-') as root_b:
        owner = Term(root_a, 'owner')
        guest = None
        try:
            owner.wait('Type code')
            owner.command('/collab host --local')
            owner.wait('hosting', 30)
            log = Path(root_a) / 'tompouce/local-director/director.log'
            deadline = time.monotonic() + 10
            port = None
            while time.monotonic() < deadline and not port:
                if log.exists():
                    match = re.search(r'listening on ws://\*:(\d+)',
                                      log.read_text(errors='replace'))
                    if match:
                        port = int(match.group(1))
                if not port:
                    time.sleep(0.05)
            assert port, 'director port missing'

            owner.command('/collab invite editor --code')
            text = owner.wait('Code ', 15)
            match = re.search(r'Code\s+(\S+)\s+Passphrase\s+(\S+)', text)
            assert match, text
            code, passphrase = match.group(1), match.group(2)
            owner.send(b'\x1b', 0.4)

            guest = Term(root_b, 'guest')
            guest.wait('Type code')
            guest.command(f'/collab join-code 127.0.0.1:{port} {code}')
            guest.wait('passphrase for', 10)
            guest.send(passphrase.encode() + b'\r', 0.4)
            guest.wait('joined via short code', 30)

            owner.send(F7)
            owner.wait('occupants', 10)
            guest.send(F7)
            guest.wait('occupants', 10)
            owner.drain(0.5)
            assert roster_count(owner.text()) == 2, owner.text()

            # Shared eval from the owner's slot reaches the guest.
            owner.replace_editor('$: note("c4").s("saw").gain(0)')
            owner.send(F5)
            owner.wait('eval sent to room', 15)
            guest.wait('collab: eval #1', 20)

            # Guest-authored slot: eval plus live typing sync in the editor.
            guest.command('/collab slot new guest')
            guest.wait('JAM:1', 15)
            guest.replace_editor('$: note("e4").s("saw").gain(0)')
            guest.send(F5)
            guest.wait('eval sent to room', 15)
            owner.drain(1.0)

            guest.replace_editor('// guest typing marker one')
            guest.drain(0.5)
            owner.send(CTRL_N)
            owner.wait('guest typing marker one', 15)
            guest.send(b'\x1b[F')
            guest.send(b' two', 0.3)
            owner.wait('guest typing marker one two', 15)

            # 0.625 cps is 150 BPM in the Strudel display convention.
            owner.command('/collab tempo 0.625')
            owner.wait('tempo 0.625 requested', 10)
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                guest.drain(0.2)
                owner.drain(0.2)
                if 'BPM:150' in guest.text() and 'BPM:150' in owner.text():
                    break
            else:
                raise AssertionError('tempo not applied: ' +
                                     owner.text()[:1200] + '\n' +
                                     guest.text()[:1200])

            guest.command('/collab reconnect')
            guest.wait('rejoined', 30)
            assert 'JAM:1' in guest.text(), guest.text()[-2000:]

            guest.command('/collab leave')
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline:
                owner.drain(0.2)
                if roster_count(owner.text()) == 1:
                    break
            else:
                raise AssertionError('roster did not drop the guest: ' +
                                     owner.text()[-2000:])

            guest.close()
            guest = None
            owner.close()
            probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            probe.settimeout(0.5)
            try:
                alive = probe.connect_ex(('127.0.0.1', port)) == 0
            finally:
                probe.close()
            assert not alive, 'managed director survived owner exit'
            print('jam session tui ok')
        finally:
            if guest:
                guest.close()
            owner.close()


if __name__ == '__main__':
    main()
