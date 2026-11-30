/* Build the static web-collab site and its SRI manifest. The join landing
   stays tiny (no crypto library); create/owner pages bundle the pinned
   libsodium-wrappers-sumo so seed -> Ed25519 keypair derivation matches
   the C client exactly. Dist and licenses are committed. */
import { build } from 'esbuild';
import { mkdir, readFile, writeFile } from 'node:fs/promises';
import { createHash } from 'node:crypto';

const pages = { 'join.html': 'JOIN', 'create.html': 'CREATE',
  'owner.html': 'OWNER' };
const bundles = { 'join.mjs': 'join.js', 'qr.mjs': 'qr.js',
  'code.mjs': 'code.js', 'create.mjs': 'create.js', 'owner.mjs': 'owner.js' };
await mkdir('dist', { recursive: true });
const sri = (bytes) => `sha384-${createHash('sha384').update(bytes).digest('base64')}`;
const files = {};
for (const [entry, output] of Object.entries(bundles)) {
  await build({ entryPoints: [entry], bundle: true, format: 'esm',
    platform: 'browser', target: 'es2022', minify: true,
    legalComments: 'inline', outfile: `dist/${output}` });
  const bytes = await readFile(`dist/${output}`);
  files[output] = { path: `/j/dist/${output}`, integrity: sri(bytes),
    bytes: bytes.length };
}
{
  const bytes = await readFile('join.css');
  await writeFile('dist/join.css', bytes);
  files['join.css'] = { path: '/j/dist/join.css', integrity: sri(bytes),
    bytes: bytes.length };
}
for (const [name, tag] of Object.entries(pages)) {
  const bytes = await readFile(name);
  const script = files[bundles[name.replace('.html', '.mjs')]].integrity;
  const values = [['SRI_JOIN_CSS', files['join.css'].integrity],
    [`SRI_${tag}_MJS`, script]];
  if (name === 'join.html') {
    values.push(['SRI_QR_MJS', files['qr.js'].integrity]);
    values.push(['SRI_CODE_MJS', files['code.js'].integrity]);
  }
  let html = bytes.toString('utf8');
  for (const [placeholder, value] of values) {
    if (!html.includes(placeholder))
      throw new Error(`${name}: missing ${placeholder}`);
    html = html.replace(placeholder, value);
  }
  if (html.includes('SRI_')) throw new Error(`${name}: unresolved SRI`);
  const output = Buffer.from(html);
  await writeFile(`dist/${name}`, output);
  files[name] = { path: `/j/dist/${name}`, integrity: sri(output),
    bytes: output.length };
}
const lock = JSON.parse(await readFile('package-lock.json', 'utf8'));
const notices = [];
for (const directory of Object.keys(lock.packages).sort()) {
  if (!directory) continue;
  let pkg;
  try { pkg = JSON.parse(await readFile(`${directory}/package.json`, 'utf8')); }
  catch (error) { if (error.code === 'ENOENT') continue; throw error; }
  let license = '';
  for (const name of ['LICENSE', 'LICENSE.md', 'LICENSE.txt']) {
    try { license = await readFile(`node_modules/${pkg.name}/${name}`, 'utf8'); break; }
    catch (error) { if (error.code !== 'ENOENT') throw error; }
  }
  notices.push(`${pkg.name} ${pkg.version}\nLicense: ${JSON.stringify(pkg.license)}\n${license}`);
}
await writeFile('dist/licenses.txt', notices.join('\n\n----------------------------------------\n\n'));
files['licenses.txt'] = { path: '/j/dist/licenses.txt',
  integrity: sri(await readFile('dist/licenses.txt')),
  bytes: (await readFile('dist/licenses.txt')).length };
await writeFile('dist/manifest.json', JSON.stringify({ version: 1, files },
  null, 2) + '\n');
console.log(`web-collab: ${Object.keys(files).length} assets, SRI manifest written`);
