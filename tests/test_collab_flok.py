"""Local Flok bridge acceptance.

Starts the minimal Flok-compatible server in tests/flok_test_server.mjs and
runs test_collab_flok against it. The server seeds one strudel doc and one
eval, then requires the C client to edit the doc and publish an eval back.
"""
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NODE = os.environ.get('TOMPOUCE_NODE', 'node')
SERVER = ROOT / 'tests' / 'flok_test_server.mjs'
BINARY = Path(os.environ.get(
    'TOMPOUCE_FLOK_BINARY', ROOT / 'build' / 'tests' / 'test_collab_flok'))
WS = ROOT / 'js' / 'node_modules' / 'ws'


def main():
    if not BINARY.is_file():
        print(f'collab flok skipped: {BINARY} missing')
        return 0
    if not WS.is_dir():
        print('collab flok skipped: js/node_modules/ws missing '
              '(run npm ci --ignore-scripts under js/)')
        return 0
    with tempfile.TemporaryDirectory(prefix='flok-bridge-') as root:
        port_file = Path(root) / 'port'
        result_file = Path(root) / 'result'
        server = subprocess.Popen(
            [NODE, str(SERVER), str(port_file), str(result_file)],
            cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            text=True)
        try:
            deadline = time.monotonic() + 10
            while time.monotonic() < deadline and not port_file.exists():
                if server.poll() is not None:
                    break
                time.sleep(0.05)
            if not port_file.exists():
                output = server.communicate(timeout=5)[0]
                raise AssertionError(f'flok test server did not start: {output}')
            port = int(port_file.read_text().strip())
            env = dict(os.environ,
                       TOMPOUCE_FLOK_URL=f'ws://127.0.0.1:{port}')
            client = subprocess.run([str(BINARY)], env=env,
                                    capture_output=True, text=True,
                                    timeout=30, cwd=ROOT)
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline and not result_file.exists():
                if server.poll() is not None:
                    break
                time.sleep(0.05)
            if not result_file.exists():
                output = server.communicate(timeout=5)[0]
                raise AssertionError(
                    f'flok server result missing: {output}\n'
                    f'client: {client.stdout}\n{client.stderr}')
            result = result_file.read_text().strip()
            if client.returncode != 0 or result != 'ok':
                output = server.communicate(timeout=5)[0]
                raise AssertionError(
                    f'flok acceptance failed: client={client.returncode} '
                    f'server={result}\n{client.stdout}\n{client.stderr}\n'
                    f'{output}')
            assert 'collab flok acceptance ok' in client.stdout, client.stdout
            print('collab flok acceptance ok')
            return 0
        finally:
            if server.poll() is None:
                server.terminate()
                try:
                    server.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait()


if __name__ == '__main__':
    try:
        sys.exit(main())
    except Exception as error:
        print(error, file=sys.stderr)
        sys.exit(1)
