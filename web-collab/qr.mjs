/* QR rendering for the invite landing page (docs/multiplayer.md §6.4).
   Uses the pinned MIT qrcode-generator package; the payload is the same
   tompouce:// hand-off link shown by the page, so no third-party service
   ever sees the invite secret. Drawing is local and bounded. */
import qrcode from 'qrcode-generator';

/* Build the module matrix for text without touching a canvas. Shared by
   the web page and the terminal QR helper (stdin, no argv secrets). */
export function qrMatrix(text) {
  if (!text || text.length > 2048) return null;
  const qr = qrcode(0, 'M');
  qr.addData(text);
  qr.make();
  const count = qr.getModuleCount();
  const matrix = [];
  for (let row = 0; row < count; row++) {
    const line = [];
    for (let column = 0; column < count; column++)
      line.push(qr.isDark(row, column) ? 1 : 0);
    matrix.push(line);
  }
  return matrix;
}
export function renderQr(canvas, text, maximum = 512) {
  const matrix = qrMatrix(text);
  if (!matrix) return null;
  const count = matrix.length;
  const quiet = 4;
  const total = count + quiet * 2;
  const scale = Math.max(1, Math.floor(maximum / total));
  const size = total * scale;
  canvas.width = size;
  canvas.height = size;
  const context = canvas.getContext('2d');
  context.fillStyle = '#ffffff';
  context.fillRect(0, 0, size, size);
  context.fillStyle = '#000000';
  for (let row = 0; row < count; row++)
    for (let column = 0; column < count; column++)
      if (matrix[row][column])
        context.fillRect((column + quiet) * scale, (row + quiet) * scale,
          scale, scale);
  return { moduleCount: count, size, matrix };
}
/* Exposed for the landing page: both bundles are same-origin and SRI
   checked, and the QR encoder is only loaded by this page. */
if (typeof window !== 'undefined') window.__jamQrRender = renderQr;
