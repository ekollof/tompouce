/* Invite landing page (docs/multiplayer.md §6.4). No crypto library, no
   network requests: parse the fragment, show a non-secret summary, and
   build the tompouce:// hand-off. Secrets never enter page text or any
   request. */
import { parseLink, ownerFingerprint } from './join-lib.mjs';

function add(dl, key, value) {
  const dt = document.createElement('dt');
  dt.textContent = key;
  const dd = document.createElement('dd');
  dd.textContent = value;
  dl.append(dt, dd);
}
async function render() {
  const dl = document.getElementById('details');
  const status = document.getElementById('status');
  window.__joinReady = true;
  if (!location.hash) return; // join-with-code form is handled by code.mjs
  const button = document.getElementById('copy');
  const qrButton = document.getElementById('show-qr');
  const canvas = document.getElementById('qr');
  let link;
  try { link = parseLink(location.href); }
  catch (error) {
    status.textContent = `Refused: ${error.message}`;
    return;
  }
  const fingerprint = await ownerFingerprint(link);
  add(dl, 'Host', link.authority);
  add(dl, 'Room', link.room);
  add(dl, 'Owner', fingerprint ?? 'fingerprint unavailable in this browser');
  add(dl, 'Link', link.kind === 'owner' ? 'owner link' :
    'invite (role verified after admission)');
  const native = `tompouce://join/${link.authority}${link.path}#${link.raw}`;
  window.__join = { host: link.host, port: link.port, room: link.room,
    kind: link.kind, fingerprint, nativeLink: native };
  button.disabled = false;
  button.addEventListener('click', async () => {
    try {
      await navigator.clipboard.writeText(native);
      status.textContent = 'Native link copied.';
    } catch (error) {
      status.textContent = 'Copy failed; select the link manually.';
    }
  });
  if (qrButton && canvas && window.__jamQrRender) {
    qrButton.disabled = false;
    qrButton.addEventListener('click', () => {
      const rendered = window.__jamQrRender(canvas, native);
      if (!rendered) {
        status.textContent = 'Could not render the QR code.';
        return;
      }
      canvas.hidden = false;
      window.__qr = { moduleCount: rendered.moduleCount,
        size: rendered.size, matrix: rendered.matrix };
      status.textContent = `QR ready (${rendered.moduleCount} modules).`;
    });
  }
}
render();
