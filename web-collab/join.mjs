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
/* Bare /j/<room> links carry no fragment. If the room is a public lobby,
   there is no code to redeem: show the lobby panel instead of the code
   form. Returns true when it handled the page. */
async function renderLobby(dl, status) {
  const match = /^\/j\/([a-z0-9-]+)$/.exec(location.pathname);
  if (!match) return false;
  let entries;
  try {
    const reply = await fetch('/v1/lobbies', {cache: 'no-store'});
    if (!reply.ok) return false;
    entries = (await reply.json()).lobbies;
    if (!Array.isArray(entries)) return false;
  } catch {
    return false;
  }
  const lobby = entries.find((entry) => entry && entry.room === match[1] &&
    typeof entry.name === 'string' && entry.name);
  if (!lobby) return false;
  const form = document.getElementById('code-form');
  if (form) form.hidden = true;
  add(dl, 'Lobby', lobby.name);
  add(dl, 'Room', lobby.room);
  add(dl, 'Warning', 'public: not encrypted, resets when empty 5 min');
  const button = document.getElementById('copy');
  const qrButton = document.getElementById('show-qr');
  const canvas = document.getElementById('qr');
  const url = location.href;
  window.__joinLobby = { name: lobby.name, room: lobby.room, url };
  if (button) {
    button.disabled = false;
    button.textContent = 'Copy lobby link';
    button.addEventListener('click', async () => {
      try {
        await navigator.clipboard.writeText(url);
        status.textContent = 'Lobby link copied.';
      } catch {
        status.textContent = 'Copy failed; select the link manually.';
      }
    });
  }
  if (qrButton && canvas && window.__jamQrRender) {
    qrButton.disabled = false;
    qrButton.addEventListener('click', () => {
      const rendered = window.__jamQrRender(canvas, url);
      if (!rendered) {
        status.textContent = 'Could not render the QR code.';
        return;
      }
      canvas.hidden = false;
      status.textContent = `QR ready (${rendered.moduleCount} modules).`;
    });
  }
  status.textContent = `Public lobby “${lobby.name}”: not encrypted, ` +
    'resets after 5 min idle when empty. Terminal join ships with the ' +
    'lobby client update; until then, share this link.';
  return true;
}
async function render() {
  const dl = document.getElementById('details');
  const status = document.getElementById('status');
  window.__joinReady = true;
  if (!location.hash) {
    // No fragment: either the join-with-code form (handled by code.mjs)
    // or a bare public-lobby link, which has no code to redeem.
    if (await renderLobby(dl, status)) return;
    return;
  }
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
