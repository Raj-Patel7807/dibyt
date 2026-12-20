// Share page: shows what a link points to and how to download it with the Dibyt agent.
// The token is read from the URL fragment, which the browser never sends to a server.
// All text is set with textContent, so names from the link can never become HTML.
'use strict';

const LOCAL_AGENT = 'http://127.0.0.1:9081/api/v1/status';
const $ = (id) => document.getElementById(id);

function size(bytes) {
  const units = ['bytes', 'KB', 'MB', 'GB', 'TB'];
  let value = bytes;
  let unit = 0;
  while (value >= 1024 && unit < units.length - 1) {
    value /= 1024;
    unit += 1;
  }
  return `${unit === 0 ? value : value.toFixed(1)} ${units[unit]}`;
}

function fail(message) {
  $('intro').hidden = true;
  $('name').textContent = 'This link cannot be used';
  $('error').textContent = message;
  $('error').hidden = false;
}

// Best effort: an answer of any kind from the local API port means an agent runs here.
async function agentRunning() {
  try {
    await fetch(LOCAL_AGENT, { mode: 'no-cors', cache: 'no-store' });
    return true;
  } catch {
    return false;
  }
}

async function main() {
  const token = location.hash.slice(1);
  if (!/^dsh_[A-Za-z0-9_-]{43}$/.test(token)) {
    fail('The link is incomplete. Copy the whole link, including the part after #.');
    return;
  }
  let reply;
  try {
    reply = await fetch('/api/v1/public/shares/lookup', {
      method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ token }),
    });
  } catch {
    fail('Cannot reach the Dibyt cloud. Check your connection and try again.');
    return;
  }
  const body = await reply.json().catch(() => ({}));
  if (!reply.ok) {
    fail(body.error?.message ?? 'This link is not valid.');
    return;
  }

  const { collection, source, share } = body;
  $('name').textContent = collection.name;
  $('summary').textContent = `${collection.file_count} ${collection.file_count === 1 ? 'file' : 'files'}, ${size(collection.total_bytes)}` +
    (collection.version ? `, version ${collection.version}` : '');
  const sourceText = $('source');
  if (source.online) {
    sourceText.textContent = `Shared from "${source.device_name}", which is online now.`;
  } else {
    sourceText.className = 'offline';
    sourceText.textContent = `Shared from "${source.device_name}", which is offline` +
      (source.last_seen_at ? ` (last seen ${new Date(source.last_seen_at).toLocaleString()})` : '') +
      '. The files can be downloaded only while it is online.';
  }
  document.title = `${collection.name} - Dibyt`;
  const limits = [];
  if (share.expires_at) limits.push(`expires ${new Date(share.expires_at).toLocaleString()}`);
  if (share.downloads_left !== null) limits.push(`has ${share.downloads_left} ${share.downloads_left === 1 ? 'download' : 'downloads'} left`);
  if (share.require_login) limits.push('needs an agent linked to a Dibyt account');
  $('limits').textContent = limits.length ? `This link ${limits.join(' and ')}.` : '';
  $('details').hidden = false;

  if (share.scope !== 'download') {
    $('limits').textContent += ' This link lets you view the details only.';
    return;
  }
  $('command').textContent = `dibyt fetch --share ${token} --cloud ${location.origin} --dest ./downloads`;
  $('copy').addEventListener('click', async () => {
    try {
      await navigator.clipboard.writeText($('command').textContent);
      $('copied').textContent = 'Copied';
    } catch {
      $('copied').textContent = 'Copying is blocked here: select the command and copy it.';
    }
  });
  $('download').hidden = false;
  const found = await agentRunning();
  $('agent').textContent = found ? 'A Dibyt agent is running on this computer.' : '';
  $('install').hidden = found;
}

main();
