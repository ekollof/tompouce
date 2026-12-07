#!/usr/bin/env python3
"""Verify a Jam front door behind a TLS proxy (relayd reference).

Checks the deployed contract in docs/hosting.md section 8: TLS 1.2/1.3,
HSTS, exactly one CSP with the jam directives, the front door, the
aggregate health/metrics endpoints, the WebSocket upgrade, and optionally
the per-prefix /v1/pow quota.

Examples:
    # Read-only check of a public/staging host.
    scripts/relayd-staging-check.py --url https://bakery.example

    # Staging quota pass (empties one /24 bucket for about a minute).
    scripts/relayd-staging-check.py --url https://staging.example --quota

    # Local director directly, with a synthetic trusted-proxy address.
    scripts/relayd-staging-check.py --url http://127.0.0.1:7420 \
        --allow-http --skip-front --no-ws --quota \
        --client-ip 203.0.113.7

The script never creates a room and never sends a fragment. It exits
non-zero on the first contract violation it records.
"""
from __future__ import annotations

import argparse
import base64
import http.client
import json
import os
import re
import socket
import ssl
import sys
import time
from urllib.parse import urlsplit

ROOM_RE = re.compile(r"^[a-z2-7]{26}$")
ROOM_ID_BYTES = re.compile(rb"(?<![a-z2-7])[a-z2-7]{26}(?![a-z2-7])")
CSP = "content-security-policy"


class Checks:
    def __init__(self) -> None:
        self.failures: list[str] = []

    def ok(self, message: str) -> None:
        print(f"ok   {message}")

    def fail(self, message: str) -> None:
        print(f"FAIL {message}")
        self.failures.append(message)

    def require(self, condition: bool, message: str) -> bool:
        if condition:
            self.ok(message)
        else:
            self.fail(message)
        return condition

    def warn(self, message: str) -> None:
        print(f"warn {message}")


def header_values(headers, name: str) -> list[str]:
    lower = name.lower()
    return [value for key, value in headers if key.lower() == lower]


def parse_csp(value: str) -> dict[str, list[str]]:
    directives: dict[str, list[str]] = {}
    for part in value.split(";"):
        bits = part.strip().split()
        if not bits:
            continue
        directives.setdefault(bits[0].lower(), []).extend(bits[1:])
    return directives


def has_directive(csp: dict[str, list[str]], directive: str, token: str) -> bool:
    return token in csp.get(directive, [])


def check_csp(checks: Checks, label: str, headers, kind: str) -> None:
    values = header_values(headers, CSP)
    if not checks.require(len(values) == 1,
            f"{label}: exactly one CSP header (got {len(values)})"):
        return
    csp = parse_csp(values[0])
    if kind in ("jam", "front"):
        checks.require(has_directive(csp, "default-src", "'none'"),
            f"{label}: default-src 'none'")
        checks.require(has_directive(csp, "frame-ancestors", "'none'"),
            f"{label}: frame-ancestors 'none'")
        checks.require("'unsafe-inline'" not in csp.get("script-src", []),
            f"{label}: script-src has no 'unsafe-inline'")
    if kind == "jam":
        checks.require(has_directive(csp, "script-src", "'self'"),
            f"{label}: script-src 'self'")
        checks.require(has_directive(csp, "connect-src", "'self'"),
            f"{label}: connect-src 'self'")
        checks.require(has_directive(csp, "base-uri", "'none'"),
            f"{label}: base-uri 'none'")
        checks.require(has_directive(csp, "form-action", "'none'"),
            f"{label}: form-action 'none'")


def check_security_headers(checks: Checks, label: str, headers,
        permissions: bool = True) -> None:
    checks.require(header_values(headers, "referrer-policy") == ["no-referrer"],
        f"{label}: referrer-policy no-referrer")
    checks.require("nosniff" in
        [value.lower() for value in header_values(
            headers, "x-content-type-options")],
        f"{label}: x-content-type-options nosniff")
    if not permissions:
        return
    policy = " ".join(header_values(headers, "permissions-policy"))
    checks.require("camera=()" in policy and "microphone=()" in policy,
        f"{label}: permissions-policy denies camera/microphone")


def check_hsts(checks: Checks, label: str, headers) -> None:
    values = header_values(headers, "strict-transport-security")
    if not checks.require(len(values) == 1,
            f"{label}: exactly one HSTS header (got {len(values)})"):
        return
    match = re.search(r"max-age\s*=\s*(\d+)", values[0], re.IGNORECASE)
    max_age = int(match.group(1)) if match else 0
    checks.require(max_age >= 15_552_000,
        f"{label}: HSTS max-age is at least 180 days ({max_age})")


def endpoint(url: str) -> tuple[str, str, int]:
    parsed = urlsplit(url)
    if parsed.scheme not in ("http", "https"):
        raise SystemExit("url must be http:// or https://")
    if parsed.path not in ("", "/"):
        raise SystemExit("url must not include a path")
    host = parsed.hostname
    if not host:
        raise SystemExit("url has no host")
    port = parsed.port or (443 if parsed.scheme == "https" else 80)
    return parsed.scheme, host, port


def tls_context(args: argparse.Namespace):
    try:
        context = ssl.create_default_context(cafile=args.ca)
    except (OSError, ssl.SSLError) as error:
        raise SystemExit(f"TLS trust setup failed: {error}") from error
    if args.insecure:
        context.check_hostname = False
        context.verify_mode = ssl.CERT_NONE
    return context


def fetch(args: argparse.Namespace, scheme: str, host: str, port: int,
        path: str, headers=None):
    context = tls_context(args) if scheme == "https" else None
    if scheme == "https":
        connection = http.client.HTTPSConnection(host, port, context=context,
            timeout=args.timeout)
    else:
        connection = http.client.HTTPConnection(host, port, timeout=args.timeout)
    connection.request("GET", path, headers=headers or {})
    response = connection.getresponse()
    body = response.read()
    result = response.status, response.getheaders(), body
    connection.close()
    return result


def check_tls(checks: Checks, args: argparse.Namespace, host: str,
        port: int) -> None:
    offered = []

    def probe(version, label: str) -> bool:
        context = tls_context(args)
        context.minimum_version = version
        context.maximum_version = version
        try:
            with socket.create_connection((host, port),
                    timeout=args.timeout) as raw:
                with context.wrap_socket(raw, server_hostname=host) as tls:
                    seen = tls.version()
            checks.ok(f"TLS {label} handshake ({seen})")
            offered.append(label)
            return True
        except (OSError, ssl.SSLError) as error:
            checks.warn(f"TLS {label} handshake: {error}")
            return False

    probe(ssl.TLSVersion.TLSv1_3, "1.3")
    probe(ssl.TLSVersion.TLSv1_2, "1.2")
    checks.require(bool(offered), "TLS 1.2 or 1.3 is offered")


def check_websocket(checks: Checks, args: argparse.Namespace, scheme: str,
        host: str, port: int) -> None:
    if args.no_ws:
        print("skip WebSocket (--no-ws)")
        return
    context = tls_context(args) if scheme == "https" else None
    try:
        with socket.create_connection((host, port),
                timeout=args.timeout) as raw:
            if context:
                sock = context.wrap_socket(raw, server_hostname=host)
            else:
                sock = raw
            try:
                key = base64.b64encode(os.urandom(16)).decode("ascii")
                default_port = 443 if scheme == "https" else 80
                authority = host if port == default_port else f"{host}:{port}"
                origin = f"{scheme}://{authority}"
                request = (
                    "GET /v1 HTTP/1.1\r\n"
                    f"Host: {authority}\r\n"
                    "Connection: Upgrade\r\n"
                    "Upgrade: websocket\r\n"
                    f"Origin: {origin}\r\n"
                    "Sec-WebSocket-Version: 13\r\n"
                    f"Sec-WebSocket-Key: {key}\r\n\r\n"
                )
                sock.sendall(request.encode("ascii"))
                data = b""
                while b"\r\n\r\n" not in data and len(data) < 8192:
                    chunk = sock.recv(4096)
                    if not chunk:
                        break
                    data += chunk
            finally:
                if sock is not raw:
                    sock.close()
    except (OSError, ssl.SSLError) as error:
        checks.fail(f"WebSocket /v1 handshake: {error}")
        return
    status_line = data.split(b"\r\n", 1)[0].decode("ascii", "replace")
    checks.require(status_line.startswith("HTTP/1.1 101") or
        status_line.startswith("HTTP/1.0 101"),
        f"WebSocket /v1 upgrade ({status_line})")


def check_health(checks: Checks, args: argparse.Namespace, scheme: str,
        host: str, port: int) -> None:
    status, headers, body = fetch(args, scheme, host, port, "/healthz")
    if not checks.require(status == 200, f"/healthz status {status}"):
        return
    checks.require(header_values(headers, "access-control-allow-origin") == ["*"],
        "/healthz: access-control-allow-origin *")
    check_csp(checks, "/healthz", headers, "api")
    try:
        payload = json.loads(body)
    except ValueError as error:
        checks.fail(f"/healthz JSON: {error}")
        return
    checks.require(isinstance(payload, dict) and
        set(payload) == {"status", "rooms", "members", "connections"},
        "/healthz: aggregate count keys only")
    checks.require(payload.get("status") == "ok", "/healthz: status ok")
    checks.require(not ROOM_ID_BYTES.search(body),
        "/healthz: no room id in the body")


def check_metrics(checks: Checks, args: argparse.Namespace, scheme: str,
        host: str, port: int) -> None:
    status, headers, body = fetch(args, scheme, host, port, "/metrics")
    if not checks.require(status == 200, f"/metrics status {status}"):
        return
    checks.require(header_values(headers, "access-control-allow-origin") == ["*"],
        "/metrics: access-control-allow-origin *")
    checks.require(header_values(headers, "content-type") and
        header_values(headers, "content-type")[0].startswith("text/plain"),
        "/metrics: text/plain")
    check_csp(checks, "/metrics", headers, "api")
    checks.require(b"tompouce_uptime_seconds" in body and
        b"tompouce_rooms" in body and b"tompouce_connections" in body,
        "/metrics: expected gauges present")
    checks.require(not ROOM_ID_BYTES.search(body),
        "/metrics: no room id in the body")


def check_quota(checks: Checks, args: argparse.Namespace, scheme: str,
        host: str, port: int) -> None:
    if not args.quota:
        print("skip quota (pass --quota; use staging or a local director)")
        return
    headers = {}
    if args.client_ip:
        headers["X-ClientIP"] = args.client_ip
        headers["X-Forwarded-For"] = args.client_ip
        if scheme == "https":
            checks.warn("--client-ip over TLS relies on the proxy trusting it; "
                "staging should omit this flag")
    deadline = time.monotonic() + args.quota_wait
    status = 429
    while time.monotonic() < deadline:
        status, _, _ = fetch(args, scheme, host, port, "/v1/pow", headers)
        if status == 200:
            break
        if status != 429:
            checks.fail(f"/v1/pow quota probe status {status}")
            return
        time.sleep(2)
    if status != 200:
        checks.fail("quota: /v1/pow bucket did not refill within "
            f"{args.quota_wait}s")
        return
    allowed = 0
    limited = False
    for _ in range(31):
        status, _, _ = fetch(args, scheme, host, port, "/v1/pow", headers)
        if status == 429:
            limited = True
            break
        if status != 200:
            checks.fail(f"/v1/pow quota probe status {status}")
            return
        allowed += 1
    checks.require(limited, f"/v1/pow: 429 after {allowed} allowed requests")
    if limited:
        print("note /v1/pow bucket is now exhausted for this source prefix")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--url", default=os.environ.get("TOMPOUCE_STAGING_URL"),
        help="base URL (or TOMPOUCE_STAGING_URL)")
    parser.add_argument("--room", default="a" * 26,
        help="26-char base32 room id for page checks")
    parser.add_argument("--ca", help="CA file for a private staging certificate")
    parser.add_argument("--insecure", action="store_true",
        help="disable certificate verification (local tests only)")
    parser.add_argument("--allow-http", action="store_true",
        help="allow an http:// target and skip TLS/HSTS (local tests only)")
    parser.add_argument("--skip-front", action="store_true",
        help="skip the / front-door check (director-only tests)")
    parser.add_argument("--no-ws", action="store_true",
        help="skip the /v1 WebSocket upgrade check")
    parser.add_argument("--quota", action="store_true",
        help="exhaust one /v1/pow bucket and expect 429 (staging only)")
    parser.add_argument("--client-ip",
        help="send X-ClientIP/X-Forwarded-For (local --trust-proxy tests)")
    parser.add_argument("--timeout", type=float, default=15.0)
    parser.add_argument("--quota-wait", type=float, default=70.0,
        help="seconds to wait for a fresh /v1/pow bucket")
    args = parser.parse_args()
    if not args.url:
        parser.error("--url or TOMPOUCE_STAGING_URL is required")
    if not ROOM_RE.match(args.room):
        parser.error("--room must be 26 lowercase base32 characters")
    scheme, host, port = endpoint(args.url)
    if scheme == "http" and not args.allow_http:
        parser.error("http:// needs --allow-http (TLS is the deployed contract)")
    if args.insecure and scheme == "https":
        print("warn certificate verification is disabled")

    checks = Checks()
    print(f"checking {scheme}://{host}:{port}")
    if scheme == "https":
        check_tls(checks, args, host, port)

    if not args.skip_front:
        status, headers, _ = fetch(args, scheme, host, port, "/")
        if checks.require(status == 200, f"/ status {status}"):
            if scheme == "https":
                check_hsts(checks, "/", headers)
            check_csp(checks, "/", headers, "front")
            check_security_headers(checks, "/", headers, permissions=False)

    for path, label in ((f"/j/{args.room}", "join"), (f"/o/{args.room}", "owner")):
        status, headers, _ = fetch(args, scheme, host, port, path)
        if not checks.require(status == 200, f"{path} status {status}"):
            continue
        check_csp(checks, path, headers, "jam")
        check_security_headers(checks, path, headers)
        checks.require(header_values(headers, "cache-control") == ["no-store"],
            f"{path}: cache-control no-store")

    status, _, _ = fetch(args, scheme, host, port, "/j/x")
    checks.require(status == 404, f"/j/x remains 404 (got {status})")

    check_health(checks, args, scheme, host, port)
    check_metrics(checks, args, scheme, host, port)
    check_websocket(checks, args, scheme, host, port)
    check_quota(checks, args, scheme, host, port)

    if checks.failures:
        print(f"\n{len(checks.failures)} check(s) failed")
        return 1
    print("\nrelayd staging check: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
