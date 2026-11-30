/* Terminal QR renderer for /collab invite --qr. The invite link arrives on
   stdin (never argv, logs or the environment); this process prints only a
   module matrix as half-block characters. Uses the same pinned, SRI-checked
   encoder bundle as the web landing page. */
import { qrMatrix } from '../web-collab/dist/qr.js';

const chunks=[];
let length=0;
for await (const chunk of process.stdin) {
  length+=chunk.length;
  if (length>2048) process.exit(1);
  chunks.push(chunk);
}
const link=Buffer.concat(chunks).toString('utf8');
if (!link || /\s/.test(link)) process.exit(1);
const matrix=qrMatrix(link);
if (!matrix) process.exit(1);
const quiet=2;
for (let row=-quiet;row<matrix.length+quiet;row+=2) {
  let line='';
  for (let column=-quiet;column<matrix.length+quiet;column++) {
    const top=row>=0 && row<matrix.length && column>=0 &&
      column<matrix.length && matrix[row][column];
    const bottom=row+1>=0 && row+1<matrix.length && column>=0 &&
      column<matrix.length && matrix[row+1][column];
    line += top && bottom ? '█' : top ? '▀' : bottom ? '▄' : ' ';
  }
  console.log(line);
}
