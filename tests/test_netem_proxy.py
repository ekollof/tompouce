#!/usr/bin/env python3
"""Self-test for tests/netem_proxy.py (docs/multiplayer.md §17.3 approach A).

Spins up a loopback echo server, puts the proxy in front of it as a
subprocess (the way the C harness will use it), and checks byte identity
plus the delay/jitter/loss/stall behavior per direction. Stdlib only.
"""
import os
import socket
import statistics
import subprocess
import sys
import tempfile
import threading
import time
import unittest

PROXY = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                     "netem_proxy.py")


def run_echo_server(port_file, stop):
    import asyncio

    async def echo(reader, writer):
        try:
            while True:
                data = await reader.read(16384)
                if not data:
                    break
                writer.write(data)
                await writer.drain()
        finally:
            writer.close()

    async def main():
        server = await asyncio.start_server(echo, "127.0.0.1", 0)
        port = server.sockets[0].getsockname()[1]
        with open(port_file, "w") as handle:
            handle.write(str(port))
        async with server:
            while not stop.is_set():
                await asyncio.sleep(0.05)

    asyncio.run(main())


def wait_file(path, timeout=10.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if os.path.exists(path):
            with open(path) as handle:
                text = handle.read().strip()
            if text:
                return text
        time.sleep(0.02)
    raise AssertionError("timed out waiting for " + path)


class ProxyCase(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="opencode-netem-")
        cls.port_file = os.path.join(cls.tmp.name, "echo.port")
        cls.stop = threading.Event()
        cls.thread = threading.Thread(target=run_echo_server,
                                      args=(cls.port_file, cls.stop),
                                      daemon=True)
        cls.thread.start()
        cls.echo_port = int(wait_file(cls.port_file))

    @classmethod
    def tearDownClass(cls):
        cls.stop.set()
        cls.thread.join(timeout=10)
        cls.tmp.cleanup()

    _proxy_serial = 0

    def stop_proxy(self, proc):
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=10)

    def start_proxy(self, *flags):
        ProxyCase._proxy_serial += 1
        ready = os.path.join(self.tmp.name,
                             "proxy-%d.ready" % ProxyCase._proxy_serial)
        proc = subprocess.Popen(
            [sys.executable, PROXY,
             "--listen", "127.0.0.1:0",
             "--target", "127.0.0.1:%d" % self.echo_port,
             "--ready-file", ready, "--seed", "1234"] + list(flags),
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(self.stop_proxy, proc)
        try:
            hostport = wait_file(ready)
        except AssertionError:
            proc.terminate()
            raise
        host, _, port = hostport.rpartition(":")
        sock = socket.create_connection((host, int(port)), timeout=10)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        sock.settimeout(10)
        self.addCleanup(sock.close)
        return sock

    def rtt_ms(self, sock, size=16):
        payload = os.urandom(size)
        start = time.perf_counter()
        sock.sendall(payload)
        got = b""
        while len(got) < size:
            chunk = sock.recv(size - len(got))
            if not chunk:
                raise AssertionError("echo connection dropped")
            got += chunk
        self.assertEqual(got, payload)
        return (time.perf_counter() - start) * 1000.0

    def test_passthrough_identity(self):
        """Zero impairment: a 64 KiB blob round-trips byte-identical."""
        import random
        sock = self.start_proxy()
        blob = random.Random(99).randbytes(65536)
        sock.sendall(blob)
        got = b""
        while len(got) < len(blob):
            chunk = sock.recv(len(blob) - len(got))
            if not chunk:
                raise AssertionError("echo connection dropped")
            got += chunk
        self.assertEqual(got, blob)

    def test_delay_applies(self):
        """20 ms per direction lands on the round trip."""
        sock = self.start_proxy("--up-delay", "20", "--down-delay", "20")
        for _ in range(5):
            rtt = self.rtt_ms(sock)
            self.assertGreaterEqual(rtt, 30.0)
            self.assertLessEqual(rtt, 90.0)

    def test_direction_independence(self):
        """Delay on one direction only still lands, and only once."""
        sock = self.start_proxy("--up-delay", "50")
        for _ in range(3):
            rtt = self.rtt_ms(sock)
            self.assertGreaterEqual(rtt, 40.0)
            self.assertLessEqual(rtt, 120.0)
        sock.close()
        sock = self.start_proxy("--down-delay", "50")
        for _ in range(3):
            rtt = self.rtt_ms(sock)
            self.assertGreaterEqual(rtt, 40.0)
            self.assertLessEqual(rtt, 120.0)

    def test_jitter_distribution(self):
        """Normal jitter: mean near the base delay, spread clearly nonzero
        yet bounded (60 samples, ~20 ms legs, 5 ms jitter each)."""
        sock = self.start_proxy("--up-delay", "20", "--down-delay", "20",
                                "--up-jitter", "5", "--down-jitter", "5")
        samples = [self.rtt_ms(sock) for _ in range(60)]
        mean = statistics.fmean(samples)
        std = statistics.pstdev(samples)
        self.assertGreaterEqual(mean, 32.0)
        self.assertLessEqual(mean, 48.0)
        self.assertGreater(std, 1.5)
        self.assertLess(std, 14.0)

    def test_loss_as_delay(self):
        """Certain loss with a 150 ms surcharge lands on every round trip,
        both directions: ~300 ms total."""
        sock = self.start_proxy("--up-loss", "1", "--down-loss", "1",
                                "--loss-delay", "150")
        for _ in range(3):
            rtt = self.rtt_ms(sock)
            self.assertGreaterEqual(rtt, 240.0)
            self.assertLessEqual(rtt, 450.0)

    def test_stall(self):
        """A 300 ms down-direction stall every second shows up as periodic
        slow rounds with fast recovery between stalls."""
        sock = self.start_proxy("--down-stall-every", "1",
                                "--down-stall-for", "300")
        slow, fast = 0, 0
        deadline = time.monotonic() + 3.5
        while time.monotonic() < deadline:
            if self.rtt_ms(sock) > 200.0:
                slow += 1
            else:
                fast += 1
        self.assertGreaterEqual(slow, 1)
        self.assertGreaterEqual(fast, 1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
