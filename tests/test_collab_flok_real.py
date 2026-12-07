"""Acceptance against a real flok-server and a browser-side peer.

Set TOMPOUCE_FLOK_SERVER to the flok-server executable (or have it on
PATH). The test starts the server, starts tests/flok_browser_peer.mjs to
act as a Flok browser, then runs test_collab_flok against the same
session. It skips (exit 77) when flok-server or the ws test dependency is
not installed.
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
NODE = os.environ.get('TOMPOUCE_NODE', 'node')
SERVER = os.environ.get('TOMPOUCE_FLOK_SERVER') or shutil.which('flok-server')
PEER = ROOT / 'tests' / 'flok_browser_peer.mjs'
BINARY = Path(os.environ.get(
    'TOMPOUCE_FLOK_BINARY', ROOT / 'build' / 'tests' / 'test_collab_flok'))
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
        print(f'collab flok real skipped: {BINARY} missing')
        return 0
    if not SERVER or not Path(SERVER).is_file():
        print('collab flok real skipped: flok-server missing '
              '(set TOMPOUCE_FLOK_SERVER)')
        return 77
    if not WS.is_dir():
        print('collab flok real skipped: js/node_modules/ws missing')
        return 77
    with tempfile.TemporaryDirectory(prefix='flok-real-') as root:
        ready = Path(root) / 'ready'
        result = Path(root) / 'result'
        port = free_port()
        server = subprocess.Popen(
            [SERVER,'--host','127.0.0.1','--port',str(port)],
            cwd=ROOT,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
        peer = None
        try:
            if not wait_port(port):
                output = server.communicate(timeout=5)[0]
                raise AssertionError(f'flok-server did not start: {output}')
            peer = subprocess.Popen(
                [NODE,str(PEER),f'ws://127.0.0.1:{port}',str(ready),
                 str(result)],
                cwd=ROOT,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,
                text=True)
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline and not ready.exists():
                if peer.poll() is not None:
                    break
                time.sleep(0.05)
            if not ready.exists():
                output = peer.communicate(timeout=5)[0]
                raise AssertionError(f'flok browser peer not ready: {output}')
            env = dict(os.environ,
                       TOMPOUCE_FLOK_URL=f'ws://127.0.0.1:{port}')
            client = subprocess.run([str(BINARY)],env=env,
                                    capture_output=True,text=True,
                                    timeout=40,cwd=ROOT)
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline and not result.exists():
                if peer.poll() is not None:
                    break
                time.sleep(0.05)
            if not result.exists():
                output = peer.communicate(timeout=5)[0]
                raise AssertionError(
                    f'flok browser peer result missing: {output}\n'
                    f'client: {client.stdout}\n{client.stderr}')
            peer_result = result.read_text().strip()
            if client.returncode != 0 or peer_result != 'ok':
                output = peer.communicate(timeout=5)[0]
                raise AssertionError(
                    f'flok real acceptance failed: client={client.returncode} '
                    f'peer={peer_result}\n{client.stdout}\n{client.stderr}\n'
                    f'{output}')
            assert 'collab flok acceptance ok' in client.stdout, client.stdout
            print('collab flok real acceptance ok')
            return 0
        finally:
            if peer and peer.poll() is None:
                peer.terminate()
                try: peer.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    peer.kill()
                    peer.wait()
            if server.poll() is None:
                server.terminate()
                try: server.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait()


if __name__ == '__main__':
    try:
        sys.exit(main())
    except Exception as error:
        print(error,file=sys.stderr)
        sys.exit(1)
