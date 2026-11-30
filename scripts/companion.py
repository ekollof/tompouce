"""Loopback browser companion for an existing Tompouce MCP session."""
import argparse
import hmac
import json
import os
from pathlib import Path
import secrets
import socket
import stat
import subprocess
import shutil
import sys
import re
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import unquote
from sound_import import SoundStore, MAX_FILE


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mcp-port", type=int, default=18789)
    parser.add_argument("--port", type=int, default=0)
    parser.add_argument("--open", action="store_true", help="open a Chromium tab")
    parser.add_argument("--hydra", action="store_true", help="serve the bounded audio visualizer only")
    parser.add_argument("--parent-pid", type=int, help="exit if the launching engine exits")
    parser.add_argument("--room-assets", help="root for /assets/<room>/ files "
                        "(default: <XDG_CONFIG_HOME or ~/.config>/tompouce/room-assets)")
    parser.add_argument("--mcp-token-stdin", action="store_true", help="read the engine capability from a private stdin pipe")
    args = parser.parse_args()
    if not 1 <= args.mcp_port <= 65535 or not 0 <= args.port <= 65535:
        parser.error("invalid port")
    if args.parent_pid is not None and args.parent_pid < 1:
        parser.error("invalid parent pid")
    mcp_token = sys.stdin.readline(65) if args.mcp_token_stdin else os.environ.get("TOMPOUCE_MCP_TOKEN", "")
    if not re.fullmatch(r"[0-9a-f]{64}", mcp_token):
        parser.error("MCP requires TOMPOUCE_MCP_TOKEN (64 lowercase hex characters), or the engine's private token pipe")
    token = secrets.token_urlsafe(32)
    style_nonce = secrets.token_urlsafe(24)
    assets = Path(__file__).resolve().parent.parent / "web"
    config_home = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    room_assets = Path(args.room_assets or (Path(config_home) / "tompouce" / "room-assets")).resolve()
    # Unveil-style boundary: only these extensions may leave the room
    # directory, and never as executable/HTML content.
    asset_types = {".wav": "audio/wav", ".mp3": "audio/mpeg",
                   ".flac": "audio/flac", ".ogg": "audio/ogg",
                   ".png": "image/png", ".jpg": "image/jpeg",
                   ".jpeg": "image/jpeg", ".webp": "image/webp",
                   ".gif": "image/gif", ".json": "application/json"}
    room_re = re.compile(r"^[a-z2-7]{26}$")
    file_re = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$")
    asset_max = 8 * 1024 * 1024
    tools = {"music_get_status", "music_get_code", "music_get_console", "music_debug",
             "music_health", "music_play", "music_stop", "music_evaluate",
             "music_set_bpm", "music_set_code"}
    tools.update({"music_sounds", "music_reload_sounds"})
    if args.hydra:
        # The visualizer gets bounded read-only analysis and source access.
        tools = {"music_audio_scope", "music_audio_spectrum", "music_get_code"}

    def call_mcp(name, arguments):
        message = {"jsonrpc": "2.0", "id": 1, "auth": mcp_token, "method": "tools/call",
                   "params": {"name": name, "arguments": arguments}}
        with socket.create_connection(("127.0.0.1", args.mcp_port), timeout=5) as connection:
            connection.settimeout(10)
            connection.sendall((json.dumps(message) + "\n").encode())
            with connection.makefile("rb") as reply:
                raw = reply.readline(4 * 1024 * 1024 + 1)
        if not raw.endswith(b"\n") or len(raw) > 4 * 1024 * 1024:
            raise ValueError("invalid MCP response size")
        return json.loads(raw)

    class Handler(BaseHTTPRequestHandler):
        def setup(self):
            super().setup()
            self.connection.settimeout(10)

        def send(self, status, content, kind="application/json", name=""):
            self.send_response(status)
            self.send_header("Content-Type", kind)
            self.send_header("Content-Length", str(len(content)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            # Evaluated Hydra code runs only in the tokenless frame. The
            # parent shell must never gain eval; the companion editor does
            # not need it either.
            if name == "hydra-frame.html":
                policy = (f"default-src 'none'; script-src 'self' 'nonce-{style_nonce}' 'unsafe-eval'; "
                          f"style-src 'self' 'nonce-{style_nonce}'; img-src 'self' data: blob:; "
                          "media-src 'self' data: blob:; connect-src 'none'; font-src 'none'; "
                          "object-src 'none'; base-uri 'none'; frame-ancestors 'self'")
            elif name == "hydra.html":
                policy = (f"default-src 'self'; script-src 'self' 'nonce-{style_nonce}'; "
                          f"style-src 'self' 'nonce-{style_nonce}'; frame-ancestors 'none'; object-src 'none'")
            else:
                policy = (f"default-src 'self'; script-src 'self' 'nonce-{style_nonce}'; "
                          f"style-src 'self' 'nonce-{style_nonce}'; frame-ancestors 'none'; object-src 'none'")
            self.send_header("Content-Security-Policy", policy)
            self.send_header("Permissions-Policy",
                             "camera=(), microphone=(), geolocation=(), display-capture=()")
            self.end_headers()
            self.wfile.write(content)

        def host_ok(self):
            return self.headers.get("Host") == f"127.0.0.1:{self.server.server_port}"

        def room_asset(self, path):
            """Serve one file under /assets/<room>/, confined to the
            room directory. No traversal, symlinks, hidden names or
            executable types; 404 for anything else."""
            raw = path.partition("?")[0]
            if not raw.startswith("/assets/"):
                return None
            parts = raw[len("/assets/"):].split("/")
            if len(parts) != 2 or not room_re.fullmatch(parts[0]):
                return False, None, None
            name = parts[1]
            if (".." in name or name.startswith(".") or
                    not file_re.fullmatch(name) or
                    Path(name).suffix.lower() not in asset_types):
                return False, None, None
            try:
                room_dir = room_assets / parts[0]
                if room_dir.is_symlink() or not room_dir.is_dir():
                    return False, None, None
                room_dir = room_dir.resolve()
                if room_dir.parent != room_assets:
                    return False, None, None
                asset = room_dir / name
                info = asset.lstat()
                if not stat.S_ISREG(info.st_mode) or info.st_size > asset_max:
                    return False, None, None
                return True, asset.read_bytes(), asset_types[Path(name).suffix.lower()]
            except (OSError, ValueError):
                return False, None, None

        def do_GET(self):
            if not self.host_ok():
                self.send(403, b'{"error":"host refused"}')
                return
            served = self.room_asset(self.path)
            if served is not None:
                allowed, content, kind = served
                if not allowed:
                    self.send(404, b'{}')
                else:
                    self.send(200, content, kind, "room-asset")
                return
            files = {"/": ("index.html", "text/html; charset=utf-8"),
                     "/companion.js": ("companion.js", "text/javascript"),
                     "/companion.css": ("companion.css", "text/css")}
            files["/editor.js"] = ("dist/editor.js", "text/javascript")
            files["/sounds.js"] = ("sounds.js", "text/javascript")
            if args.hydra:
                files = {"/": ("hydra.html", "text/html; charset=utf-8"),
                         "/hydra-frame.html": ("hydra-frame.html", "text/html; charset=utf-8"),
                         "/hydra.js": ("hydra.js", "text/javascript"),
                         "/patterns.js": ("dist/patterns.js", "text/javascript")}
            if self.path not in files:
                self.send(404, b'{}')
                return
            name, kind = files[self.path]
            content = (assets / name).read_bytes()
            if name in ("index.html", "hydra.html", "hydra-frame.html"):
                content = content.replace(b"EDITOR_STYLE_NONCE", style_nonce.encode())
            if name in ("index.html", "hydra.html"):
                content = content.replace(b"COMPANION_TOKEN", token.encode())
            self.send(200, content, kind, name)

        def do_POST(self):
            origin = f"http://127.0.0.1:{self.server.server_port}"
            if (not self.host_ok() or self.path not in {"/api/tool", "/api/import"} or
                    (args.hydra and self.path != "/api/tool") or
                    self.headers.get("Origin") != origin or
                    not hmac.compare_digest(self.headers.get("X-Companion-Token", ""), token)):
                self.send(403, b'{"error":"request refused"}')
                return
            try:
                length = int(self.headers.get("Content-Length", "0"))
                maximum = MAX_FILE if self.path == "/api/import" else 2 * 1024 * 1024
                if not 0 < length <= maximum:
                    raise ValueError("request too large or empty")
                payload = self.rfile.read(length)
                if len(payload) != length:
                    raise ValueError("incomplete request")
                if self.path == "/api/import":
                    if self.headers.get("Content-Type") != "application/octet-stream":
                        raise ValueError("audio upload needs application/octet-stream")
                    name = unquote(self.headers.get("X-Sound-Name", ""), errors="strict")
                    label = unquote(self.headers.get("X-Sound-File", ""), errors="strict")
                    with SoundStore() as store:
                        summary = store.import_file(name, label, payload)
                    reloaded = call_mcp("music_reload_sounds", {})
                    if reloaded.get("error") or reloaded.get("result", {}).get("isError"):
                        raise ValueError("files saved, but engine could not reload sounds; restart onto the current build")
                    self.send(200, json.dumps(summary).encode())
                    return
                request = json.loads(payload)
                name, arguments = request.get("name"), request.get("arguments", {})
                if name not in tools or not isinstance(arguments, dict):
                    raise ValueError("unsupported tool")
                response = call_mcp(name, arguments)
                self.send(200, json.dumps(response).encode())
            except (OSError, ValueError, TypeError, AttributeError) as error:
                self.send(502, json.dumps({"error": str(error)}).encode())

        def log_message(self, *_):
            pass

    class Server(ThreadingHTTPServer):
        def service_actions(self):
            if args.parent_pid is not None and os.getppid() != args.parent_pid:
                raise SystemExit(0)

    server = Server(("127.0.0.1", args.port), Handler)
    server.daemon_threads = True
    url = f"http://127.0.0.1:{server.server_port}/"
    label = "Tompouce hydra" if args.hydra else "Tompouce companion"
    print(f"{label}: {url} (MCP 127.0.0.1:{args.mcp_port})", flush=True)
    if args.open:
        try:
            browser = next((path for name in ('chromium', 'chromium-browser', 'google-chrome', 'google-chrome-stable') if (path := shutil.which(name))), 'chromium')
            subprocess.Popen([browser, url], stdin=subprocess.DEVNULL,
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                             start_new_session=True)
        except OSError as error:
            print(f"Could not open Chromium: {error}. Open {url} manually.", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
