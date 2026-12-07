"""Two-PTY check for /collab invite --code and /collab join-code.

The owner starts a managed local director, mints a short code, and a
second TUI redeems it with the passphrase prompt. All state is isolated;
the director child is owned by the owner TUI and stopped on exit.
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


class Term:
    def __init__(self, root):
        self.root = root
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

    def wait(self, needle, timeout=15):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            self.drain(0.05)
            text = self.text()
            if needle in text:
                return text
            if self.proc.poll() is not None:
                raise AssertionError(
                    f'exited waiting for {needle!r}: {text!r}')
        raise AssertionError(f'missing {needle!r}: {self.text()!r}')

    def send(self, data):
        os.write(self.master, data)

    def close(self):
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


def main():
    if not Path(BINARY).is_file():
        print('join-code TUI skipped: binary missing')
        return
    with tempfile.TemporaryDirectory(prefix='join-code-a-') as root_a, \
            tempfile.TemporaryDirectory(prefix='join-code-b-') as root_b:
        owner = Term(root_a)
        guest = None
        try:
            owner.wait('Type code')
            owner.send(b'\x1bOQ/collab host --local\r')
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
            owner.send(b'\x1bOQ/collab invite editor --code\r')
            text = owner.wait('Code ', 15)
            match = re.search(r'Code\s+(\S+)\s+Passphrase\s+(\S+)', text)
            assert match, text
            code, passphrase = match.group(1), match.group(2)
            owner.send(b'\x1b')
            owner.drain(0.3)

            guest = Term(root_b)
            guest.wait('Type code')
            guest.send(f'\x1bOQ/collab join-code 127.0.0.1:{port} {code}\r'
                       .encode())
            guest.wait('passphrase>', 10)
            guest.send((passphrase + '\r').encode())
            guest.wait('joined via short code', 20)
            deadline = time.monotonic() + 20
            seen = False
            while time.monotonic() < deadline:
                if log.exists() and 'member=2' in log.read_text(
                        errors='replace'):
                    seen = True
                    break
                owner.drain(0.05)
            assert seen, log.read_text(errors='replace')[-2000:]

            # MIDI from a guest-authored slot is remote for the owner: the
            # owner's UI asks for the exact target, and both answers stick.
            # The guest wrote that code itself, so it runs locally without
            # a prompt.
            guest.send(b'\x1bOQ/collab slot new guest\r')
            guest.wait('JAM:1', 10)
            guest.send(b"\x1b[200~$: note(60).midi().midiport('hw:1,0')"
                       b"\x1b[201~")
            guest.drain(0.2)
            guest.send(b'\x1b[15~')
            text = owner.wait('MIDI output hw:1,0', 20)
            assert 'Y allow for this room' in text, text
            owner.send(b'Y')
            owner.wait('allowed MIDI output', 10)
            guest.wait('collab: eval #1 live', 10)
            guest.drain(0.5)
            assert 'Allow for this room?' not in guest.text(), guest.text()

            guest.send(b'\x1bOQ/collab slot new guest2\r')
            guest.wait('JAM:2', 10)
            guest.send(b"\x1b[200~$: note(62).midi().midiport('hw:2,0')"
                       b"\x1b[201~")
            guest.drain(0.2)
            guest.send(b'\x1b[15~')
            owner.wait('MIDI output hw:2,0', 20)
            owner.send(b'n')
            owner.wait('denied MIDI output', 10)
            guest.wait('collab: eval #2 live', 10)
            guest.drain(0.5)
            assert 'Allow for this room?' not in guest.text(), guest.text()

            # T35: duplicate nicks stay distinguishable in the terminal
            # roster, which renders a key-derived fingerprint for each.
            owner.send(b'\x1bOQ/nick dup-nick\r')
            guest.send(b'\x1bOQ/nick dup-nick\r')
            owner.wait('nick dup-nick', 10)
            guest.wait('nick dup-nick', 10)
            owner.send(b'\x1b[18~')
            owner.wait('occupants', 10)
            deadline = time.monotonic() + 15
            fingerprints = []
            while time.monotonic() < deadline:
                owner.drain(0.05)
                found = set(re.findall(r'dup-nick\s+\[([a-z2-7]{8})\]',
                                       owner.text()))
                if len(found) >= 2:
                    fingerprints = sorted(found)
                    break
            assert len(fingerprints) == 2, owner.text()
            assert fingerprints[0] != fingerprints[1]
            guest.send(b'\x11')
            deadline = time.monotonic() + 8
            while guest.proc.poll() is None and time.monotonic() < deadline:
                guest.drain(0.05)
            assert guest.proc.poll() == 0, guest.proc.poll()
            guest.close()
            guest = None
            owner.send(b'\x11')
            deadline = time.monotonic() + 8
            while owner.proc.poll() is None and time.monotonic() < deadline:
                owner.drain(0.05)
            assert owner.proc.poll() == 0, owner.proc.poll()
            probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            probe.settimeout(0.5)
            try:
                alive = probe.connect_ex(('127.0.0.1', port)) == 0
            finally:
                probe.close()
            assert not alive, 'managed director survived owner exit'
            print('join-code tui ok')
        finally:
            if guest:
                guest.close()
            owner.close()


if __name__ == '__main__':
    main()
