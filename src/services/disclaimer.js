import { KEYS, getJSON, setJSON } from './storage.js';
import { logInfo } from './log.js';

const DISCLAIMER_VERSION = 1;

let visible = false;
let acceptedCache = false;
const listeners = [];

function notify() {
  for (let i = 0; i < listeners.length; i++) {
    try {
      listeners[i](visible);
    } catch (e) {
      /* ignore */
    }
  }
}

export function bindDisclaimer(cb) {
  if (typeof cb === 'function' && listeners.indexOf(cb) < 0) listeners.push(cb);
  if (typeof cb === 'function') {
    try {
      cb(visible);
    } catch (e) {
      /* ignore */
    }
  }
}

export function unbindDisclaimer(cb) {
  const idx = listeners.indexOf(cb);
  if (idx >= 0) listeners.splice(idx, 1);
}

export async function checkDisclaimerNeeded() {
  if (acceptedCache) {
    visible = false;
    return false;
  }
  const saved = await getJSON(KEYS.disclaimer, null);
  const ok = !!(saved && saved.accepted === true && Number(saved.version || 0) >= DISCLAIMER_VERSION);
  acceptedCache = ok;
  visible = !ok;
  notify();
  logInfo('[disclaimer] needed=' + (visible ? 1 : 0));
  return visible;
}

export async function acceptDisclaimer() {
  acceptedCache = true;
  visible = false;
  notify();
  await setJSON(KEYS.disclaimer, {
    accepted: true,
    version: DISCLAIMER_VERSION,
    at: Date.now()
  });
  logInfo('[disclaimer] accepted v=' + DISCLAIMER_VERSION);
}
