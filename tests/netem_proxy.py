#!/usr/bin/env python3
"""Userspace network-impairment proxy for Jam-mode latency testing.

docs/multiplayer.md §17.3 approach A: an asyncio TCP proxy between each
client and the director, configurable per direction. It is a plain byte
stream (no WebSocket parsing), so control frames and binary doc frames
pass through unmodified apart from timing. Portable; needs no privileges.

Each direction delays every chunk by max(0, gauss(delay, jitter)) plus,
with probability `loss`, an extra `loss_delay` (loss is emulated as added
delay, since TCP retransmits). Chunks keep FIFO order: a chunk never
leaves before its predecessor, so jitter cannot reorder the stream.
`stall_every`/`stall_for` holds a direction still on a fixed cadence for
the §17.3 burst-loss row.

§17.3 rows map to flags (delays in ms, jitter normal, stalls in s/ms):

- LAN:         --up-delay 0.25 --down-delay 0.25 --up-jitter 0.2 --down-jitter 0.2
- Broadband:   --up-delay 20 --down-delay 20 --up-jitter 5 --down-jitter 5
- Long:        --up-delay 75 --down-delay 75 --up-jitter 15 --down-jitter 15
- Asymmetric:  --up-delay 30 --down-delay 60 --up-jitter 5 --down-jitter 5
- Burst loss:  broadband flags plus --stall-every 20 --stall-for 500

Usage:
  tests/netem_proxy.py --target 127.0.0.1:7420 [--listen 127.0.0.1:0]
      [--up-delay MS] [--down-delay MS] [--up-jitter MS] [--down-jitter MS]
      [--up-loss P] [--down-loss P] [--loss-delay MS]
      [--up-stall-every S] [--up-stall-for MS]
      [--down-stall-every S] [--down-stall-for MS]
      [--seed N] [--ready-file PATH] [--verbose]

The harness reads the actual listen address ("HOST:PORT") from --ready-file
once the socket is bound; without it the address goes to stderr and the
proxy runs until killed.
"""
import argparse
import asyncio
import random
import socket
import sys


class Direction:
    """One direction's impairment settings (all times converted to s)."""

    def __init__(self, args, prefix):
        self.delay = getattr(args, prefix + "_delay") / 1000.0
        self.jitter = getattr(args, prefix + "_jitter") / 1000.0
        self.loss = getattr(args, prefix + "_loss")
        self.loss_delay = args.loss_delay / 1000.0
        self.stall_every = getattr(args, prefix + "_stall_every")
        self.stall_for = getattr(args, prefix + "_stall_for") / 1000.0
        for name in ("delay", "jitter", "loss_delay", "stall_for"):
            if getattr(self, name) < 0:
                raise ValueError(name + " must be >= 0")
        if not 0.0 <= self.loss <= 1.0:
            raise ValueError("loss must be in [0, 1]")
        if self.stall_every < 0:
            raise ValueError("stall_every must be >= 0")


def nodelay(sock):
    """Disable Nagle: artificial batching would pollute delay measurements."""
    try:
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    except OSError:
        pass


async def forward(queue, writer, direction):
    """Drain timestamped chunks in FIFO order (loop.time domain)."""
    loop = asyncio.get_running_loop()
    prev_due = 0.0
    next_stall = None
    if direction.stall_every > 0 and direction.stall_for > 0:
        next_stall = loop.time() + direction.stall_every
    while True:
        due, chunk = await queue.get()
        if chunk is None:
            return
        now = loop.time()
        if next_stall is not None and now >= next_stall:
            await asyncio.sleep(direction.stall_for)
            now = loop.time()
            next_stall = now + direction.stall_every
        target = due if due > prev_due else prev_due
        if target > now:
            await asyncio.sleep(target - now)
        prev_due = target
        writer.write(chunk)
        await writer.drain()


async def pump(reader, writer, direction, rng):
    """Read chunks, stamp each with its due time, queue it in order."""
    loop = asyncio.get_running_loop()
    queue = asyncio.Queue()
    sender = asyncio.ensure_future(forward(queue, writer, direction))
    try:
        while True:
            chunk = await reader.read(16384)
            if not chunk:
                break
            delay = rng.gauss(direction.delay, direction.jitter)
            if delay < 0.0:
                delay = 0.0
            if rng.random() < direction.loss:
                delay += direction.loss_delay
            await queue.put((loop.time() + delay, chunk))
    finally:
        await queue.put((0.0, None))
        await sender


async def handle(client_reader, client_writer, target, up, down, seed,
                 verbose):
    peer = client_writer.get_extra_info("peername", "?")
    if verbose:
        print("proxy: connection from %s" % (peer,), flush=True)
    nodelay(client_writer.get_extra_info("socket"))
    try:
        server_reader, server_writer = await asyncio.open_connection(
            target[0], target[1])
    except OSError as exc:
        if verbose:
            print("proxy: target unreachable: %s" % exc, flush=True)
        client_writer.close()
        return
    nodelay(server_writer.get_extra_info("socket"))
    todo = [
        pump(client_reader, server_writer, up, random.Random(seed)),
        pump(server_reader, client_writer, down, random.Random(seed + 1)),
    ]
    done, pending = await asyncio.wait(
        [asyncio.ensure_future(c) for c in todo],
        return_when=asyncio.FIRST_COMPLETED)
    for task in pending:
        task.cancel()
    # Retrieve every task so teardown never logs "exception was never
    # retrieved": resets on dropped connections are routine here.
    for task in list(done) + list(pending):
        try:
            await task
        except (asyncio.CancelledError, ConnectionResetError,
                BrokenPipeError):
            pass
        except Exception as exc:
            if verbose:
                print("proxy: pump error: %s" % exc, flush=True)
    server_writer.close()
    client_writer.close()
    if verbose:
        print("proxy: closed %s" % (peer,), flush=True)


def parse_hostport(text, what):
    if ":" not in text:
        raise ValueError("--%s needs HOST:PORT" % what)
    host, _, port = text.rpartition(":")
    return host or "127.0.0.1", int(port)


def build_parser():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--listen", default="127.0.0.1:0")
    parser.add_argument("--target", required=True)
    for prefix in ("up", "down"):
        parser.add_argument("--%s-delay" % prefix, type=float, default=0.0,
                            metavar="MS")
        parser.add_argument("--%s-jitter" % prefix, type=float, default=0.0,
                            metavar="MS")
        parser.add_argument("--%s-loss" % prefix, type=float, default=0.0,
                            metavar="P")
        parser.add_argument("--%s-stall-every" % prefix, type=float,
                            default=0.0, metavar="S")
        parser.add_argument("--%s-stall-for" % prefix, type=float,
                            default=0.0, metavar="MS")
    parser.add_argument("--loss-delay", type=float, default=200.0,
                        metavar="MS")
    parser.add_argument("--seed", type=int, default=None)
    parser.add_argument("--ready-file", default=None)
    parser.add_argument("--verbose", action="store_true")
    return parser


async def serve(args):
    listen = parse_hostport(args.listen, "listen")
    target = parse_hostport(args.target, "target")
    up = Direction(args, "up")
    down = Direction(args, "down")
    seed = args.seed
    if seed is None:
        seed = random.Random().randrange(1 << 30)

    async def on_connect(reader, writer):
        await handle(reader, writer, target, up, down, seed, args.verbose)

    server = await asyncio.start_server(on_connect, listen[0], listen[1])
    bound = server.sockets[0].getsockname()
    line = "%s:%d" % (bound[0], bound[1])
    if args.ready_file:
        with open(args.ready_file, "w") as ready:
            ready.write(line + "\n")
    else:
        print("proxy: listening on %s -> %s:%d" % (
            line, target[0], target[1]), flush=True)
    async with server:
        await server.serve_forever()


def main(argv=None):
    args = build_parser().parse_args(argv)
    try:
        asyncio.run(serve(args))
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
