"""Build and install Tompouce and pinned sound catalogs on Linux."""
import argparse
from contextlib import ExitStack
from concurrent.futures import ThreadPoolExecutor, as_completed
import fcntl
import hashlib
import io
import ipaddress
import json
import os
from pathlib import Path, PurePosixPath
import platform
import re
import secrets
import stat
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
from urllib.error import HTTPError
from urllib.parse import quote, unquote, urlsplit
from urllib.request import Request, build_opener, HTTPRedirectHandler

SOURCE = Path(__file__).resolve().parents[1]
TREE_URL = 'https://codeload.github.com/tree-sitter/tree-sitter/tar.gz/refs/tags/v0.25.10'
TREE_SHA = 'ad5040537537012b16ef6e1210a572b927c7cdc2b99d1ee88d44a7dcdc3ff44c'
PACKAGES = {
    'arch': ['gcc', 'make', 'cmake', 'ninja', 'pkgconf', 'xxd', 'notcurses', 'portaudio', 'libpipewire', 'libpulse', 'libsamplerate', 'fluidsynth', 'soundfont-fluid', 'openal', 'curl', 'cjson', 'leveldb', 'alsa-lib', 'tree-sitter', 'lilv', 'python', 'unzip', 'tar', 'ca-certificates', 'libwebsockets', 'libsodium'],
    'debian': ['build-essential', 'cmake', 'ninja-build', 'pkg-config', 'xxd', 'libnotcurses-dev', 'portaudio19-dev', 'libpipewire-0.3-dev', 'libpulse-dev', 'libsamplerate0-dev', 'libfluidsynth-dev', 'fluid-soundfont-gm', 'libopenal-dev', 'libcurl4-openssl-dev', 'libcjson-dev', 'libleveldb-dev', 'libasound2-dev', 'libtree-sitter-dev', 'liblilv-dev', 'python3', 'curl', 'unzip', 'tar', 'ca-certificates', 'libwebsockets-dev', 'libsodium-dev'],
    'fedora': ['gcc', 'gcc-c++', 'make', 'cmake', 'ninja-build', 'pkgconf-pkg-config', 'xxd', 'notcurses-devel', 'portaudio-devel', 'pipewire-devel', 'pulseaudio-libs-devel', 'libsamplerate-devel', 'fluidsynth-devel', 'fluid-soundfont-gm', 'openal-soft-devel', 'libcurl-devel', 'cjson-devel', 'leveldb-devel', 'alsa-lib-devel', 'tree-sitter-devel', 'lilv-devel', 'python3', 'curl', 'unzip', 'tar', 'ca-certificates', 'libwebsockets-devel', 'libsodium-devel'],
}
# Director-only dependencies: the server links libwebsockets, libsodium and
# libcjson and nothing else (no audio, no browser, no tree-sitter, no Csound).
DIRECTOR_PACKAGES = {
    'arch': ['gcc', 'make', 'cmake', 'ninja', 'pkgconf', 'xxd', 'libwebsockets', 'libsodium', 'cjson', 'ca-certificates'],
    'debian': ['build-essential', 'cmake', 'ninja-build', 'pkg-config', 'xxd', 'libwebsockets-dev', 'libsodium-dev', 'libcjson-dev', 'ca-certificates'],
    'fedora': ['gcc', 'make', 'cmake', 'ninja-build', 'pkgconf-pkg-config', 'xxd', 'libwebsockets-devel', 'libsodium-devel', 'cjson-devel', 'ca-certificates'],
    'openbsd': ['bash', 'cmake', 'libwebsockets', 'libsodium', 'cjson'],
    'freebsd': ['bash', 'cmake', 'ninja', 'pkgconf', 'libwebsockets', 'libsodium', 'cjson', 'ca-certificates'],
}
# Service templates rendered by --director. Placeholders are @BIN@ (installed
# binary), @LISTEN@, @STATE_DIR@, @SERVICE_USER@, @LOBBY_ARGS@ (empty or
# ' --lobby name=id ... --lobby-idle SECONDS'), @ADMIN_ARGS@
# (' --admin-socket PATH') and @TRUST_PROXY_ARGS@ (' --trust-proxy' or
# empty); render_template refuses to write while any @NAME@ placeholder
# remains.
DIRECTOR_TEMPLATES = ('tompouce-director.service.in', 'tompouce-director.user.service.in',
                      'tompouce_director.openbsd', 'tompouce_director.freebsd', 'tompouce-director.sysv')
# Top-level files CMake reads while configuring the temporary build tree.
# Keep this in sync with configure_file() sources in CMakeLists.txt.
STAGED_FILES = ('CMakeLists.txt', 'README.md', 'LICENSE', 'NOTICE', 'strudeltutor.json', 'alsoft.conf')
RUNTIME_FILES = [
    'tompouce', 'alsoft.conf', 'README.md', 'LICENSE', 'NOTICE', 'scripts/companion.py', 'scripts/sound_import.py', 'scripts/query-worker.mjs',
    'scripts/banks.lock.json', 'scripts/gm-webaudiofont.lock.json',
    'scripts/tompoucectl.py', 'scripts/install-daemon.py', 'scripts/qr-render.mjs',
    'systemd/tompouce-daemon.service.in',
    'web-collab/dist/qr.js', 'web-collab/dist/licenses.txt',
    'web/index.html', 'web/hydra.html', 'web/hydra.js', 'web/dist/patterns.js',
    'web/companion.js', 'web/sounds.js', 'web/companion.css',
    'web/dist/editor.js', 'web/dist/licenses.txt', 'js/dist/licenses.txt',
    'thirdparty/STRUDEL-LICENSE', 'thirdparty/quickjs/LICENSE',
    'thirdparty/tree-sitter-javascript/LICENSE', 'thirdparty/strudel-csound/README.md',
    'thirdparty/minimp3.h', 'thirdparty/dr_flac.h',
    'thirdparty/native-synth/README.md', 'thirdparty/native-synth/LICENSE-ZzFX',
    'thirdparty/native-synth/LICENSE-Strudel', 'thirdparty/native-synth/LICENSE-Kabelsalat',
    'thirdparty/native-synth/LICENSE-Apache-2.0',
    'thirdparty/native-synth/LICENSE-Phaze',
    'thirdparty/native-synth/LICENSE-FFT',
    'thirdparty/waveforms/NOTICE',
]


def lobby_room_ok(value):
    """Strict 26-char base32 room id with zero trailing pad bits, the
    same grammar the director enforces (docs/multiplayer.md section 7.1).
    Room ids that fail this can never persist, so refuse them here."""
    if not isinstance(value, str) or len(value) != 26:
        return False
    window, have, out = 0, 0, 0
    for char in value:
        if 'a' <= char <= 'z':
            digit = ord(char) - ord('a')
        elif '2' <= char <= '7':
            digit = ord(char) - ord('2') + 26
        else:
            return False
        window = (window << 5) | digit
        have += 5
        if have >= 8:
            have -= 8
            out += 1
    return out == 16 and have == 2 and (window & 3) == 0


def parse_admin_socket(value, state):
    """Validate the operator Unix socket path. The default lives inside
    the 0700 state directory; an override must be absolute and short
    enough for sockaddr_un on every supported platform."""
    if value and not Path(value).expanduser().is_absolute():
        raise ValueError(f'admin socket path must be absolute: {value!r}')
    path = Path(value).expanduser().absolute() if value else state / 'admin.sock'
    if not re.fullmatch(r'/[A-Za-z0-9_./-]+', str(path)) or '..' in path.parts:
        raise ValueError(f'invalid admin socket path: {value!r}')
    if len(str(path)) >= 100:
        raise ValueError(f'admin socket path is too long: {path}')
    return path


def listen_is_loopback(value):
    """True only for an explicit numeric loopback host or localhost."""
    if not isinstance(value, str) or not value:
        return False
    host = ''
    if value.startswith('['):
        end = value.find(']')
        if end > 0:
            host = value[1:end]
    elif value.count(':') == 1:
        host = value.rsplit(':', 1)[0]
    elif ':' not in value:
        host = '' if value.isdecimal() else value
    else:
        host = value
    if host == 'localhost':
        return True
    try:
        return ipaddress.ip_address(host).is_loopback
    except ValueError:
        return False


def install_director_binaries(binary, ctl_binary, built, built_ctl):
    """Install both director binaries, replacing regular files from a
    previous install atomically. Do not delete them first: a running
    service keeps the old inode until it is restarted. Symlinks and
    non-regular targets still fail closed before either write."""
    targets = (Path(binary), Path(ctl_binary))
    sources = (Path(built), Path(built_ctl))
    if not all(source.is_file() and not source.is_symlink() for source in sources):
        raise ValueError('director build did not produce both binaries')
    for target in targets:
        directory(target.parent)
        if target.is_symlink():
            raise ValueError(f'refusing linked output: {target}')
        if target.exists() and not target.is_file():
            raise ValueError(f'not a regular file: {target}')
    with ExitStack() as staging:
        staged = []
        for target, source in zip(targets, sources):
            folder = staging.enter_context(tempfile.TemporaryDirectory(
                prefix='.director-install-', dir=target.parent))
            candidate = Path(folder) / target.name
            atomic_bytes(candidate, source.read_bytes(), 0o755)
            staged.append(candidate)
        for candidate, target in zip(staged, targets):
            os.replace(candidate, target)


def parse_lobbies(flags):
    """Split --lobby NAME=ID / ID entries, validating both halves."""
    parsed = []
    for index, flag in enumerate(flags or [], 1):
        if '=' in flag:
            name, _, room = flag.partition('=')
        else:
            name, room = f'lobby-{index}', flag
        if not re.fullmatch(r'[a-z0-9][a-z0-9-]{0,31}', name):
            raise ValueError(f'invalid lobby name: {name!r}')
        if not lobby_room_ok(room):
            raise ValueError(f'invalid lobby room id: {room!r}')
        if any(name == other for other, _ in parsed):
            raise ValueError(f'duplicate lobby name: {name!r}')
        if any(room == other for _, other in parsed):
            raise ValueError(f'duplicate lobby room: {room!r}')
        parsed.append((name, room))
    if len(parsed) > 8:
        raise ValueError('at most 8 --lobby flags')
    return parsed


def safe_relative(value):
    if not isinstance(value, str) or not value or urlsplit(value).scheme or '\\' in value or any(ord(c) < 32 for c in value):
        raise ValueError('unsafe relative path')
    path = PurePosixPath(unquote(value))
    if path.is_absolute() or '..' in path.parts or '\\' in str(path) or any(ord(c) < 32 for c in str(path)):
        raise ValueError('unsafe relative path')
    return path


def directory(path):
    """Reject symlink ancestors, including for installer-controlled destinations."""
    path = Path(path).absolute()
    if '..' in path.parts:
        raise ValueError('directory traversal refused')
    current = Path(path.anchor)
    for part in path.parts[1:]:
        current /= part
        if current.is_symlink():
            raise ValueError(f'refusing linked installation directory: {current}')
        current.mkdir(exist_ok=True)
        if not current.is_dir():
            raise ValueError(f'not a directory: {current}')
    return path


def digest(path):
    result = hashlib.sha256()
    with path.open('rb') as file:
        for chunk in iter(lambda: file.read(1024 * 1024), b''):
            result.update(chunk)
    return result.hexdigest()


def fetch(url, maximum=2 * 1024 * 1024):
    if urlsplit(url).scheme != 'https':
        raise ValueError('downloads require HTTPS')
    request = Request(url, headers={'User-Agent': 'Tompouce-installer/1'})
    class HTTPSRedirect(HTTPRedirectHandler):
        def redirect_request(self, request, fp, code, msg, headers, newurl):
            if urlsplit(newurl).scheme != 'https':
                raise ValueError('non-HTTPS redirect refused')
            return super().redirect_request(request, fp, code, msg, headers, newurl)
    opener = build_opener(HTTPSRedirect())
    last = None
    for attempt in range(4):
        try:
            with opener.open(request, timeout=45) as response:
                if urlsplit(response.url).scheme != 'https':
                    raise ValueError('non-HTTPS redirect refused')
                declared = response.headers.get('Content-Length')
                if declared is not None and (not declared.isdigit() or int(declared) > maximum):
                    raise ValueError(f'invalid download length: {url}')
                data = response.read(maximum + 1)
                if declared is not None and len(data) != int(declared):
                    raise OSError('incomplete download')
            if len(data) > maximum:
                raise ValueError(f'download too large: {url}')
            return data
        except OSError as error:
            if isinstance(error, HTTPError) and error.code < 500 and error.code not in (408, 429):
                raise
            last = error
            if attempt < 3:
                time.sleep(2 ** attempt)
    raise OSError(f'could not download {url}: {last}')


def atomic_bytes(path, data, mode=0o644):
    directory(path.parent)
    if path.is_symlink():
        raise ValueError(f'refusing linked output: {path}')
    temporary = path.with_name('.' + path.name + '-' + secrets.token_hex(8))
    try:
        with temporary.open('xb') as file:
            file.write(data)
            file.flush()
            os.fsync(file.fileno())
        temporary.chmod(mode)
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)


def raw_url(source, path):
    path = safe_relative(path)
    return f"https://raw.githubusercontent.com/{source['repo']}/{source['commit']}/{quote(str(path), safe='/')}"


def sample_paths(value):
    if isinstance(value, str):
        yield str(safe_relative(value))
    elif isinstance(value, list):
        for item in value:
            yield from sample_paths(item)
    elif isinstance(value, dict):
        for name, item in value.items():
            if not name.startswith('_'):
                yield from sample_paths(item)
    else:
        raise ValueError('invalid sample catalog value')


class BankInstaller:
    def __init__(self, root, jobs=8):
        self.root = directory(root)
        self.jobs = jobs
        self.receipt_path = self.root / '.install-receipt.json'
        if self.receipt_path.is_symlink():
            raise ValueError('linked bank receipt refused')
        if self.receipt_path.exists():
            metadata = self.receipt_path.stat()
            if not stat.S_ISREG(metadata.st_mode) or metadata.st_size > 16 * 1024 * 1024:
                raise ValueError('invalid bank receipt file')
        self.receipt = json.loads(self.receipt_path.read_text()) if self.receipt_path.exists() else {}
        if not isinstance(self.receipt, dict):
            raise ValueError('invalid bank receipt')
        for record in self.receipt.values():
            if (not isinstance(record, dict) or not isinstance(record.get('url'), str) or
                    not isinstance(record.get('sha256'), str) or not re.fullmatch(r'[0-9a-f]{64}', record['sha256'])):
                raise ValueError('invalid bank receipt entry')

    def save(self):
        atomic_bytes(self.receipt_path, json.dumps(self.receipt, sort_keys=True).encode())

    def download(self, relative, url, audio=False, data=None):
        relative = str(safe_relative(relative))
        path = self.root / relative
        directory(path.parent)
        if path.is_symlink() or path.exists() and not path.is_file():
            raise ValueError(f'linked or invalid bank file: {relative}')
        prior = self.receipt.get(relative)
        if path.exists():
            current = digest(path)
            if isinstance(prior, dict) and prior.get('url') == url and prior.get('sha256') == current:
                return relative, prior
            if prior and prior.get('sha256') != current:
                raise ValueError(f'locally modified bank file: {relative}; use another install prefix')
        if data is None:
            data = fetch(url, 128 * 1024 * 1024 if audio else 2 * 1024 * 1024)
        if audio:
            extension = path.suffix.lower()
            valid = (extension == '.wav' and data[:4] == b'RIFF' and data[8:12] == b'WAVE' or
                     extension == '.flac' and data[:4] == b'fLaC' or
                     extension == '.mp3' and (data[:3] == b'ID3' or len(data) > 1 and data[0] == 255 and data[1] & 224 == 224))
            if not valid:
                raise ValueError(f'invalid audio header: {relative}')
        checksum = hashlib.sha256(data).hexdigest()
        if path.exists() and not prior and digest(path) != checksum:
            raise ValueError(f'unmanaged bank file differs: {relative}; use another install prefix')
        atomic_bytes(path, data)
        return relative, {'url': url, 'sha256': checksum}

    def batch(self, tasks, contents=None):
        tasks = dict(tasks)
        total = len(tasks)
        with ThreadPoolExecutor(max_workers=self.jobs) as pool:
            futures = [pool.submit(self.download, path, url, True, contents[path] if contents is not None else None)
                       for path, url in tasks.items()]
            try:
                for count, future in enumerate(as_completed(futures), 1):
                    path, record = future.result()
                    self.receipt[path] = record
                    if count % 25 == 0 or count == total:
                        self.save()
                        print(f'  {count}/{total} samples verified', flush=True)
            finally:
                for future in futures:
                    future.cancel()
                self.save()

    @staticmethod
    def archive_contents(source, wanted):
        """Read only requested regular files from a checksum-pinned archive.

        Small wavetable banks contain thousands of tiny files; one archive
        avoids thousands of HTTP round trips while preserving per-file receipts.
        No archive paths are extracted to disk.
        """
        checksum = source['archive_sha256']
        if not re.fullmatch(r'[0-9a-f]{64}', checksum):
            raise ValueError('invalid source archive checksum')
        url = f"https://codeload.github.com/{source['repo']}/tar.gz/{source['commit']}"
        data = fetch(url, 128 * 1024 * 1024)
        if hashlib.sha256(data).hexdigest() != checksum:
            raise ValueError('source archive checksum mismatch')
        wanted = {str(safe_relative(path)) for path in wanted}
        prefix = f"{source['repo'].split('/')[-1]}-{source['commit']}/"
        contents, expanded = {}, 0
        with tarfile.open(fileobj=io.BytesIO(data), mode='r:gz') as archive:
            for count, member in enumerate(archive):
                if count >= 200000:
                    raise ValueError('too many source archive entries')
                if not member.name.startswith(prefix):
                    continue
                path = member.name[len(prefix):]
                if path not in wanted:
                    continue
                if path in contents or not member.isfile() or member.size < 0 or member.size > 128 * 1024 * 1024:
                    raise ValueError('invalid source archive member')
                expanded += member.size
                if expanded > 256 * 1024 * 1024:
                    raise ValueError('source archive expansion limit exceeded')
                file = archive.extractfile(member)
                payload = file.read(member.size + 1)
                if len(payload) != member.size:
                    raise ValueError('truncated source archive member')
                contents[path] = payload
        if contents.keys() != wanted:
            raise ValueError('source archive is missing catalog files')
        return contents

    def install(self, lock, all_banks=True):
        used = set()
        for catalog in lock['catalogs']:
            if catalog['profile'] == 'all' and not all_banks:
                continue
            print(f"Installing {catalog['name']}…", flush=True)
            source = lock['sources'][catalog['manifest_source']]
            path, record = self.download(catalog['destination'], raw_url(source, catalog['manifest']))
            self.receipt[path] = record
            manifest = json.loads((self.root / path).read_text())
            aliases = {}
            prefix = catalog.get('alias_prefix', '')
            if prefix:
                if not isinstance(prefix, str) or not re.fullmatch(r'[a-z0-9_]{1,64}', prefix):
                    raise ValueError('invalid catalog alias prefix')
                aliases.update({prefix + name: value for name, value in manifest.items()
                                if not name.startswith('_')})
            extra = catalog.get('aliases', {})
            if not isinstance(extra, dict) or len(extra) > 1024:
                raise ValueError('invalid catalog aliases')
            for name, selection in extra.items():
                if (not re.fullmatch(r'[A-Za-z0-9_]{1,128}', name) or
                        not isinstance(selection, list) or len(selection) != 2 or
                        not isinstance(selection[0], str) or not isinstance(selection[1], int)):
                    raise ValueError('invalid catalog alias selection')
                values = manifest.get(selection[0])
                if not isinstance(values, list) or not 0 <= selection[1] < len(values):
                    raise ValueError('catalog alias index out of range')
                aliases[name] = [values[selection[1]]]
            if aliases:
                # Preserve pinned manifests and their historical names. The
                # sidecar shares the sample directory, so aliases work offline.
                if '_base' in manifest:
                    aliases['_base'] = manifest['_base']
                data = json.dumps(aliases, sort_keys=True).encode()
                relative = str(PurePosixPath(catalog['samples']) / 'web-repl-aliases.json')
                url = raw_url(source, catalog['manifest']) + '#aliases-' + hashlib.sha256(data).hexdigest()
                path, record = self.download(relative, url, False, data)
                self.receipt[path] = record
            audio_source = lock['sources'][catalog['audio_source']]
            tasks = []
            remote_paths = {}
            for sample in sorted(set(sample_paths(manifest))):
                remote = str(PurePosixPath(catalog['audio_prefix']) / sample)
                for old, new in audio_source.get('path_prefixes', {}).items():
                    if remote.startswith(old):
                        remote = new + remote[len(old):]
                        break
                destination = str(PurePosixPath(catalog['samples']) / sample)
                tasks.append((destination, raw_url(audio_source, remote)))
                remote_paths[destination] = remote
            contents = None
            if audio_source.get('archive_sha256'):
                verified = all((self.root / path).is_file() and not (self.root / path).is_symlink() and
                               self.receipt.get(path, {}).get('url') == url and
                               self.receipt.get(path, {}).get('sha256') == digest(self.root / path)
                               for path, url in tasks)
                if verified:
                    contents = {path: b'' for path in remote_paths}  # download rechecks each receipt before using data
                else:
                    files = self.archive_contents(audio_source, remote_paths.values())
                    contents = {path: files[remote] for path, remote in remote_paths.items()}
            self.batch(tasks, contents)
            used.update([catalog['manifest_source'], catalog['audio_source']])
        # Preserve upstream attribution, including license files inside sample folders.
        for key in sorted(used):
            source = lock['sources'][key]
            for credit in source['credits']:
                relative = f"licenses/{key}/{safe_relative(credit)}"
                path, record = self.download(relative, raw_url(source, credit))
                self.receipt[path] = record
            self.save()


def install_gm_webaudiofont(banks_root, jobs=8, all_banks=True):
    """Prefetch the pinned gm_* webaudiofont packs so gm sounds play offline
    (about 138 MiB for all variants). Without these the engine fetches packs on first play and
    falls back to the local SoundFont offline."""
    banks_root = Path(banks_root)
    path = SOURCE / 'scripts/gm-webaudiofont.lock.json'
    if path.is_symlink():
        raise ValueError('linked gm pack lock refused')
    gm_lock = json.loads(path.read_text())
    if (not isinstance(gm_lock, dict) or gm_lock.get('version') != 1 or
            not isinstance(gm_lock.get('source'), dict) or not isinstance(gm_lock.get('packs'), list)):
        raise ValueError('invalid gm pack lock file')
    source = gm_lock['source']
    for key in ('repo', 'branch', 'commit', 'license'):
        if not isinstance(source.get(key), str) or not source[key]:
            raise ValueError('invalid gm pack lock source')
    if not re.fullmatch(r'[0-9a-f]{40}', source['commit']):
        raise ValueError('invalid gm pack lock commit')
    packs = gm_lock['packs']
    if all_banks:
        variants = gm_lock.get('variants', [])
        if not isinstance(variants, list):
            raise ValueError('invalid gm variant list')
        packs = packs + variants
    if not packs or len(packs) > 2048:
        raise ValueError('invalid gm pack list')
    base = f"https://raw.githubusercontent.com/{source['repo']}/{source['commit']}/sound"
    total = 0
    for pack in packs:
        if (not isinstance(pack, dict) or not re.fullmatch(r'gm_[a-z0-9_]+', pack.get('name', '')) or
                not re.fullmatch(r'[A-Za-z0-9_-]+_sf2_file\.js', pack.get('file', ''), re.IGNORECASE) or
                not re.fullmatch(r'[0-9a-f]{64}', pack.get('sha256', '')) or
                not isinstance(pack.get('bytes'), int) or not 1 <= pack['bytes'] <= 2 * 1024 * 1024):
            raise ValueError('invalid gm pack lock entry')
        total += pack['bytes']
    if total > 256 * 1024 * 1024:
        raise ValueError('gm pack lock too large')
    installer = BankInstaller(banks_root, jobs)
    print(f'Installing gm webaudiofont packs ({len(packs)} packs)…', flush=True)
    tasks = {}
    for pack in packs:
        relative = f"gm-webaudiofont/{pack['file']}"
        url = f"{base}/{quote(pack['file'], safe='/')}"
        local = banks_root / relative
        record = installer.receipt.get(relative)
        if (local.is_file() and not local.is_symlink() and isinstance(record, dict) and
                record.get('url') == url and record.get('sha256') == pack['sha256'] == digest(local)):
            continue
        tasks[relative] = url
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        futures = {pool.submit(fetch, url, 2 * 1024 * 1024): (relative, url)
                   for relative, url in tasks.items()}
        try:
            for count, future in enumerate(as_completed(futures), 1):
                relative, url = futures[future]
                data = future.result()
                if hashlib.sha256(data).hexdigest() != next(p['sha256'] for p in packs
                                            if f"gm-webaudiofont/{p['file']}" == relative):
                    raise ValueError(f'pinned gm pack checksum mismatch: {relative}')
                path, record = installer.download(relative, url, False, data)
                installer.receipt[path] = record
                if count % 25 == 0 or count == len(tasks):
                    installer.save()
                    print(f'  {count}/{len(tasks)} gm packs verified', flush=True)
        finally:
            for future in futures:
                future.cancel()
            installer.save()
    credit = gm_lock.get('license', {})
    if (not isinstance(credit, dict) or not re.fullmatch(r'[A-Za-z0-9_.-]+', credit.get('file', '')) or
            not re.fullmatch(r'[0-9a-f]{64}', credit.get('sha256', ''))):
        raise ValueError('invalid gm pack license entry')
    license_url = f"https://raw.githubusercontent.com/{source['repo']}/{source['commit']}/{quote(credit['file'], safe='/')}"
    path, record = installer.download(f"licenses/webaudiofontdata/{credit['file']}", license_url)
    if record['sha256'] != credit['sha256']:
        (banks_root / path).unlink(missing_ok=True)
        raise ValueError('pinned gm pack license checksum mismatch')
    installer.receipt[path] = record
    installer.save()


def distro():
    release = platform.freedesktop_os_release()
    names = (release.get('ID', '') + ' ' + release.get('ID_LIKE', '')).split()
    for name in names:
        if name in ('arch', 'omarchy', 'manjaro', 'endeavouros'):
            return 'arch', release
        if name in ('debian', 'ubuntu', 'linuxmint', 'pop'):
            return 'debian', release
        if name == 'fedora':
            return 'fedora', release
        if name == 'openbsd':
            return 'openbsd', release
        if name == 'freebsd':
            return 'freebsd', release
    raise ValueError('Supported package managers: Arch/Omarchy, Debian/Ubuntu, Fedora, OpenBSD and FreeBSD. Use --skip-deps after installing the documented dependencies elsewhere.')


def dependency_command(family, release, browser=True, packages=None):
    table = packages if packages is not None else PACKAGES
    selected = table[family].copy()
    if browser and table is PACKAGES and not any(shutil.which(name) for name in ('chromium', 'chromium-browser', 'google-chrome', 'google-chrome-stable')):
        selected.append('chromium-browser' if family == 'debian' and release.get('ID') in ('ubuntu', 'pop') else 'chromium')
    if family == 'openbsd':
        command = ['pkg_add']
    elif family == 'freebsd':
        command = ['pkg', 'install', '-y']
    else:
        command = {'arch': ['pacman', '-S', '--needed', '--noconfirm'], 'debian': ['apt-get', 'install', '-y'], 'fedora': ['dnf', 'install', '-y']}[family]
    return command + selected


def run(command, **kwargs):
    print('+ ' + ' '.join(map(str, command)), flush=True)
    subprocess.run(list(map(str, command)), check=True, **kwargs)


def install_tree_sitter(prefix, jobs):
    archive = fetch(TREE_URL, 8 * 1024 * 1024)
    if hashlib.sha256(archive).hexdigest() != TREE_SHA:
        raise ValueError('tree-sitter archive checksum mismatch')
    import io
    with tempfile.TemporaryDirectory(prefix='tompouce-tree-') as temporary:
        root = Path(temporary)
        with tarfile.open(fileobj=io.BytesIO(archive), mode='r:gz') as tar:
            for member in tar:
                relative = safe_relative(member.name)
                parts = relative.parts[1:]
                if not parts or parts[0] not in ('lib', 'Makefile', 'LICENSE'):
                    continue
                path = root.joinpath(*parts)
                if member.isdir():
                    directory(path)
                elif member.isfile() and member.size <= 16 * 1024 * 1024:
                    file = tar.extractfile(member)
                    if file is None:
                        raise ValueError('missing tree-sitter archive file')
                    with file:
                        atomic_bytes(path, file.read())
                else:
                    raise ValueError('unsafe tree-sitter archive entry')
        directory(prefix)
        run(['make', f'-j{jobs}', f'PREFIX={prefix}', 'install'], cwd=root)
        shutil.copy2(root / 'LICENSE', prefix / 'LICENSE')


def register_join_scheme(prefix, launcher):
    """Register tompouce:// with the installed binary (§14.4).

    The desktop entry always routes the URL through --join, where the
    existing consent prompt (or an explicit per-host allowlist) decides;
    registration itself never bypasses consent. Paths are validated and
    passed as fixed argv, never through a shell.
    """
    launcher = Path(launcher)
    prefix = Path(prefix)
    if not launcher.is_absolute() or any(c.isspace() for c in str(launcher)):
        raise ValueError('join launcher must be an absolute path without spaces')
    if not prefix.is_absolute() or '..' in prefix.parts:
        raise ValueError('unsafe install prefix')
    applications = directory(prefix / 'share/applications')
    desktop = (
        '[Desktop Entry]\n'
        'Type=Application\n'
        'Name=Tompouce\n'
        'Comment=Terminal live-coding environment for music\n'
        f'Exec={launcher} --join %u\n'
        'Terminal=true\n'
        'NoDisplay=true\n'
        'MimeType=x-scheme-handler/tompouce;\n'
        'Categories=AudioVideo;Music;Utility;\n'
    )
    atomic_bytes(applications / 'tompouce.desktop', desktop.encode('utf-8'))
    mime = directory(prefix / 'share/mime/packages')
    definition = (
        '<?xml version="1.0" encoding="UTF-8"?>\n'
        '<mime-info xmlns="http://www.freedesktop.org/standards/shared-mime-info">\n'
        '  <mime-type type="x-scheme-handler/tompouce">\n'
        '    <comment>Tompouce Jam invite link</comment>\n'
        '    <glob pattern="tompouce:*"/>\n'
        '  </mime-type>\n'
        '</mime-info>\n'
    )
    atomic_bytes(mime / 'tompouce.xml', definition.encode('utf-8'))
    for name in ('update-desktop-database', 'update-mime-database'):
        tool = shutil.which(name)
        if not tool:
            continue
        argv = ([tool, str(applications)] if name == 'update-desktop-database'
                else [tool, str(prefix / 'share/mime')])
        try:
            subprocess.run(argv, check=False, capture_output=True, timeout=15)
        except (OSError, subprocess.SubprocessError):
            pass


def render_template(text, mapping):
    for key, value in mapping.items():
        text = text.replace(key, value)
    leftover = re.search(r'@[A-Za-z_]+@', text)
    if leftover:
        raise ValueError(f'unrendered service placeholder: {leftover.group(0)}')
    return text


def director_service_kind(service, system):
    """Resolve --service auto (or validate an explicit kind) per platform."""
    if service == 'auto':
        return {'Linux': 'systemd', 'OpenBSD': 'openbsd', 'FreeBSD': 'freebsd'}[system]
    compatible = {'systemd': ('Linux',), 'systemd-user': ('Linux',),
                  'openbsd': ('OpenBSD',), 'freebsd': ('FreeBSD',),
                  'sysv': ('Linux',), 'none': ('Linux', 'OpenBSD', 'FreeBSD')}.get(service, ())
    if system not in compatible:
        raise ValueError(f'--service {service} does not apply on {system}')
    return service


def installed_library_version(name, environment=None):
    version = subprocess.run(['pkg-config', '--modversion', name], capture_output=True, text=True, env=environment)
    if version.returncode != 0:
        raise ValueError(f'missing {name} development files; install the documented dependencies or use --skip-deps')
    match = re.match(r'(\d+)\.(\d+)(?:\.(\d+))?', version.stdout.strip())
    if not match:
        raise ValueError(f'unreadable {name} version: {version.stdout.strip()}')
    return tuple(int(part or 0) for part in match.groups())


def ensure_service_user(name, system):
    if subprocess.run(['id', name], capture_output=True).returncode == 0:
        return
    if system == 'FreeBSD':
        run(['pw', 'useradd', name, '-s', '/sbin/nologin', '-d', '/nonexistent', '-c', 'Tompouce director'])
    elif system == 'OpenBSD':
        run(['useradd', '-s', '/sbin/nologin', '-d', '/var/empty', '-c', 'Tompouce director', name])
    else:
        run(['useradd', '-r', '-s', '/usr/sbin/nologin', '-d', '/nonexistent', '-c', 'Tompouce director', name])


def run_director(args, parser, prefix):
    if not args.all_banks or args.csound_prefix:
        parser.error('--core-banks and --csound-prefix are engine options and do not apply with --director')
    if ':' not in args.listen or not re.fullmatch(r'[A-Za-z0-9_.\-:\[\]]+', args.listen):
        parser.error('use --listen [HOST:]PORT without spaces or shell metacharacters')
    try:
        lobbies = parse_lobbies(args.lobby)
    except ValueError as error:
        parser.error(str(error))
    if not 60 <= args.lobby_idle <= 86400:
        parser.error('--lobby-idle takes 60..86400 seconds')
    lobby_args = ''.join(f' --lobby {name}={room}' for name, room in lobbies)
    if lobbies:
        lobby_args += f' --lobby-idle {args.lobby_idle}'
    system = platform.system()
    kind = director_service_kind(args.service, system)
    if system == 'Linux' and kind == 'systemd' and os.geteuid() != 0:
        kind = 'systemd-user'
    user = args.service_user or ('_tompouce-director' if system in ('OpenBSD', 'FreeBSD') else 'tompouce-director')
    if not re.fullmatch(r'[a-z_][a-z0-9_-]{0,31}', user):
        parser.error('use a valid service account name for --service-user')
    state = (args.state_dir.expanduser() if args.state_dir else prefix / 'var' / 'tompouce-director').absolute()
    if not re.fullmatch(r'/[A-Za-z0-9_./-]+', str(state)) or '..' in state.parts:
        parser.error('use an absolute --state-dir without spaces, shell metacharacters or ..')
    try:
        admin_socket = parse_admin_socket(args.admin_socket, state)
    except ValueError as error:
        parser.error(str(error))
    admin_args = f' --admin-socket {admin_socket}'
    config_args = ''
    if args.config:
        config = args.config.expanduser().absolute()
        if not re.fullmatch(r'/[A-Za-z0-9_./-]+', str(config)) or '..' in config.parts:
            parser.error('use an absolute --config path without spaces, shell metacharacters or ..')
        if not config.is_file():
            parser.error('--config must point at an existing regular file')
        config_args = f' --config {config}'
    if args.trust_proxy and not listen_is_loopback(args.listen):
        parser.error('--trust-proxy requires a loopback --listen address')
    trust_proxy_args = ' --trust-proxy' if args.trust_proxy else ''
    xxd = None
    if args.xxd:
        xxd = args.xxd.expanduser().absolute()
        if not xxd.is_file() or not os.access(xxd, os.X_OK):
            parser.error('--xxd must point at an executable xxd binary or compatible shim (only "xxd -i -n SYMBOL" is used)')
    lws_prefix = None
    if args.lws_prefix:
        lws_prefix = args.lws_prefix.expanduser().absolute()
        if not re.fullmatch(r'/[A-Za-z0-9_./-]+', str(lws_prefix)) or '..' in lws_prefix.parts:
            parser.error('use an absolute --lws-prefix without spaces, shell metacharacters or ..')
        if not (lws_prefix / 'lib' / 'pkgconfig').is_dir() and not (lws_prefix / 'lib64' / 'pkgconfig').is_dir():
            parser.error('--lws-prefix has no lib/pkgconfig (or lib64/pkgconfig) underneath it')
    binary = prefix / 'bin' / 'tompouce-director'
    ctl_binary = prefix / 'bin' / 'tompouce-directorctl'
    support = prefix / 'share' / 'tompouce-director'
    for relative in ('CMakeLists.txt', 'cmake/Embed.cmake', 'director/main.c',
                     'director/admin.c', 'director/census.c', 'director/ctl.c',
                     'director/client_limit.c',
                     'src/collab_proto.c', 'src/collab_crypto.c') + tuple(f'packaging/director/{name}' for name in DIRECTOR_TEMPLATES):
        if not (SOURCE / relative).is_file():
            raise ValueError(f'missing distribution file: {relative}; use the complete project tree')
    family = distro()[0] if not args.skip_deps else None
    generator = 'Ninja' if shutil.which('ninja') else 'Unix Makefiles'
    configure = ['cmake', '-S', str(SOURCE), '-B', '<build>', '-G', generator,
                 '-DCMAKE_BUILD_TYPE=Release', '-DBUILD_TESTING=OFF', '-DWITH_ENGINE=OFF', '-DWITH_DIRECTOR=ON']
    environment = os.environ.copy()
    if xxd:
        configure.append(f'-DXXD_EXECUTABLE={xxd}')
    if lws_prefix:
        hits = [str(lws_prefix / variant) for variant in ('lib/pkgconfig', 'lib64/pkgconfig')
                if (lws_prefix / variant).is_dir()]
        if environment.get('PKG_CONFIG_PATH'):
            hits.append(environment['PKG_CONFIG_PATH'])
        environment['PKG_CONFIG_PATH'] = os.pathsep.join(hits)
        configure.append(f'-DCMAKE_PREFIX_PATH={lws_prefix}')
    print(f'Director binary: {binary}\nDirector client: {ctl_binary}\n'
          f'Listen: {args.listen}\nState directory: {state}\n'
          f'Admin socket: {admin_socket}\nService: {kind}')
    if args.config:
        print(f'Config: {config}')
    for name, room in lobbies:
        print(f'Lobby: {name} = {room}')
    if lobbies:
        print(f'Lobby idle reset: {args.lobby_idle}s')
    if args.trust_proxy:
        print('Client address: trusted loopback proxy headers (per-prefix quotas)')
    if xxd:
        print(f'xxd override: {xxd}')
    if lws_prefix:
        print(f'libwebsockets prefix: {lws_prefix}')
    if family:
        print('System packages: ' + ' '.join(dependency_command(family, {}, False, DIRECTOR_PACKAGES)))
    print('Plan: dependencies → director-only CMake build → install binary → service files → enable steps')
    print('Docs: docs/hosting.md section 4 (setup), sections 5-7 (proxy), section 8 (verification)')
    if args.dry_run:
        return 0
    if family:
        privilege = [] if os.geteuid() == 0 else ['sudo']
        if privilege and not shutil.which('sudo'):
            raise ValueError('sudo is needed to install system packages; alternatively install them as root and use --skip-deps')
        if family == 'debian':
            run(privilege + ['apt-get', 'update'])
        run(privilege + dependency_command(family, {}, False, DIRECTOR_PACKAGES))
    for tool in ['cmake', 'pkg-config'] + ([] if xxd else ['xxd']):
        if not shutil.which(tool):
            raise ValueError(f'missing build tool: {tool}')
    if installed_library_version('libwebsockets', environment) < (4, 5):
        raise ValueError('libwebsockets is older than the required 4.5; see docs/hosting.md section 4 for the source-build fallback')
    if installed_library_version('libsodium', environment) < (1, 0, 20):
        raise ValueError('libsodium is older than the required 1.0.20')
    if subprocess.run(['pkg-config', '--exists', 'libcjson'], capture_output=True, env=environment).returncode != 0:
        raise ValueError('missing libcjson development files')
    with tempfile.TemporaryDirectory(prefix='tompouce-director-build-') as temporary:
        build = Path(temporary) / 'build'
        run([part if part != '<build>' else str(build) for part in configure], env=environment)
        run(['cmake', '--build', str(build), '--parallel', str(args.jobs), '--target', 'tompouce-director', 'tompouce-directorctl'], env=environment)
        built = build / 'tompouce-director'
        built_ctl = build / 'tompouce-directorctl'
        run([str(built), '--version'])
        install_director_binaries(binary, ctl_binary, built, built_ctl)
    mapping = {'@BIN@': str(binary), '@LISTEN@': args.listen, '@STATE_DIR@': str(state), '@SERVICE_USER@': user,
               '@LOBBY_ARGS@': lobby_args, '@ADMIN_ARGS@': admin_args,
               '@CONFIG_ARGS@': config_args,
               '@TRUST_PROXY_ARGS@': trust_proxy_args}
    rendered = {}
    for name in DIRECTOR_TEMPLATES:
        rendered[name] = render_template((SOURCE / 'packaging/director' / name).read_text(), mapping)
    support_services = directory(support / 'services')
    for name, text in rendered.items():
        target = name[:-3] if name.endswith('.in') else name
        executable = target.endswith(('.openbsd', '.freebsd', '.sysv'))
        atomic_bytes(support_services / target, text.encode(), 0o755 if executable else 0o644)
    atomic_bytes(support / 'README.md', (SOURCE / 'packaging/director/README.md').read_bytes())
    for name in ('LICENSE', 'NOTICE'):
        atomic_bytes(support / name, (SOURCE / name).read_bytes())
    installed, manual = install_director_service(kind, system, user, support_services, rendered)
    print(f'\nReady: {binary}\nService files: {support_services}')
    if installed:
        print(f'Service installed: {installed} (not enabled)')
    else:
        print(f'Service files rendered but not installed ({manual}); copy manually:')
    for line in enable_lines(kind, installed):
        print(f'  {line}')
    print('Next: put a TLS proxy in front — docs/hosting.md sections 5-7 — then run the section 8 checks.')
    return 0


def install_director_service(kind, system, user, support_services, rendered):
    """Install the rendered service file to its system location as root.

    Returns (installed path or None, manual-copy hint). Nothing is ever
    enabled automatically; the caller prints the enable commands.
    """
    destinations = {
        'systemd': Path('/etc/systemd/system/tompouce-director.service'),
        'openbsd': Path('/etc/rc.d/tompouce_director'),
        'freebsd': Path('/usr/local/etc/rc.d/tompouce_director'),
        'sysv': Path('/etc/init.d/tompouce-director'),
    }
    sources = {
        'systemd': 'tompouce-director.service',
        'systemd-user': 'tompouce-director.user.service',
        'openbsd': 'tompouce_director.openbsd',
        'freebsd': 'tompouce_director.freebsd',
        'sysv': 'tompouce-director.sysv',
    }
    if kind == 'none':
        return None, 'service installation skipped (--service none)'
    if kind == 'systemd-user':
        unit_dir = directory(Path(os.environ.get('XDG_CONFIG_HOME', Path.home() / '.config')) / 'systemd' / 'user')
        atomic_bytes(unit_dir / 'tompouce-director.service', rendered[sources[kind]].encode())
        reload_tool = shutil.which('systemctl')
        if reload_tool:
            subprocess.run([reload_tool, '--user', 'daemon-reload'], check=False, capture_output=True, timeout=30)
        return str(unit_dir / 'tompouce-director.service'), ''
    if os.geteuid() != 0:
        return None, f'run as root to install {destinations[kind]}'
    if kind == 'systemd' and not shutil.which('systemctl'):
        raise ValueError('systemctl not found; use --service sysv or none on non-systemd machines')
    if kind in ('openbsd', 'freebsd', 'sysv'):
        ensure_service_user(user, system)
    destination = destinations[kind]
    directory(destination.parent)
    atomic_bytes(destination, rendered[sources[kind]].encode(), 0o755 if kind != 'systemd' else 0o644)
    if kind == 'systemd':
        run(['systemctl', 'daemon-reload'])
    return str(destination), ''


def enable_lines(kind, installed):
    if kind == 'systemd' and installed:
        return ['systemctl enable --now tompouce-director']
    if kind == 'systemd-user':
        return ['systemctl --user enable --now tompouce-director']
    if kind == 'openbsd':
        return ['rcctl enable tompouce_director', 'rcctl start tompouce_director']
    if kind == 'freebsd':
        return ['sysrc tompouce_director_enable=YES', 'service tompouce_director start']
    if kind == 'sysv':
        return ['update-rc.d tompouce-director defaults', 'service tompouce-director start']
    return ['install a service file from the share directory, then enable it']


def copy_runtime(build, application, binary=None):
    # Explicit allowlist: do not copy accounts, credentials, caches or personal state.
    for relative in RUNTIME_FILES:
        source = binary if relative == 'tompouce' and binary is not None else build / relative
        atomic_bytes(application / relative, source.read_bytes(), 0o755 if relative == 'tompouce' else 0o644)
    for name in ('arpoon.json', 'belldub.json', 'bassfugue.json', 'flatrave.json', 'juxundtollerei.json', 'strudeltutor.json'):
        if (SOURCE / name).is_file():
            atomic_bytes(application / 'examples' / name, (SOURCE / name).read_bytes())
    # Native workers and the managed local director must sit beside the
    # executable so the engine discovers them without a separate service.
    for name, mode in (('tompouce-v8-worker', 0o755), ('icudtl.dat', 0o644),
                       ('tompouce-director', 0o755), ('tompouce-directorctl', 0o755)):
        artifact = build / name
        if artifact.is_file():
            atomic_bytes(application / name, artifact.read_bytes(), mode)
    v8_licenses = Path('/usr/share/licenses/libv8')
    if v8_licenses.is_dir():
        for license_file in sorted(v8_licenses.iterdir()):
            if license_file.is_file():
                atomic_bytes(application / 'licenses' / 'libv8' / license_file.name,
                             license_file.read_bytes(), 0o644)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--prefix', type=Path, default=Path.home() / '.local', help='installation prefix (default: ~/.local)')
    banks = parser.add_mutually_exclusive_group()
    banks.add_argument('--all-banks', dest='all_banks', action='store_true', help='install all REPL catalogs and GM variants (default; about 3 GiB)')
    banks.add_argument('--core-banks', dest='all_banks', action='store_false', help='smaller install without VCSL, mridangam or additional GM variants')
    parser.set_defaults(all_banks=True)
    parser.add_argument('--skip-deps', action='store_true', help='use already installed system build dependencies')
    parser.add_argument('--skip-banks', action='store_true', help='build/install without downloading banks')
    parser.add_argument('--no-browser', action='store_true', help='do not install Chromium')
    parser.add_argument('--csound-prefix', type=Path, help='reuse an existing Csound 7 installation')
    parser.add_argument('--director', action='store_true', help='install the collab director server instead of the engine (see docs/hosting.md section 4)')
    parser.add_argument('--listen', default='127.0.0.1:7420', help='director listen address baked into the service files (default: 127.0.0.1:7420)')
    parser.add_argument('--state-dir', type=Path, help='director state directory (default: <prefix>/var/tompouce-director)')
    parser.add_argument('--service', default='auto', choices=('auto', 'systemd', 'systemd-user', 'openbsd', 'freebsd', 'sysv', 'none'),
                        help='service file to install (default: auto by platform; never enabled automatically)')
    parser.add_argument('--service-user', help='dedicated service account for BSD rc and SysV (default: _tompouce-director on BSD, tompouce-director on Linux)')
    parser.add_argument('--lobby', action='append', default=[],
                        help='public lobby as NAME=ID or bare ID (repeatable, max 8; baked into the service files, see docs/hosting.md section 4)')
    parser.add_argument('--lobby-idle', type=int, default=300, help='lobby empty-room reset timeout in seconds (default: 300, range 60..86400)')
    parser.add_argument('--admin-socket', default=None, help='operator Unix socket for tompouce-directorctl (default: <state-dir>/admin.sock; baked into the service files, see docs/hosting.md section 10)')
    parser.add_argument('--config', type=Path, default=None, help='director key=value settings file baked into the service flags (must already exist; see docs/hosting.md section 4)')
    parser.add_argument('--trust-proxy', action='store_true', help='honor X-ClientIP/X-Forwarded-For from a loopback reverse proxy for per-prefix PoW/creation quotas (requires a loopback --listen; see docs/hosting.md section 9)')
    parser.add_argument('--xxd', type=Path, help='xxd binary for asset embedding (default: first xxd on PATH; only "xxd -i -n SYMBOL" is used, so a minimal shim suffices)')
    parser.add_argument('--lws-prefix', type=Path, help='prefix of a hand-built libwebsockets >= 4.5.8 (adds <prefix>/lib/pkgconfig to PKG_CONFIG_PATH and CMAKE_PREFIX_PATH)')
    parser.add_argument('--jobs', type=int, default=min(os.cpu_count() or 2, 4), help='parallel build/download jobs, 1..16')
    parser.add_argument('--dry-run', action='store_true', help='print the plan without changes or downloads')
    args = parser.parse_args(argv)
    if sys.version_info < (3, 10):
        parser.error('Python 3.10 or newer is required')
    if args.director:
        if platform.system() not in ('Linux', 'OpenBSD', 'FreeBSD') or platform.machine() not in ('x86_64', 'amd64', 'aarch64', 'arm64'):
            parser.error('director installs support Linux, OpenBSD and FreeBSD on x86_64 or arm64')
    elif platform.system() != 'Linux' or platform.machine() not in ('x86_64', 'amd64'):
        parser.error('this installer requires Linux x86_64 (pinned Csound 7 distribution)')
    if not 1 <= args.jobs <= 16:
        parser.error('--jobs must be 1..16')
    prefix = args.prefix.expanduser().absolute()
    if not re.fullmatch(r'/[A-Za-z0-9_./-]+', str(prefix)) or '..' in prefix.parts:
        parser.error('use an absolute prefix without spaces, shell metacharacters or .. (private dependency build path limitation)')
    if args.director:
        return run_director(args, parser, prefix)
    application = prefix / 'lib/tompouce'
    family, release = distro() if not args.skip_deps else (None, {})
    csound = (args.csound_prefix.expanduser().absolute() if args.csound_prefix else application / 'deps/csound7')
    if not re.fullmatch(r'/[A-Za-z0-9_./-]+', str(csound)) or '..' in csound.parts:
        parser.error('unsafe Csound prefix')
    lock = json.loads((SOURCE / 'scripts/banks.lock.json').read_text())
    print(f'Install location: {application}\nCommand: {prefix / "bin/tompouce"}', flush=True)
    print('Banks: ' + ('skipped (--skip-banks)' if args.skip_banks else 'all REPL catalogs + GM variants (~3 GiB)' if args.all_banks else 'core drums, piano, drum machines, wavetables and first GM fonts (~473 MiB)'))
    if family:
        print('System packages: ' + ' '.join(dependency_command(family, release, not args.no_browser)))
    if args.dry_run:
        print('Plan: dependencies → private Csound 7 → compatible tree-sitter → isolated CMake/Ninja build → pinned banks + licenses → install → MCP smoke check')
        for item in lock['catalogs']:
            if not args.skip_banks and (item['profile'] == 'core' or args.all_banks):
                print('  bank: ' + item['name'])
        if not args.skip_banks:
            print('  bank: gm webaudiofont packs')
        return 0
    launcher = prefix / 'bin/tompouce'
    if launcher.exists() and not launcher.is_symlink():
        raise ValueError(f'{launcher} already exists as a regular file; move it before installing')
    required = ['CMakeLists.txt', 'cmake/Embed.cmake', 'strudeltutor.json', 'src/main.c', 'thirdparty/quickjs/quickjs.c', 'js/dist/runtime.js', 'js/dist/completions.h', 'tests/test_install_runtime.c']
    required += [relative for relative in RUNTIME_FILES if relative != 'tompouce']
    for relative in required:
        if not (SOURCE / relative).is_file():
            raise ValueError(f'missing distribution file: {relative}; use the complete project tree')
    directory(application)
    guard_fd = os.open(application / '.install.lock',os.O_WRONLY | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC,0o600)
    with os.fdopen(guard_fd,'a') as guard:
        fcntl.flock(guard, fcntl.LOCK_EX | fcntl.LOCK_NB)
        if family:
            privilege = [] if os.geteuid() == 0 else ['sudo']
            if privilege and not shutil.which('sudo'):
                raise ValueError('sudo is needed to install system packages; alternatively install them as root and use --skip-deps')
            if family == 'debian':
                run(privilege + ['apt-get', 'update'])
            run(privilege + dependency_command(family, release, not args.no_browser))
        run(['pkg-config', '--atleast-version=3.0.9', 'notcurses-core'])
        run(['pkg-config', '--exists', 'notcurses-core', 'portaudio-2.0', 'libcurl', 'libcjson', 'alsa'])
        if args.csound_prefix:
            header = csound / 'include/csound/version.h'
            if not header.is_file() or not re.search(r'#define\s+CS_VERSION\s+7\b', header.read_text()):
                raise ValueError('--csound-prefix must contain Csound 7 headers and libraries')
        elif not all((csound / name).is_file() for name in ('.tompouce-beta18', 'include/csound/version.h', 'lib/libcsound64.so')):
            directory(csound)
            run(['bash', SOURCE / 'scripts/install-csound7.sh', csound])
            atomic_bytes(csound / '.tompouce-beta18', b'7.0.0-beta.18\n')
        environment = os.environ.copy()
        tree = application / 'deps/tree-sitter'
        version = subprocess.run(['pkg-config', '--modversion', 'tree-sitter'], capture_output=True, text=True)
        match = re.match(r'(\d+)\.(\d+)', version.stdout)
        needs_tree = version.returncode != 0 or not match or tuple(map(int, match.groups())) < (0, 25)
        if needs_tree:
            if not all((tree / name).is_file() for name in ('include/tree_sitter/api.h', 'lib/libtree-sitter.so', 'lib/pkgconfig/tree-sitter.pc', 'LICENSE')):
                install_tree_sitter(tree,args.jobs)
            environment['PKG_CONFIG_PATH'] = str(tree / 'lib/pkgconfig') + os.pathsep + environment.get('PKG_CONFIG_PATH', '')
        with tempfile.TemporaryDirectory(prefix='tompouce-build-') as temporary:
            build = Path(temporary)
            # Each installation has a new source root. Normalize compiler paths
            # within it so unchanged sources can reuse the user's ccache.
            environment.setdefault('CCACHE_BASEDIR', str(build))
            for name in STAGED_FILES:
                shutil.copy2(SOURCE / name, build / name)
            ignore = shutil.ignore_patterns('*.o', '*.d', '*.inc', 'node_modules', '__pycache__', '.git')
            for relative in ('cmake', 'src', 'include', 'thirdparty', 'js/dist', 'web', 'web-collab', 'director'):
                shutil.copytree(SOURCE / relative, build / relative, ignore=ignore)
            directory(build / 'tests')
            shutil.copy2(SOURCE / 'tests/test_install_runtime.c',build / 'tests/test_install_runtime.c')
            binary_dir = build / 'build'
            command = ['cmake', '-S', str(build), '-B', str(binary_dir), '-G', 'Ninja',
                       '-DCMAKE_BUILD_TYPE=Release', '-DBUILD_TESTING=OFF',
                       '-DWITH_DIRECTOR=ON', f'-DCSOUND_PREFIX={csound}']
            if needs_tree:
                command.append(f'-DTREE_SITTER_PREFIX={tree}')
            # When a pinned libv8 is discoverable, build the native query worker
            # so it becomes the default backend for this installation.
            have_v8 = False
            try:
                have_v8 = subprocess.run(['pkg-config', '--exists', 'v8'],
                    capture_output=True, env=environment).returncode == 0
            except FileNotFoundError:
                pass
            if have_v8:
                command.append('-DWITH_V8=ON')
            run(command, cwd=build, env=environment)
            targets = ['tompouce', 'test_install_runtime',
                       'tompouce-director', 'tompouce-directorctl']
            if have_v8:
                targets.append('tompouce-v8-worker')
            run(['cmake', '--build', binary_dir, '--parallel', str(args.jobs),
                 '--target', *targets], cwd=build, env=environment)
            if not args.skip_banks:
                available = shutil.disk_usage(application).free
                minimum = (128 * 1024 ** 2 if (application / 'assets/banks/.install-receipt.json').exists()
                           else (4 if args.all_banks else 1) * 1024 ** 3)
                if available < minimum:
                    raise ValueError('not enough free disk space for the selected sound banks')
                BankInstaller(application / 'assets/banks',args.jobs).install(lock,args.all_banks)
                install_gm_webaudiofont(application / 'assets/banks',args.jobs,args.all_banks)
            check_home = directory(build / 'check-home')
            check_env = dict(environment, HOME=str(check_home), XDG_CONFIG_HOME=str(check_home), XDG_CACHE_HOME=str(check_home),
                             TOMPOUCE_BANKS=str(application / 'assets/banks'), https_proxy='http://127.0.0.1:9',
                             HTTP_PROXY='http://127.0.0.1:9', ALL_PROXY='http://127.0.0.1:9', NO_PROXY='', no_proxy='')
            run([binary_dir / 'tests/test_install_runtime'] + (['--no-banks'] if args.skip_banks else []),cwd=build,env=check_env)
            # copy_runtime reads every allowlisted runtime file from the build
            # tree; stage all of them, not just the scripts.
            for relative in RUNTIME_FILES:
                if relative == 'tompouce':
                    continue
                source = SOURCE / relative
                if source.is_file():
                    destination = build / relative
                    directory(destination.parent)
                    shutil.copy2(source, destination)
            for artifact_name in ('tompouce-v8-worker', 'icudtl.dat',
                                  'tompouce-director', 'tompouce-directorctl'):
                artifact = binary_dir / artifact_name
                if artifact.is_file():
                    shutil.copy2(artifact, build / artifact_name)
            copy_runtime(build,application,binary_dir / 'tompouce')
        bin_dir = directory(prefix / 'bin')
        launcher = bin_dir / 'tompouce'
        if launcher.exists() and not launcher.is_symlink():
            raise ValueError(f'{launcher} already exists as a regular file; move it before installing')
        temporary_link = bin_dir / ('.tompouce-' + secrets.token_hex(8))
        try:
            temporary_link.symlink_to(application / 'tompouce')
            os.replace(temporary_link,launcher)
        finally:
            temporary_link.unlink(missing_ok=True)
        register_join_scheme(prefix,launcher)
        requests = [{'jsonrpc': '2.0', 'id': 1, 'method': 'initialize', 'params': {}}]
        if not args.skip_banks:
            for number, category, query in [(2, 'samples', 'piano'), (3, 'drum-machines', 'RolandTR909_sd')]:
                requests.append({'jsonrpc': '2.0', 'id': number, 'method': 'tools/call', 'params': {
                    'name': 'music_sounds', 'arguments': {'category': category, 'query': query, 'limit': 1}}})
        with tempfile.TemporaryDirectory(prefix='tompouce-smoke-') as smoke_root:
            smoke_env = dict(os.environ, HOME=smoke_root, XDG_CONFIG_HOME=smoke_root, XDG_CACHE_HOME=smoke_root,
                             TOMPOUCE_BANKS=str(application / 'assets/banks'))
            smoke = subprocess.run([application / 'tompouce', '--mcp'],
                input=''.join(json.dumps(request)+'\n' for request in requests), capture_output=True,
                text=True, timeout=30, cwd=smoke_root, env=smoke_env)
            director = subprocess.run([application / 'tompouce-director', '--version'],
                capture_output=True, text=True, timeout=10, cwd=smoke_root, env=smoke_env)
            if director.returncode:
                raise ValueError('installed local director failed its startup check: ' + director.stderr[-1000:])
        replies = {reply.get('id'): reply for reply in map(json.loads, smoke.stdout.splitlines())}
        if smoke.returncode or replies.get(1, {}).get('result', {}).get('serverInfo', {}).get('name') != 'tompouce':
            raise ValueError('installed engine failed its MCP startup check: ' + smoke.stderr[-1000:])
        if not args.skip_banks:
            for number in (2, 3):
                result = replies.get(number, {}).get('result', {})
                if result.get('isError') or not result.get('content') or not json.loads(result['content'][0]['text']).get('items'):
                    raise ValueError('installed piano/drum-machine catalog failed its startup check')
    label = 'Installed (sound banks skipped)' if args.skip_banks else 'Ready'
    print(f'\n{label}: {launcher}\nCompanion: press F2, enter /companion, then Enter.\nExamples: {application / "examples"}')
    if str(prefix / 'bin') not in os.environ.get('PATH', '').split(os.pathsep):
        print(f'Your PATH does not include {prefix / "bin"}; use the absolute command above.')
    return 0


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f'Installation failed: {error}\nFix the issue and run the same command again; verified downloads are reused.', file=sys.stderr)
        raise SystemExit(1)
