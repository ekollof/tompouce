/* Build the static web-collab site and its SRI manifest. No third-party
   dependencies: the join landing page deliberately has no crypto library
   or framework. Dist is committed so a self-hosted director can embed it
   without a build step. */
import { mkdir, readFile, writeFile } from 'node:fs/promises';
import { createHash } from 'node:crypto';

const source = ['join.html', 'join.css', 'join.mjs'];
await mkdir('dist', { recursive: true });
const files = {};
for (const name of source.filter((name) => name !== 'join.html')) {
  const bytes = await readFile(name);
  await writeFile(`dist/${name}`, bytes);
  files[name] = { path: `/j/dist/${name}`,
    integrity: `sha384-${createHash('sha384').update(bytes).digest('base64')}`,
    bytes: bytes.length };
}
{
  const bytes = await readFile('join.html');
  const html = bytes.toString('utf8')
    .replace('SRI_JOIN_CSS', files['join.css'].integrity)
    .replace('SRI_JOIN_MJS', files['join.mjs'].integrity);
  if (html.includes('SRI_JOIN_')) throw new Error('unresolved SRI placeholder');
  const output = Buffer.from(html);
  await writeFile('dist/join.html', output);
  files['join.html'] = { path: '/j/dist/join.html',
    integrity: `sha384-${createHash('sha384').update(output).digest('base64')}`,
    bytes: output.length };
}
await writeFile('dist/manifest.json', JSON.stringify({ version: 1, files },
  null, 2) + '\n');
console.log(`web-collab: ${source.length} assets, SRI manifest written`);
