"""PTY acceptance for the Flok TUI entry point.

Starts a real flok-server and the browser-side peer, then drives the
Tompouce TUI through /collab flok. The peer seeds a strudel doc, a doc with
a local: import and an eval; the TUI must warn, connect, stage the remote
profile (the local: import must be denied), and report the eval. Skips when
flok-server or ws is unavailable.
"""
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import test_join_code_tui as tui  # noqa: E402

NODE = os.environ.get('TOMPOUCE_NODE', 'node')
SERVER = os.environ.get('TOMPOUCE_FLOK_SERVER') or shutil.which('flok-server')
PEER = ROOT / 'tests' / 'flok_browser_peer.mjs'
BINARY = Path(os.environ.get('TOMPOUCE_TEST_BINARY',
                             ROOT / 'build' / 'tompouce'))
WS = ROOT / 'js' / 'node_modules' / 'ws'


def free_port():
    with socket.socket(socket.AF_INET,socket.SOCK_STREAM) as sock:
        sock.bind(('127.0.0.1',0))
        return sock.getsockname()[1]


def wait_port(port,timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with socket.create_connection(('127.0.0.1',port),0.2):
                return True
        except OSError:
            time.sleep(0.05)
    return False


def main():
    if not BINARY.is_file():
        print(f'collab flok tui skipped: {BINARY} missing')
        return 0
    if not SERVER or not Path(SERVER).is_file():
        print('collab flok tui skipped: flok-server missing '
              '(set TOMPOUCE_FLOK_SERVER)')
        return 77
    if not WS.is_dir():
        print('collab flok tui skipped: js/node_modules/ws missing')
        return 77
    with tempfile.TemporaryDirectory(prefix='flok-tui-') as root:
        port = free_port()
        ready = Path(root) / 'ready'
        result = Path(root) / 'result'
        remove = Path(root) / 'remove-docs'
        server = subprocess.Popen(
            [SERVER,'--host','127.0.0.1','--port',str(port)],
            cwd=ROOT,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
        peer = None
        term = None
        try:
            if not wait_port(port):
                output = server.communicate(timeout=5)[0]
                raise AssertionError(f'flok-server did not start: {output}')
            env = dict(os.environ,FLOK_PEER_LOCAL_IMPORT='1',
                       FLOK_PEER_EVAL_DELAY_MS='8000',
                       FLOK_PEER_REMOVE_FILE=str(remove))
            peer = subprocess.Popen(
                [NODE,str(PEER),f'ws://127.0.0.1:{port}',str(ready),
                 str(result)],
                cwd=ROOT,env=env,stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,text=True)
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline and not ready.exists():
                if peer.poll() is not None:
                    break
                time.sleep(0.05)
            if not ready.exists():
                output = peer.communicate(timeout=5)[0]
                raise AssertionError(f'flok peer not ready: {output}')
            tui.BINARY = str(BINARY.resolve())
            term = tui.Term(root)
            term.wait('Type code')
            term.send(b'\x1bOQ/collab flok ws://127.0.0.1:'
                      + str(port).encode()
                      + b' flok-bridge-test\r')
            term.wait('public to anyone', 10)
            term.send(b'Y')
            term.wait('Flok: applied 2 doc(s)', 20)
            term.wait('Flok: remote profile denied local module', 10)
            term.wait('Flok: eval received for slot 1', 10)
            remove.touch()
            term.wait('Flok: applied 0 doc(s)', 10)
            server.terminate()
            server.wait(timeout=5)
            term.wait('Flok: local editor restored', 10)
            term.send(b'\x11')
            deadline = time.monotonic() + 8
            while term.proc.poll() is None and time.monotonic() < deadline:
                term.drain(0.05)
            assert term.proc.poll() == 0, term.proc.poll()
            print('collab flok tui ok')
            return 0
        finally:
            if term:
                term.close()
            if peer and peer.poll() is None:
                peer.terminate()
                try: peer.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    peer.kill(); peer.wait()
            if server.poll() is None:
                server.terminate()
                try: server.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    server.kill(); server.wait()


if __name__ == '__main__':
    try:
        sys.exit(main())
    except Exception as error:
        print(error,file=sys.stderr)
        sys.exit(1)
