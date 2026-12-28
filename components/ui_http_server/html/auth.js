'use strict';

/**
 * Device password and signed requests (components/web_auth/README.md).
 *
 * Login: SRP6a, RFC 5054 group 3072, SHA-512, as ESP-IDF's esp_srp. The board
 * keeps only a salt and verifier; the password never leaves the browser.
 * Every request that changes something carries X-Auth: sid.seq.tag, where tag
 * is the AES-256-GCM tag over the (encrypted) body and
 * "snapclient-auth-v1\n METHOD \n URI \n B|H \n length" as associated data.
 * A firmware image is sent as is (H), its SHA-256 is signed as well.
 *
 * One login per browser tab, shared by the page frame and the shell around it:
 * the session is kept in the outermost of them (authHolder), and in
 * sessionStorage only between two pages.
 */

const AUTH_USER = 'admin';
const AUTH_SETUP = 'setup';  // user of the login that sets the first password, with the setup code
const AUTH_MIN_PASSWORD = 10;
const AUTH_STORE = 'snapclientAuth';
const AUTH_ASKED = 'snapclientAuthAsked';
const SRP_N = BigInt('0x' +
  'FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B139B22514A0879' +
  '8E3404DDEF9519B3CD3A431B302B0A6DF25F14374FE1356D6D51C245E485B576625E7EC6F44C42E9A637ED6B' +
  '0BFF5CB6F406B7EDEE386BFB5A899FA5AE9F24117C4B1FE649286651ECE45B3DC2007CB8A163BF0598DA4836' +
  '1C55D39A69163FA8FD24CF5F83655D23DCA3AD961C62F356208552BB9ED529077096966D670C354E4ABC9804' +
  'F1746C08CA18217C32905E462E36CE3BE39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9DE2BCBF6' +
  '955817183995497CEA956AE515D2261898FA051015728E5A8AAAC42DAD33170D04507A33A85521ABDF1CBA64' +
  'ECFB850458DBEF0A8AEA71575D060C7DB3970F85A6E1E4C7ABF5AE8CDB0933D71E8C94E04A25619DCEE3D226' +
  '1AD2EE6BF12FFA06D98A0864D87602733EC86A64521F2B18177B200CBBE117577A615D6C770988C0BAD946E2' +
  '08E24FA074E5AB3143DB5BFCE0FD108E4B82D120A93AD2CAFFFFFFFFFFFFFFFF');
const SRP_G = 5n;
const SRP_LEN = 384;

/* ---- byte helpers ---- */

const utf8 = s => new TextEncoder().encode(s);

function hexOf(u8) {
  return Array.from(u8, b => b.toString(16).padStart(2, '0')).join('');
}

function bytesOfHex(hex) {
  if (hex.length % 2) throw new Error('bad hex');
  const out = new Uint8Array(hex.length / 2);
  for (let i = 0; i < out.length; i++) out[i] = parseInt(hex.substr(2 * i, 2), 16);
  return out;
}

function concat(...parts) {
  const out = new Uint8Array(parts.reduce((n, p) => n + p.length, 0));
  let o = 0;
  for (const p of parts) { out.set(p, o); o += p.length; }
  return out;
}

function bigOf(u8) {
  return u8.length ? BigInt('0x' + hexOf(u8)) : 0n;
}

/* minimal big-endian bytes, as mbedtls_mpi_write_binary() with mpi_size */
function bytesOfBig(n) {
  let h = n.toString(16);
  if (h.length % 2) h = '0' + h;
  return n === 0n ? new Uint8Array(0) : bytesOfHex(h);
}

function pad(u8) {
  return concat(new Uint8Array(SRP_LEN - u8.length), u8);
}

function modPow(b, e, m) {
  let r = 1n;
  b %= m;
  while (e > 0n) {
    if (e & 1n) r = (r * b) % m;
    b = (b * b) % m;
    e >>= 1n;
  }
  return r;
}

function randomBytes(n) {
  const u8 = new Uint8Array(n);
  crypto.getRandomValues(u8);  // available on plain http:// pages too
  return u8;
}

/* ---- noble (SHA-2, HKDF, AES-GCM), loaded when first needed or logged in ---- */

const NOBLE_VERSION = '2.5.0';  // third_party/README.md; a new one gets past the browser's cache
let noblePromise = null;
function loadNoble() {
  if (window.noble) return Promise.resolve(window.noble);
  if (!noblePromise) {
    noblePromise = new Promise((resolve, reject) => {
      const tryLoad = attempt => {
        const s = document.createElement('script');
        s.src = 'noble.js?v=' + NOBLE_VERSION + (attempt ? '&retry=' + attempt : '');
        s.onload = () => resolve(window.noble);
        s.onerror = () => {
          s.remove();
          if (attempt < 3) setTimeout(() => tryLoad(attempt + 1), 300 * (attempt + 1));
          else { noblePromise = null; reject(new Error('could not load noble.js')); }
        };
        document.head.appendChild(s);
      };
      tryLoad(0);
    });
  }
  return noblePromise;
}

/* ---- SRP6a (matches esp_srp.c) ---- */

function srpX(n, salt, password, user = AUTH_USER) {
  const inner = n.sha512(concat(utf8(user + ':'), utf8(password)));
  return bigOf(n.sha512(concat(salt, inner)));
}

async function srpVerifier(password) {
  const n = await loadNoble();
  const salt = randomBytes(16);
  const v = modPow(SRP_G, srpX(n, salt, password), SRP_N);
  return { salt: hexOf(salt), verifier: hexOf(bytesOfBig(v)) };
}

/* The board has only one login open: when another client starts one in
   between, start again. */
async function srpLogin(password, user = AUTH_USER) {
  for (let attempt = 0; ; attempt++) {
    try {
      return await srpLoginOnce(password, user);
    } catch (e) {
      if (e.code !== 'login_replaced' || attempt === 4) throw e;
      await new Promise(resolve => setTimeout(resolve, 200 + Math.random() * 800));
    }
  }
}

async function srpLoginOnce(password, user) {
  const n = await loadNoble();
  const H = n.sha512;
  const Nb = bytesOfBig(SRP_N), gb = bytesOfBig(SRP_G);
  const a = bigOf(randomBytes(64));
  const Ab = bytesOfBig(modPow(SRP_G, a, SRP_N));

  const r1 = await authPostJson('/api/auth/start', { user, A: hexOf(Ab) });
  const salt = bytesOfHex(r1.salt), Bb = bytesOfHex(r1.B), B = bigOf(Bb);
  if (B % SRP_N === 0n) throw new Error('bad server value');

  const k = bigOf(H(concat(Nb, pad(gb))));
  const u = bigOf(H(concat(pad(Ab), pad(Bb))));
  if (u === 0n) throw new Error('bad server value');
  const x = srpX(n, salt, password, user);
  const base = ((B - k * modPow(SRP_G, x, SRP_N)) % SRP_N + SRP_N) % SRP_N;
  const S = modPow(base, a + u * x, SRP_N);
  const K = H(bytesOfBig(S));

  const hN = H(Nb), hg = H(pad(gb));
  const hNg = hN.map((b, i) => b ^ hg[i]);
  const M = H(concat(hNg, H(utf8(user)), salt, Ab, Bb, K));
  const r2 = await authPostJson('/api/auth/verify', { login: r1.login, M: hexOf(M) });
  const M2 = H(concat(Ab, M, K));
  if (hexOf(M2) !== r2.M2) throw new Error('the device could not prove it knows the password');

  const sid = bytesOfHex(r2.sid);
  const key = n.hkdf(n.sha256, K, sid, utf8('snapclient web auth v1'), 32);
  const session = { sid: r2.sid, key: hexOf(key), seq: 0 };
  if (user === AUTH_SETUP) return { ...session, setup: true };  // for one request only
  authKeep(session);
  return session;
}

/* unauthenticated JSON POST for the login steps */
async function authPostJson(endpoint, data) {
  const resp = await fetch(endpoint, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(data),
  });
  if (!resp.ok) throw await authError(resp);
  return resp.json();
}

async function authError(resp) {
  const err = new Error((await resp.text()) || ('HTTP ' + resp.status));
  err.status = resp.status;
  err.code = resp.headers.get('X-Auth-Error');  // the reasons are in the README
  err.retryAfter = parseInt(resp.headers.get('Retry-After') || '0', 10);
  return err;
}

/* ---- session and signed requests ---- */

/* "Duplicate tab" copies sessionStorage. Two tabs with the same session would
   use the same sequence numbers: the board refuses the second request, and
   AES-GCM must never see a nonce twice. So the storage is empty while the page
   is open, and a copied tab logs in by itself. */
window.snapclientSession = null;  // JSON or null

function authTake() {
  window.snapclientSession = sessionStorage.getItem(AUTH_STORE);
  sessionStorage.removeItem(AUTH_STORE);
}

/* the outermost window of this tab with a page of ours */
const authHolder = (() => {
  let w = window;
  try {
    while (w.parent !== w && w.parent.snapclientSession !== undefined) w = w.parent;
  } catch (e) { /* embedded in a page of another site */ }
  return w;
})();

/* The link that Improv shows after the Wi-Fi setup over USB ends with
   #setup=CODE. Take the code out of the address, so that it isn't copied or
   bookmarked, and fill it in later. */
if (authHolder === window) {
  const m = /^#setup=([0-9A-Za-z-]{1,64})$/.exec(location.hash);
  window.snapclientSetupCode = m ? m[1] : '';
  if (m) history.replaceState(null, '', location.pathname + location.search);
}

if (authHolder === window) {
  authTake();
  window.addEventListener('pageshow', e => { if (e.persisted) authTake(); });
  window.addEventListener('pagehide', () => {
    if (window.snapclientSession) sessionStorage.setItem(AUTH_STORE, window.snapclientSession);
    window.snapclientSession = null;
  });
}

function authSession() {
  return JSON.parse(authHolder.snapclientSession);
}

/* Logged in: load noble.js now. A change that is sent while the page is being left can't wait
   for it. */
window.addEventListener('load', () => {
  if (authSession()) loadNoble().catch(() => { /* the first change tries again */ });
});

/* session or null; tells the other frames of the tab about a login or logout */
function authKeep(session) {
  const before = authHolder.snapclientSession;
  authHolder.snapclientSession = session && JSON.stringify(session);
  if (!before !== !session) {
    authHolder.dispatchEvent(new CustomEvent('authchange', { detail: window }));
  }
}

function authForget() {
  authKeep(null);
}

async function authState() {
  const resp = await fetchRetry('/api/auth', { cache: 'no-store' });
  if (resp.status === 404) return { disabled: true };  // built without it
  if (!resp.ok) throw new Error('HTTP ' + resp.status);
  return resp.json();
}

/* the next sequence number; read and write in one go (frames of one tab
   share the session and the same event loop) */
function nextSeq(session) {
  if (session.setup) return ++session.seq;  // not stored
  const stored = authSession() || session;
  stored.seq = (stored.seq || 0) + 1;
  authKeep(stored);
  return stored.seq;
}

/* image: { length, sha256 } of a body that is sent as is, instead of body */
async function signRequest(session, method, endpoint, body, image) {
  const n = await loadNoble();
  const url = new URL(endpoint, window.location.href);
  const uri = url.pathname + url.search;  // as the browser sends it
  const seq = nextSeq(session);
  const nonce = new Uint8Array(12);
  new DataView(nonce.buffer).setBigUint64(4, BigInt(seq));
  const plain = image ? new Uint8Array(0) : body;
  const aad = utf8(`snapclient-auth-v1\n${method}\n${uri}\n` +
    (image ? `H\n${image.length}\n${image.sha256}` : `B\n${plain.length}`));
  const sealed = n.gcm(bytesOfHex(session.key), nonce, aad).encrypt(plain);
  return {
    header: `${session.sid}.${seq}.${hexOf(sealed.subarray(sealed.length - 16))}` +
      (image ? '.' + image.sha256 : ''),
    body: sealed.subarray(0, sealed.length - 16),
  };
}

/**
 * fetch() for requests that change something. body: string, object (sent as
 * JSON) or nothing. Logs in first when needed (asks for the password), and
 * once more when the board has forgotten the session (restart, timeout).
 */
async function authFetch(endpoint, options = {}) {
  const method = options.method || 'POST';
  let body = options.body;
  if (body && typeof body === 'object' && !(body instanceof Uint8Array)) {
    body = JSON.stringify(body);
  }
  const plain = typeof body === 'string' ? utf8(body) : (body || new Uint8Array(0));
  for (let attempt = 0; ; attempt++) {
    const session = await ensureSession();
    if (!session) {  // built without device password: plain request
      return fetch(endpoint, { method, body: options.body ? body : undefined,
        headers: options.body ? { 'Content-Type': 'application/json' } : undefined });
    }
    const signed = await signRequest(session, method, endpoint, plain);
    const resp = await fetch(endpoint, {
      method,
      headers: { 'X-Auth': signed.header, 'Content-Type': 'application/octet-stream' },
      body: signed.body.length ? signed.body : undefined,
    });
    if (resp.status === 401 && attempt === 0) {
      if (['session_expired', 'login_required'].includes(resp.headers.get('X-Auth-Error'))) {
        authForget();
        continue;
      }
    }
    return resp;
  }
}

/**
 * X-Auth header for an upload whose body is sent as is (OTA); null without
 * auth. Checks the session first (and logs in again when it has expired): the
 * board refuses an upload without reading it, and the browser may then see only
 * a lost connection.
 */
async function authHeaderForUpload(endpoint, file) {
  if (!await ensureSession()) return null;
  const resp = await authFetch('/api/auth/check');
  if (!resp.ok) throw await authError(resp);
  const n = await loadNoble();
  const image = new Uint8Array(await file.arrayBuffer());
  const signed = await signRequest(authSession(), 'POST', endpoint, null,
    { length: image.length, sha256: hexOf(n.sha256(image)) });
  return signed.header;
}

async function authLogout() {
  const session = authSession();
  if (session) {
    try {  // not authFetch(): with an expired session that asks for the password
      const signed = await signRequest(session, 'POST', '/api/auth/logout', new Uint8Array(0));
      await fetch('/api/auth/logout', { method: 'POST', headers: { 'X-Auth': signed.header } });
    } catch (e) { /* forget it anyway */ }
  }
  authForget();
}

/* The first password: log in with the setup code from the board's serial
   console, set the password in that session and log in with it. */
async function authSetFirstPassword(password, code) {
  code = code.replace(/[\s-]/g, '').toUpperCase();
  if (!code) throw new Error('Enter the setup code. ' + AUTH_CODE_NOTE);
  let setup;
  try {
    setup = await srpLogin(code, AUTH_SETUP);
  } catch (e) {
    if (e.code === 'wrong_password') {
      throw Object.assign(new Error('Wrong setup code. ' + AUTH_CODE_NOTE), { code: 'wrong_setup_code' });
    }
    throw e;
  }
  const creds = utf8(JSON.stringify(await srpVerifier(password)));
  const signed = await signRequest(setup, 'POST', '/api/auth/claim', creds);
  const resp = await fetch('/api/auth/claim', {
    method: 'POST',
    headers: { 'X-Auth': signed.header, 'Content-Type': 'application/octet-stream' },
    body: signed.body,
  });
  if (!resp.ok) throw await authError(resp);
  authHolder.snapclientSetupCode = '';
  return srpLogin(password);
}

/* code: the setup code, needed while no password is set */
async function authChangePassword(password, code) {
  const state = await authState();
  if (!state.password_set) {
    if (!state.claim_open) throw new Error(AUTH_CLAIM_CLOSED);
    await authSetFirstPassword(password, code);
    return;
  }
  const creds = await srpVerifier(password);
  const resp = await authFetch('/api/auth/password', { body: creds });
  if (!resp.ok) throw new Error(await resp.text());
  // this session stays, the board closed the others
}

/* ---- dialog ---- */

const AUTH_CLAIM_CLOSED = 'No device password is set, so settings can\'t be changed. Restart the ' +
  'device (power or reset button), then set the password within the first minutes.';

const AUTH_CODE_NOTE = 'The device prints it on its serial console (USB, 115200 baud) at every ' +
  'start, and again after a wrong one. If the firmware was built with a fixed code, use that one.';

const AUTH_NETWORK_NOTE = 'This page comes over plain HTTP: only enter the password in a ' +
  'network you trust, not in a public or guest Wi-Fi.';

let sessionPromise = null;

/** A session, after asking for the password if needed; null without auth. */
function ensureSession() {
  const s = authSession();
  if (s) return Promise.resolve(s);
  if (!sessionPromise) {
    sessionPromise = runDialog().finally(() => { sessionPromise = null; });
  }
  return sessionPromise;
}

/** For the start page: without a password, ask for one right away while it can
    be set. Once per tab, it can be put off. */
async function authOfferFirstPassword() {
  if (sessionStorage.getItem(AUTH_ASKED) && !authHolder.snapclientSetupCode) return;
  try {
    const state = await authState();
    if (state.disabled || state.password_set || !state.claim_open) return;
    sessionStorage.setItem(AUTH_ASKED, '1');
    authForget();  // from before a factory reset
    await ensureSession();
  } catch (e) { /* later, or not reachable: the first change asks again */ }
}

function el(tag, attrs = {}, text) {
  const e = document.createElement(tag);
  Object.assign(e, attrs);
  if (text !== undefined) e.textContent = text;
  return e;
}

async function runDialog() {
  const state = await authState();
  if (state.disabled) return null;

  const overlay = el('div');
  overlay.style.cssText = 'position:fixed;inset:0;background:rgba(0,0,0,.45);display:flex;' +
    'align-items:center;justify-content:center;z-index:10000;font-family:Arial,sans-serif';
  const box = el('form');
  box.style.cssText = 'background:#fff;padding:20px;border-radius:8px;max-width:340px;width:90%;' +
    'box-shadow:0 4px 20px rgba(0,0,0,.3)';
  const title = el('h3', {}, state.password_set ? 'Device password' : 'Set a device password');
  title.style.marginTop = '0';
  const info = el('p');
  info.style.fontSize = '14px';
  const user = el('input', { type: 'text', name: 'username', value: AUTH_USER, autocomplete: 'username' });
  user.style.display = 'none';
  const pw = el('input', { type: 'password', autocomplete: state.password_set ? 'current-password' : 'new-password',
                           placeholder: 'Password' });
  const pw2 = el('input', { type: 'password', autocomplete: 'new-password', placeholder: 'Repeat password' });
  const code = el('input', { type: 'text', autocomplete: 'off', spellcheck: false, placeholder: 'Setup code',
                             value: authHolder.snapclientSetupCode });
  for (const i of [code, pw, pw2]) i.style.cssText = 'width:100%;padding:8px;margin:6px 0;box-sizing:border-box';
  const msg = el('p');
  msg.style.cssText = 'color:#c00;font-size:14px;min-height:1em';
  const ok = el('button', { type: 'submit' }, state.password_set ? 'Log in' : 'Set password');
  const cancel = el('button', { type: 'button' }, state.password_set ? 'Cancel' : 'Later');
  for (const b of [ok, cancel]) b.style.cssText = 'padding:8px 14px;margin-right:8px';

  box.append(title, info, user, pw);
  if (!state.password_set) {
    if (!state.claim_open) {
      info.textContent = AUTH_CLAIM_CLOSED;
      pw.style.display = 'none';
      ok.style.display = 'none';
    } else {
      info.textContent = `Settings can only be changed with a device password. Choose one with at ` +
        `least ${AUTH_MIN_PASSWORD} characters (${Math.floor(state.claim_left_s / 60)} min left ` +
        `to set it after this restart). To reset a forgotten password the device has to be ` +
        `erased over USB. ` + (code.value ? 'The setup code is already filled in.'
          : 'This also needs the setup code. ' + AUTH_CODE_NOTE);
      box.insertBefore(code, pw);
      box.append(pw2);
    }
  } else {
    info.textContent = 'Changing settings needs the device password.';
  }
  if (state.password_set || state.claim_open) {
    const note = el('p', {}, '\u26a0 ' + AUTH_NETWORK_NOTE);
    note.style.cssText = 'font-size:13px;color:#8a5a00';
    box.append(note);
  }
  box.append(msg, ok, cancel);
  overlay.append(box);
  document.body.append(overlay);
  if (pw.style.display !== 'none') (code.isConnected && !code.value ? code : pw).focus();

  return new Promise((resolve, reject) => {
    const close = () => overlay.remove();
    cancel.onclick = () => { close(); reject(new Error('login cancelled')); };
    box.onsubmit = async ev => {
      ev.preventDefault();
      msg.textContent = '';
      ok.disabled = true;
      try {
        if (!state.password_set) {
          if (pw.value.length < AUTH_MIN_PASSWORD) throw new Error(`At least ${AUTH_MIN_PASSWORD} characters.`);
          if (pw.value !== pw2.value) throw new Error('The passwords differ.');
          msg.style.color = '#555';
          msg.textContent = 'Setting the password...';
          const first = await authSetFirstPassword(pw.value, code.value);
          close();
          resolve(first);
          return;
        }
        msg.style.color = '#555';
        msg.textContent = 'Logging in...';
        const session = await srpLogin(pw.value);
        close();
        resolve(session);
      } catch (e) {
        msg.style.color = '#c00';
        msg.textContent = e.code === 'wrong_password' ? 'Wrong password.'
          : e.status === 429 ? `Too many failed tries, wait ${e.retryAfter} s.`
          : e.message;
        ok.disabled = false;
      }
    };
  });
}
