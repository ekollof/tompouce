"""PTY check for the interactive LAN node/room picker.

A managed local director is renamed to a unique node, then discovered with
/collab scan. The picker selects that node, opens its room list and refuses
the private room without leaking an invite. Everything runs in temp roots.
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
DIRECTOR = str(Path(BINARY).parent / 'tompouce-director')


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
        env.pop('TOMPOUCE_NOCONFIRM', None)
        self.console_log = Path(root) / 'console.log'
        self.proc = subprocess.Popen([BINARY, '--console-log', str(self.console_log)],
                                     stdin=self.slave,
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

    def wait_scan_result(self, node):
        end = time.monotonic() + 30
        while time.monotonic() < end:
            self.drain(0.05)
            if self.console_log.exists() and re.search(
                    rf'lan \d+: {re.escape(node)} ',
                    self.console_log.read_text(errors='replace')):
                return
        raise AssertionError(f'no scan result for {node!r}')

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


def selected_row(text):
    for line in text.splitlines():
        stripped = line.lstrip(' │')
        if stripped.startswith('>'):
            return stripped
    return ''


def select_node(term, needle):
    for _ in range(64):
        if needle in selected_row(term.text()):
            return True
        term.send(b'\x1b[B')
        term.drain(0.1)
    return needle in selected_row(term.text())


def free_port():
    probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    probe.bind(('127.0.0.1', 0))
    port = probe.getsockname()[1]
    probe.close()
    return port


def wait_port(port, timeout=10):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        probe.settimeout(0.2)
        try:
            if probe.connect_ex(('127.0.0.1', port)) == 0:
                return
        finally:
            probe.close()
        time.sleep(0.05)
    raise AssertionError(f'director port {port} did not open')


def main():
    name = f'picker-{os.getpid()}'
    public_name = f'picker-pub-{os.getpid()}'
    public_port = free_port()
    if not Path(BINARY).is_file() or not Path(DIRECTOR).is_file():
        print('scan picker TUI skipped: binary missing')
        return
    with tempfile.TemporaryDirectory(prefix='scan-picker-') as root:
        public = subprocess.Popen([
            DIRECTOR, '--listen', f'0.0.0.0:{public_port}',
            '--insecure-lan', '--node-name', public_name,
            '--lobby', f'pub-{os.getpid()}=aaaaaaaaaaaaaaaaaaaaaaaaaa',
            '--state-dir', str(Path(root) / 'public-director')],
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL)
        term = Term(root)
        try:
            wait_port(public_port)
            term.wait('Type code')
            term.send(b'\x1bOQ/collab host --local\r')
            term.wait('hosting', 30)
            term.send(f'\x1bOQ/node servername {name}\r'.encode())
            term.wait(f'node name {name}', 10)
            lobby = f'http://127.0.0.1:{public_port}/j/' + 'a' * 26
            term.send(f'\x1bOQ/collab scan\r\x1bOQ/collab join {lobby}\r'.encode())
            term.wait('Join this room?', 10)
            term.wait_scan_result(name)
            term.drain(0.1)
            assert 'Join this room?' in term.text(), term.text()
            assert 'LAN nodes (Enter: rooms' not in term.text(), term.text()
            term.send(b'n')
            term.wait('LAN nodes', 30)
            found = False
            for _ in range(32):
                if name in selected_row(term.text()):
                    found = True
                    break
                term.send(b'\x1b[B')
                term.drain(0.1)
            assert found, (name, selected_row(term.text()), term.text())
            term.send(b'\r')
            term.wait('rooms at', 30)
            assert 'private' in term.text(), term.text()
            term.send(b'\r')
            term.wait('private room', 10)
            term.send(b'\x1b')
            term.drain(0.3)

            term.send(b'\x1bOQ/collab scan\r')
            term.wait('LAN nodes', 30)
            assert select_node(term, public_name), term.text()
            term.send(b'\r')
            term.wait('rooms at', 30)
            assert 'public' in term.text(), term.text()
            term.send(b'\r')
            term.wait('Join this room?', 10)
            term.send(b'n')
            term.wait('Jam join cancelled', 10)
            term.send(b'\x11')
            deadline = time.monotonic() + 8
            while term.proc.poll() is None and time.monotonic() < deadline:
                term.drain(0.05)
            assert term.proc.poll() == 0, term.proc.poll()

            log = Path(root) / 'tompouce/local-director/director.log'
            match = re.search(r'listening on ws://\*:(\d+)',
                              log.read_text(errors='replace'))
            assert match, log.read_text(errors='replace')[-2000:]
            probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            probe.settimeout(0.5)
            try:
                alive = probe.connect_ex(('127.0.0.1',
                                          int(match.group(1)))) == 0
            finally:
                probe.close()
            assert not alive, 'managed director survived owner exit'
            print('scan picker tui ok')
        finally:
            term.close()
            if public.poll() is None:
                public.terminate()
            public.wait(timeout=5)


if __name__ == '__main__':
    main()
