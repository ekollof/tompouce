"""Installer plans and confined/resumable downloads; no system packages changed."""
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import re
import subprocess
import tempfile
import tarfile
import unittest
from unittest.mock import patch
import wave

spec = importlib.util.spec_from_file_location('tompouce_install', Path(__file__).resolve().parents[1] / 'scripts/install.py')
installer = importlib.util.module_from_spec(spec)
spec.loader.exec_module(installer)


def wav():
    data = io.BytesIO()
    with wave.open(data, 'wb') as file:
        file.setnchannels(1); file.setsampwidth(2); file.setframerate(44100)
        file.writeframes(b'\0\0' * 32)
    return data.getvalue()


class InstallerTest(unittest.TestCase):
    def test_configure_inputs_are_staged(self):
        root = Path(__file__).resolve().parents[1]
        for name in installer.STAGED_FILES:
            self.assertTrue((root / name).is_file(), name)
        cmake = (root / 'CMakeLists.txt').read_text()
        for name in re.findall(r'configure_file\(\s*([A-Za-z0-9_.-]+)\s+', cmake):
            self.assertIn(name, installer.STAGED_FILES)

    def test_hydra_runtime_assets_are_copied(self):
        for name in ('web/hydra.html', 'web/hydra.js', 'web/dist/patterns.js'):
            self.assertIn(name, installer.RUNTIME_FILES)

    def test_out_of_tree_runtime_copy(self):
        self.assertIn('scripts/qr-render.mjs', installer.RUNTIME_FILES)
        self.assertIn('web-collab/dist/qr.js', installer.RUNTIME_FILES)
        self.assertIn('web-collab/dist/licenses.txt', installer.RUNTIME_FILES)
        with tempfile.TemporaryDirectory() as root:
            source, application = Path(root) / 'source', Path(root) / 'installed'
            for relative in installer.RUNTIME_FILES:
                path = source / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b'old binary' if relative == 'tompouce' else relative.encode())
            binary = source / 'build/tompouce'
            binary.parent.mkdir()
            binary.write_bytes(b'new binary')
            (source / 'tompouce-director').write_bytes(b'new director')
            (source / 'tompouce-directorctl').write_bytes(b'new directorctl')
            (source / 'private-config.json').write_text('private data')
            installer.copy_runtime(source, application, binary)
            self.assertEqual((application / 'tompouce').read_bytes(), b'new binary')
            self.assertTrue((application / 'tompouce').stat().st_mode & 0o111)
            self.assertEqual((application / 'tompouce-director').read_bytes(), b'new director')
            self.assertTrue((application / 'tompouce-director').stat().st_mode & 0o111)
            self.assertEqual((application / 'tompouce-directorctl').read_bytes(), b'new directorctl')
            self.assertEqual((application / 'NOTICE').read_text(), 'NOTICE')
            self.assertFalse((application / 'build').exists())
            self.assertFalse((application / 'private-config.json').exists())

    def test_join_scheme_registration(self):
        with tempfile.TemporaryDirectory() as root:
            prefix = Path(root) / 'local'
            launcher = prefix / 'bin/tompouce'
            launcher.parent.mkdir(parents=True)
            with patch.object(installer.shutil, 'which', return_value=None):
                installer.register_join_scheme(prefix, launcher)
            desktop = (prefix / 'share/applications/tompouce.desktop').read_text()
            self.assertIn(f'Exec={launcher} --join %u', desktop)
            self.assertIn('MimeType=x-scheme-handler/tompouce;', desktop)
            self.assertNotIn('Terminal=false', desktop)
            definition = (prefix / 'share/mime/packages/tompouce.xml').read_text()
            self.assertIn('x-scheme-handler/tompouce', definition)
            self.assertIn('tompouce:*', definition)
            with self.assertRaises(ValueError):
                installer.register_join_scheme(prefix, Path('relative/tompouce'))
            with self.assertRaises(ValueError):
                installer.register_join_scheme(Path('relative'), launcher)

    def test_pinned_archive_members_and_receipts(self):
        data=io.BytesIO()
        with tarfile.open(fileobj=data, mode='w:gz') as archive:
            for name in ('kit-rev/a.wav','kit-rev/unused.wav'):
                payload=wav(); member=tarfile.TarInfo(name); member.size=len(payload)
                archive.addfile(member,io.BytesIO(payload))
        archive_bytes=data.getvalue()
        source={'repo':'owner/kit','commit':'rev','archive_sha256':hashlib.sha256(archive_bytes).hexdigest()}
        with patch.object(installer,'fetch',return_value=archive_bytes):
            files=installer.BankInstaller.archive_contents(source,['a.wav'])
            self.assertEqual(files,{'a.wav':wav()})
            with self.assertRaises(ValueError):
                installer.BankInstaller.archive_contents(source,['missing.wav'])
            with self.assertRaises(ValueError):
                installer.BankInstaller.archive_contents(dict(source,archive_sha256='0'*64),['a.wav'])
        with tempfile.TemporaryDirectory() as root:
            bank=installer.BankInstaller(Path(root),1)
            with patch.object(installer,'fetch',side_effect=AssertionError('unexpected HTTP')):
                bank.batch([('a.wav','https://example.com/a.wav')],files)
                bank.batch([('a.wav','https://example.com/a.wav')],{'a.wav':b''})
            self.assertEqual(json.loads(bank.receipt_path.read_text())['a.wav']['sha256'],hashlib.sha256(wav()).hexdigest())

    def test_archive_links_refused(self):
        data=io.BytesIO()
        with tarfile.open(fileobj=data,mode='w:gz') as archive:
            link=tarfile.TarInfo('kit-rev/a.wav'); link.type=tarfile.SYMTYPE; link.linkname='/etc/passwd'
            archive.addfile(link)
        archive_bytes=data.getvalue()
        source={'repo':'owner/kit','commit':'rev','archive_sha256':hashlib.sha256(archive_bytes).hexdigest()}
        with patch.object(installer,'fetch',return_value=archive_bytes),self.assertRaises(ValueError):
            installer.BankInstaller.archive_contents(source,['a.wav'])
    def test_dry_run_has_no_side_effects(self):
        with tempfile.TemporaryDirectory() as root:
            prefix = Path(root) / 'uncreated'
            result = subprocess.run(['bash', 'install.sh', '--dry-run', '--skip-deps', '--prefix', str(prefix)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('Salamander piano', result.stdout)
            self.assertIn('VCSL', result.stdout)
            self.assertIn('Mridangam', result.stdout)
            self.assertIn('uzu wavetables', result.stdout)
            self.assertIn(str(prefix / 'lib/tompouce'), result.stdout)
            self.assertIn(str(prefix / 'bin/tompouce'), result.stdout)
            self.assertFalse(prefix.exists())

    def test_core_bank_profile_is_explicit(self):
        with tempfile.TemporaryDirectory() as root:
            result = subprocess.run(['bash', 'install.sh', '--dry-run', '--skip-deps',
                                     '--core-banks', '--prefix', root+'/uncreated'],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertNotIn('  bank: VCSL', result.stdout)
            self.assertNotIn('  bank: Mridangam', result.stdout)
            self.assertIn('  bank: uzu wavetables', result.stdout)
            self.assertFalse((Path(root)/'uncreated').exists())

    def test_distro_commands(self):
        for family, package in [('arch', 'notcurses'), ('debian', 'libnotcurses-dev'),
                                ('fedora', 'notcurses-devel')]:
            command = installer.dependency_command(family, {}, False)
            self.assertIn(package, command)
            self.assertIn('cmake', command)
            self.assertIn('ninja' if family == 'arch' else 'ninja-build', command)
            self.assertFalse(any('slang' in item for item in command))
        for identity, family in [('omarchy', 'arch'), ('ubuntu', 'debian'), ('fedora', 'fedora')]:
            with patch.object(installer.platform, 'freedesktop_os_release', return_value={'ID': identity}):
                self.assertEqual(installer.distro()[0], family)
        with patch.object(installer.shutil, 'which', return_value=None):
            self.assertIn('chromium-browser', installer.dependency_command('debian', {'ID': 'ubuntu'}))
            self.assertIn('chromium', installer.dependency_command('debian', {'ID': 'debian'}))
            self.assertNotIn('chromium', installer.dependency_command('arch', {}, False))
        for family, native in [('arch', ['libpipewire', 'libpulse', 'libsamplerate']),
                               ('debian', ['libpipewire-0.3-dev', 'libpulse-dev', 'libsamplerate0-dev']),
                               ('fedora', ['pipewire-devel', 'pulseaudio-libs-devel', 'libsamplerate-devel'])]:
            command = installer.dependency_command(family, {}, False)
            for package in native:
                self.assertIn(package, command)
        for family, packages in [('arch', ['fluidsynth', 'soundfont-fluid']),
                                 ('debian', ['libfluidsynth-dev', 'fluid-soundfont-gm']),
                                 ('fedora', ['fluidsynth-devel', 'fluid-soundfont-gm'])]:
            for package in packages:
                self.assertIn(package, installer.dependency_command(family, {}, False))

    def test_paths_and_links_refused(self):
        for path in ['/etc/passwd', '../escape.wav', '%2e%2e/escape.wav', 'a\\b.wav', 'a\0.wav']:
            with self.assertRaises(ValueError):
                installer.safe_relative(path)
        with tempfile.TemporaryDirectory() as root:
            root = Path(root)
            (root / 'linked').symlink_to(root, target_is_directory=True)
            with self.assertRaises(ValueError):
                installer.directory(root / 'linked' / 'new')
            self.assertFalse((root / 'new').exists())

    def test_verified_download_resume_and_modified_file(self):
        with tempfile.TemporaryDirectory() as root:
            store = installer.BankInstaller(Path(root))
            url = 'https://example.com/pinned.wav'
            with patch.object(installer, 'fetch', return_value=wav()) as download:
                path, record = store.download('kit/kick.wav', url, True)
                store.receipt[path] = record; store.save()
                self.assertEqual(record['sha256'], hashlib.sha256(wav()).hexdigest())
                resumed = installer.BankInstaller(Path(root))
                resumed.download('kit/kick.wav', url, True)
                self.assertEqual(download.call_count, 1)
                (Path(root) / path).write_bytes(b'modified by user')
                with self.assertRaisesRegex(ValueError, 'locally modified'):
                    resumed.download('kit/kick.wav', url, True)

    def test_audio_header_and_unmanaged_file(self):
        with tempfile.TemporaryDirectory() as root:
            store = installer.BankInstaller(Path(root))
            with patch.object(installer, 'fetch', return_value=b'not audio'):
                with self.assertRaises(ValueError):
                    store.download('bad.wav', 'https://example.com/a', True)
            self.assertFalse((Path(root) / 'bad.wav').exists())
            (Path(root) / 'saved.wav').write_bytes(b'user data')
            with patch.object(installer, 'fetch', return_value=wav()):
                with self.assertRaisesRegex(ValueError, 'unmanaged'):
                    store.download('saved.wav', 'https://example.com/a', True)

    def test_catalog_paths_order_and_license_install(self):
        source = {'repo': 'owner/sounds', 'commit': 'a' * 40, 'credits': ['LICENSE']}
        lock = {'sources': {'kit': source}, 'catalogs': [{
            'name': 'test kit', 'profile': 'core', 'manifest_source': 'kit', 'manifest': 'strudel.json',
            'destination': 'kit/strudel.json', 'audio_source': 'kit', 'audio_prefix': 'audio', 'samples': 'kit'}]}
        lock['catalogs'][0].update(alias_prefix='web_', aliases={'one_drum': ['drums', 1]})
        lock['catalogs'].append(dict(lock['catalogs'][0], name='optional kit', profile='all',
                                     destination='optional/strudel.json', samples='optional'))
        manifest = {'_base': 'https://example.com/', 'drums': ['B.wav', 'a%20name.wav'], 'piano': {'C4': ['C4.wav']}}
        def fetched(url, maximum=0):
            if url.endswith('/strudel.json'):
                return json.dumps(manifest).encode()
            if url.startswith('https://api.github.com/'):
                return b'{"tree":[{"type":"blob","path":"LICENSE"}],"truncated":false}'
            if url.endswith('/LICENSE'):
                return b'license text'
            return wav()
        with tempfile.TemporaryDirectory() as root, patch.object(installer, 'fetch', side_effect=fetched):
            installer.BankInstaller(Path(root), 2).install(lock)
            self.assertTrue((Path(root) / 'kit/a name.wav').is_file())
            self.assertEqual(json.loads((Path(root) / 'kit/strudel.json').read_text()), manifest)
            self.assertEqual((Path(root) / 'licenses/kit/LICENSE').read_text(), 'license text')
            self.assertTrue((Path(root) / 'optional/B.wav').is_file())
            aliases = json.loads((Path(root)/'kit/web-repl-aliases.json').read_text())
            self.assertEqual(aliases['web_drums'], manifest['drums'])
            self.assertEqual(aliases['one_drum'], ['a%20name.wav'])
        with tempfile.TemporaryDirectory() as root, patch.object(installer, 'fetch', side_effect=fetched):
            installer.BankInstaller(Path(root), 2).install(lock, all_banks=False)
            self.assertFalse((Path(root) / 'optional').exists())

    def test_gm_webaudiofont_lock_matches_native_table(self):
        """The pinned installer lock and the native first-font table agree (no network)."""
        source = Path(__file__).resolve().parents[1]
        gm_lock = json.loads((source / 'scripts/gm-webaudiofont.lock.json').read_text())
        self.assertEqual(gm_lock.get('version'), 1)
        self.assertTrue(re.fullmatch(r'[0-9a-f]{40}', gm_lock['source']['commit']))
        files = {}
        for pack in gm_lock['packs']:
            self.assertTrue(re.fullmatch(r'gm_[a-z0-9_]+', pack['name']))
            self.assertTrue(re.fullmatch(r'[A-Za-z0-9_-]+_sf2_file\.js', pack['file']))
            self.assertTrue(re.fullmatch(r'[0-9a-f]{64}', pack['sha256']))
            files[pack['name']] = pack['file']
        native = dict(re.findall(r'\{"(gm_[a-z0-9_]+)","([A-Za-z0-9_-]+)"\}',
                                 (source / 'src/gm_synth.c').read_text()))
        self.assertEqual({name: font + '.js' for name, font in native.items()}, files)
        variants = gm_lock['variants']
        header = (source / 'src/gm_variants.h').read_text()
        native_fonts = set(re.findall(r'"([A-Za-z0-9_-]+_sf2_file)"', header, re.IGNORECASE))
        installed_fonts = {pack['file'][:-3] for pack in gm_lock['packs'] + variants}
        self.assertEqual(native_fonts, installed_fonts)
        self.assertEqual(len(installed_fonts), 866)
        for pack in variants:
            self.assertTrue(re.fullmatch(r'[A-Za-z0-9_-]+_sf2_file\.js', pack['file'], re.IGNORECASE))
            self.assertTrue(re.fullmatch(r'[0-9a-f]{64}', pack['sha256']))
            self.assertGreater(pack['bytes'], 0)

    def test_gm_webaudiofont_install_verifies_pins(self):
        pack, license_text = b'pack-bytes', b'license-bytes'
        def fetched(url, maximum=0):
            if url.endswith('/LICENSE'):
                return license_text
            return pack
        with tempfile.TemporaryDirectory() as root, patch.object(installer, 'fetch', side_effect=fetched):
            with patch.object(installer, 'SOURCE', Path(root)):
                lock_path = Path(root) / 'scripts'
                lock_path.mkdir()
                (lock_path / 'gm-webaudiofont.lock.json').write_text(json.dumps({
                    'version': 1,
                    'source': {'repo': 'owner/fonts', 'branch': 'main', 'commit': 'b' * 40, 'license': 'MIT'},
                    'packs': [{'name': 'gm_epiano1', 'file': '0040_X_sf2_file.js',
                               'sha256': hashlib.sha256(pack).hexdigest(), 'bytes': len(pack)}],
                    'variants': [{'name': 'gm_epiano1', 'file': '0041_X_SF2_file.js',
                                  'sha256': hashlib.sha256(pack).hexdigest(), 'bytes': len(pack)}],
                    'license': {'file': 'LICENSE', 'sha256': hashlib.sha256(license_text).hexdigest()}}))
                installer.install_gm_webaudiofont(Path(root) / 'core', 2, all_banks=False)
                self.assertFalse((Path(root) / 'core/gm-webaudiofont/0041_X_SF2_file.js').exists())
                installer.install_gm_webaudiofont(Path(root) / 'banks', 2)
                self.assertEqual((Path(root) / 'banks/gm-webaudiofont/0040_X_sf2_file.js').read_bytes(), pack)
                self.assertEqual((Path(root) / 'banks/gm-webaudiofont/0041_X_SF2_file.js').read_bytes(), pack)
                with patch.object(installer, 'fetch', side_effect=AssertionError('resume fetched a pack')):
                    # The license already has a valid receipt too.
                    installer.install_gm_webaudiofont(Path(root) / 'banks', 2)
                self.assertEqual((Path(root) / 'banks/licenses/webaudiofontdata/LICENSE').read_bytes(), license_text)
                receipt = json.loads((Path(root) / 'banks/.install-receipt.json').read_text())
                self.assertIn('gm-webaudiofont/0040_X_sf2_file.js', receipt)
                # A corrupted pack fails closed against the pinned checksum.
                (Path(root) / 'banks/gm-webaudiofont/0040_X_sf2_file.js').unlink()
                with patch.object(installer, 'fetch', return_value=b'tampered'):
                    with self.assertRaisesRegex(ValueError, 'checksum mismatch'):
                        installer.install_gm_webaudiofont(Path(root) / 'banks', 2)
                self.assertFalse((Path(root) / 'banks/gm-webaudiofont/0040_X_sf2_file.js').exists())
                invalid = json.loads((lock_path/'gm-webaudiofont.lock.json').read_text())
                invalid['variants'][0]['file'] = '../escape_sf2_file.js'
                (lock_path/'gm-webaudiofont.lock.json').write_text(json.dumps(invalid))
                with patch.object(installer, 'fetch', side_effect=AssertionError('invalid variant fetched')):
                    with self.assertRaisesRegex(ValueError, 'invalid gm pack lock entry'):
                        installer.install_gm_webaudiofont(Path(root)/'refused', 2)
                self.assertFalse((Path(root)/'refused').exists())


    def test_director_dry_run_no_side_effects(self):
        with tempfile.TemporaryDirectory() as root:
            prefix = Path(root) / 'uncreated'
            result = subprocess.run(['bash', 'install.sh', '--director', '--dry-run', '--skip-deps', '--prefix', str(prefix)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(str(prefix / 'bin/tompouce-director'), result.stdout)
            self.assertIn('docs/hosting.md', result.stdout)
            self.assertIn('127.0.0.1:7420', result.stdout)
            self.assertFalse(prefix.exists())

    def test_director_overrides_accepted_and_rejected(self):
        with tempfile.TemporaryDirectory() as root:
            lws = Path(root) / 'lws' / 'lib' / 'pkgconfig'
            lws.mkdir(parents=True)
            base = ['bash', 'install.sh', '--director', '--dry-run', '--skip-deps',
                    '--prefix', root + '/uncreated', '--xxd', '/bin/true', '--lws-prefix', str(lws.parent.parent)]
            result = subprocess.run(base, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('xxd override: /bin/true', result.stdout)
            self.assertIn('libwebsockets prefix:', result.stdout)
            bad_xxd = base[:-4] + ['--xxd', root + '/missing-xxd']
            self.assertNotEqual(subprocess.run(bad_xxd, capture_output=True, text=True).returncode, 0)
            bad_lws = base[:-2] + [root]
            self.assertNotEqual(subprocess.run(bad_lws, capture_output=True, text=True).returncode, 0)

    def test_director_rejects_engine_options(self):
        with tempfile.TemporaryDirectory() as root:
            base = ['bash', 'install.sh', '--director', '--dry-run', '--skip-deps', '--prefix', root + '/uncreated']
            for extra in (['--core-banks'], ['--csound-prefix', '/tmp'], ['--listen', 'a b'], ['--service-user', 'bad user!'],
                          ['--lobby-idle', '59'], ['--lobby-idle', '86401'], ['--lobby', 'Bad Name!=aaaaaaaaaaaaaaaaaaaaaaaaaa'],
                          ['--lobby', 'ok=short'], ['--lobby', 'ok=' + 'a' * 25 + 'b'],
                          ['--lobby', 'dup=mbrwwopp2isntkwmqcu6hvzhsm', '--lobby', 'dup=mbrwwopp2isntkwmqcu6hvzhsm']):
                result = subprocess.run(base + extra, capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0, extra)

    def test_director_lobby_parsing(self):
        room = 'mbrwwopp2isntkwmqcu6hvzhsm'
        self.assertEqual(installer.parse_lobbies([]), [])
        self.assertEqual(installer.parse_lobbies([f'tokyo={room}']), [('tokyo', room)])
        self.assertEqual(installer.parse_lobbies([room]), [('lobby-1', room)])
        for bad in ([''], ['='], ['=x'], ['x='], ['Bad Name=' + room], ['-x=' + room],
                    ['ok=short'], ['ok=' + 'a' * 27], ['ok=' + 'a' * 25 + 'b'],
                    ['ok=' + room, 'ok=' + room], ['dup=' + room, 'dup=' + room],
                    ['a=' + room, 'b=' + room], ['a=' + room] * 9):
            with self.assertRaises(ValueError, msg=str(bad)):
                installer.parse_lobbies(bad)
        with tempfile.TemporaryDirectory() as root:
            base = ['bash', 'install.sh', '--director', '--dry-run', '--skip-deps', '--prefix', root + '/uncreated',
                    '--lobby', f'tokyo={room}', '--lobby-idle', '120']
            result = subprocess.run(base, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(f'Lobby: tokyo = {room}', result.stdout)
            self.assertIn('Lobby idle reset: 120s', result.stdout)
            self.assertFalse((Path(root) / 'uncreated').exists())

    def test_director_admin_socket(self):
        room = 'mbrwwopp2isntkwmqcu6hvzhsm'
        state = Path('/var/lib/tompouce-director')
        self.assertEqual(str(installer.parse_admin_socket(None, state)),
                         '/var/lib/tompouce-director/admin.sock')
        self.assertEqual(str(installer.parse_admin_socket('/run/tompouce/admin.sock', state)),
                         '/run/tompouce/admin.sock')
        for bad in ('relative.sock', '/tmp/a b.sock', '/tmp/../x.sock',
                    '/' + 'a' * 120, 'a' * 120):
            with self.assertRaises(ValueError, msg=str(bad)):
                installer.parse_admin_socket(bad, state)
        with tempfile.TemporaryDirectory() as root:
            base = ['bash', 'install.sh', '--director', '--dry-run', '--skip-deps', '--prefix', root + '/uncreated',
                    '--lobby', f'tokyo={room}']
            result = subprocess.run(base, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(f'Admin socket: {root}/uncreated/var/tompouce-director/admin.sock', result.stdout)
            self.assertFalse((Path(root) / 'uncreated').exists())
            for extra in (['--admin-socket', 'relative.sock'], ['--admin-socket', '/tmp/a b.sock'],
                          ['--admin-socket', '/tmp/../x.sock'], ['--admin-socket', '/' + 'a' * 120]):
                result = subprocess.run(base + extra, capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0, extra)

    def test_director_trust_proxy(self):
        for good in ('127.0.0.1:7420', '127.9.9.9:1', 'localhost:7420',
                     '[::1]:7420'):
            self.assertTrue(installer.listen_is_loopback(good), good)
        for bad in ('0.0.0.0:7420', '192.168.1.1:7420', 'example.com:1',
                    '7420', '', None):
            self.assertFalse(installer.listen_is_loopback(bad), bad)
        room = 'mbrwwopp2isntkwmqcu6hvzhsm'
        with tempfile.TemporaryDirectory() as root:
            base = ['bash', 'install.sh', '--director', '--dry-run',
                    '--skip-deps', '--prefix', root + '/uncreated',
                    '--trust-proxy', '--lobby', f'tokyo={room}']
            result = subprocess.run(base, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('trusted loopback proxy headers', result.stdout)
            self.assertFalse((Path(root) / 'uncreated').exists())
            for listen in ('0.0.0.0:7420', '192.168.1.1:7420',
                           'example.com:7420', '7420'):
                result = subprocess.run(base + ['--listen', listen],
                                        capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0, listen)

    def test_director_config_flag(self):
        room = 'mbrwwopp2isntkwmqcu6hvzhsm'
        with tempfile.TemporaryDirectory() as root:
            root = Path(root)
            config = root / 'director.conf'
            config.write_text('room_creation = open-pow\nstore_total_bytes = 0\n')
            base = ['bash', 'install.sh', '--director', '--dry-run',
                    '--skip-deps', '--prefix', str(root / 'uncreated'),
                    '--lobby', f'tokyo={room}']
            result = subprocess.run(base + ['--config', str(config)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(f'Config: {config}', result.stdout)
            self.assertFalse((root / 'uncreated').exists())
            for bad in ('relative.conf', str(root / 'missing.conf'), str(root)):
                result = subprocess.run(base + ['--config', bad],
                                        capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0, bad)

    def test_director_binaries_replace_existing(self):
        with tempfile.TemporaryDirectory() as root:
            root = Path(root)
            built = root / 'built-director'
            built_ctl = root / 'built-ctl'
            built.write_bytes(b'new director')
            built_ctl.write_bytes(b'new client')
            target = root / 'bin' / 'tompouce-director'
            ctl = root / 'bin' / 'tompouce-directorctl'
            target.parent.mkdir()
            target.write_bytes(b'old director')
            ctl.write_bytes(b'old client')
            write = installer.atomic_bytes

            def fail_second(path, data, mode):
                if path.name == ctl.name:
                    raise OSError('fixture write failure')
                write(path, data, mode)

            with patch.object(installer, 'atomic_bytes', side_effect=fail_second):
                with self.assertRaises(OSError):
                    installer.install_director_binaries(target, ctl, built, built_ctl)
            self.assertEqual(target.read_bytes(), b'old director')
            self.assertEqual(ctl.read_bytes(), b'old client')
            installer.install_director_binaries(target, ctl, built, built_ctl)
            self.assertEqual(target.read_bytes(), b'new director')
            self.assertEqual(ctl.read_bytes(), b'new client')
            self.assertEqual(target.stat().st_mode & 0o777, 0o755)
            self.assertEqual(ctl.stat().st_mode & 0o777, 0o755)
            # A linked or non-regular target fails before either write.
            target.unlink()
            target.symlink_to(root / 'elsewhere')
            ctl.write_bytes(b'unchanged')
            with self.assertRaises(ValueError):
                installer.install_director_binaries(target, ctl, built, built_ctl)
            self.assertTrue(target.is_symlink())
            self.assertEqual(ctl.read_bytes(), b'unchanged')
            target.unlink()
            target.mkdir()
            with self.assertRaises(ValueError):
                installer.install_director_binaries(target, ctl, built, built_ctl)
            self.assertTrue(target.is_dir())
            self.assertEqual(ctl.read_bytes(), b'unchanged')

    def test_director_templates_render(self):
        root = Path(__file__).resolve().parents[1] / 'packaging/director'
        mapping = {'@BIN@': '/usr/local/bin/tompouce-director', '@LISTEN@': '127.0.0.1:7420',
                   '@STATE_DIR@': '/var/lib/tompouce-director', '@SERVICE_USER@': 'tompouce-director',
                   '@LOBBY_ARGS@': ' --lobby tokyo=mbrwwopp2isntkwmqcu6hvzhsm --lobby-idle 120',
                   '@ADMIN_ARGS@': ' --admin-socket /var/lib/tompouce-director/admin.sock',
                   '@CONFIG_ARGS@': ' --config /etc/tompouce/director.conf',
                   '@TRUST_PROXY_ARGS@': ' --trust-proxy'}
        for name in installer.DIRECTOR_TEMPLATES:
            text = installer.render_template((root / name).read_text(), mapping)
            self.assertIsNone(re.search(r'@[A-Z_]+@', text), name)
            self.assertIn('127.0.0.1:7420', text, name)
            self.assertIn('/var/lib/tompouce-director', text, name)
        for name, shell in (('tompouce_director.openbsd', '#!/bin/ksh'),
                              ('tompouce_director.freebsd', '#!/bin/sh'),
                              ('tompouce-director.sysv', '#!/bin/sh')):
            self.assertTrue((root / name).read_text().startswith(shell), name)
        for name in ('tompouce-director.service', 'tompouce_director.openbsd'):
            target = name + ('.in' if name.endswith('.service') else '')
            text = installer.render_template((root / target).read_text(), mapping)
            self.assertIn('--lobby tokyo=mbrwwopp2isntkwmqcu6hvzhsm --lobby-idle 120', text, name)
            self.assertIn('--admin-socket /var/lib/tompouce-director/admin.sock', text, name)
            self.assertIn('--config /etc/tompouce/director.conf', text, name)
            self.assertIn('--trust-proxy', text, name)
        self.assertIn('ExecReload=/bin/kill -HUP $MAINPID',
                      installer.render_template((root / 'tompouce-director.service.in').read_text(), mapping))
        self.assertIn('rc_reload=YES', (root / 'tompouce_director.openbsd').read_text())
        with self.assertRaises(ValueError):
            installer.render_template('ExecStart=@BIN@ --x @MISSING@', mapping)

    def test_director_packages_and_distro(self):
        markers = {'arch': 'libwebsockets', 'debian': 'libwebsockets-dev', 'fedora': 'libwebsockets-devel',
                   'openbsd': 'libwebsockets', 'freebsd': 'libwebsockets'}
        for family, marker in markers.items():
            self.assertIn(marker, installer.DIRECTOR_PACKAGES[family])
        for family in ('openbsd', 'freebsd'):
            self.assertIn('bash', installer.DIRECTOR_PACKAGES[family])
        self.assertEqual(installer.dependency_command('openbsd', {}, False, installer.DIRECTOR_PACKAGES)[0], 'pkg_add')
        self.assertEqual(installer.dependency_command('freebsd', {}, False, installer.DIRECTOR_PACKAGES)[:2], ['pkg', 'install'])
        for family in markers:
            command = installer.dependency_command(family, {}, True, installer.DIRECTOR_PACKAGES)
            self.assertFalse(any('chromium' in item for item in command))
        for identity, family in [('openbsd', 'openbsd'), ('freebsd', 'freebsd'), ('ubuntu', 'debian')]:
            with patch.object(installer.platform, 'freedesktop_os_release', return_value={'ID': identity}):
                self.assertEqual(installer.distro()[0], family)

    def test_director_service_kind(self):
        self.assertEqual(installer.director_service_kind('auto', 'Linux'), 'systemd')
        self.assertEqual(installer.director_service_kind('auto', 'OpenBSD'), 'openbsd')
        self.assertEqual(installer.director_service_kind('auto', 'FreeBSD'), 'freebsd')
        self.assertEqual(installer.director_service_kind('sysv', 'Linux'), 'sysv')
        self.assertEqual(installer.director_service_kind('none', 'FreeBSD'), 'none')
        for bad in (['systemd', 'OpenBSD'], ['openbsd', 'Linux'], ['bogus', 'Linux']):
            with self.assertRaises(ValueError):
                installer.director_service_kind(*bad)


if __name__ == '__main__':
    unittest.main()
