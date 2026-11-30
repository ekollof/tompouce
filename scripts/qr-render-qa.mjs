/* Hermetic terminal-QR check: the helper reads the link on stdin (never
   argv) and its half-block output must match the pinned web encoder. */
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { qrMatrix } from '../web-collab/dist/qr.js';

const link='tompouce://join/127.0.0.1:7420/j/mfrggzdfmztwq2lknnwg23tpoa#v=1&o=A&n=B&i=C&k=D&e=1';
const matrix=qrMatrix(link);
assert.ok(matrix && matrix.length>=21);
const child=spawn('node',['scripts/qr-render.mjs'],{stdio:['pipe','pipe','inherit']});
let out='';
child.stdout.on('data',(chunk)=>{ out+=chunk; });
child.stdin.end(link);
const code=await new Promise((resolve)=>child.on('close',resolve));
assert.equal(code,0);
const lines=out.split('\n').filter((line)=>line.length);
const quiet=2;
const rows=matrix.length+quiet*2;
assert.equal(lines.length,Math.ceil(rows/2));
const glyph=(top,bottom)=>top&&bottom?'█':top?'▀':bottom?'▄':' ';
for (let row=-quiet;row<matrix.length+quiet;row+=2) {
  const line=lines[Math.floor((row+quiet)/2)];
  for (let column=-quiet;column<matrix.length+quiet;column++) {
    const dark=(r,c)=>r>=0 && r<matrix.length && c>=0 &&
      c<matrix.length && matrix[r][c];
    assert.equal(line[column+quiet],glyph(dark(row,column),
      dark(row+1,column)),`module ${row},${column}`);
  }
}
// Overlong input is refused before any output.
const bad=spawn('node',['scripts/qr-render.mjs'],{stdio:['pipe','pipe','ignore']});
bad.stdin.end('x'.repeat(2049));
assert.notEqual(await new Promise((resolve)=>bad.on('close',resolve)),0);
console.log(`terminal qr ok (${matrix.length} modules, stdin only)`);
