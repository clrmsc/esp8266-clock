// Мониторинг часов: принимает сигналы «я жив» и показывает, какие часы онлайн.
// Без зависимостей, Node 18+.
//
//   POST /api/ping        — от часов: {id, key, ver, city, up, rssi, heap}
//   GET  /                — страница со списком (пароль)
//   GET  /api/clocks      — список в JSON (пароль)
//   POST /api/clocks/:id  — {name} переименовать, {resetKey:true} разрешить выдать новый ключ,
//                           {delete:true} удалить (пароль)
//
// Настройки через переменные окружения: PORT (по умолчанию 4455), DATA (файл с данными),
// ADMIN_PASSWORD (пароль страницы, логин любой). Без пароля страница не откроется.

'use strict';
const http = require('http');
const fs = require('fs');
const path = require('path');
const crypto = require('crypto');

const PORT = +process.env.PORT || 4455;
const DATA = process.env.DATA || path.join(__dirname, 'data.json');
const ADMIN_PASSWORD = process.env.ADMIN_PASSWORD || '';
const MAX_CLOCKS = 200;          // защита от засорения
const MAX_BODY = 4096;
const ONLINE_MS = 12 * 60 * 1000; // сигнал раз в 5 минут; 12 минут тишины — офлайн

let db = { clocks: {} };
try { db = JSON.parse(fs.readFileSync(DATA, 'utf8')); } catch (e) { /* первый запуск */ }

let saveTimer = null;
function save() {
  if (saveTimer) return;
  saveTimer = setTimeout(() => {
    saveTimer = null;
    const tmp = DATA + '.tmp';
    fs.writeFileSync(tmp, JSON.stringify(db, null, 1));
    fs.renameSync(tmp, DATA);
  }, 1000);
}

function send(res, code, obj, type = 'application/json') {
  const body = type === 'application/json' ? JSON.stringify(obj) : obj;
  res.writeHead(code, { 'Content-Type': type + '; charset=utf-8', 'Cache-Control': 'no-store' });
  res.end(body);
}

function readBody(req) {
  return new Promise((resolve, reject) => {
    let b = '';
    req.on('data', d => {
      b += d;
      if (b.length > MAX_BODY) { reject(new Error('too big')); req.destroy(); }
    });
    req.on('end', () => resolve(b));
    req.on('error', reject);
  });
}

function authorized(req) {
  if (!ADMIN_PASSWORD) return false;
  const h = req.headers.authorization || '';
  if (!h.startsWith('Basic ')) return false;
  const pass = Buffer.from(h.slice(6), 'base64').toString().split(':').slice(1).join(':');
  const a = Buffer.from(pass), b = Buffer.from(ADMIN_PASSWORD);
  return a.length === b.length && crypto.timingSafeEqual(a, b);
}

function clientIp(req) {
  const xf = (req.headers['x-forwarded-for'] || '').split(',')[0].trim();
  return (xf || req.socket.remoteAddress || '').replace(/^::ffff:/, '');
}

const str = (v, n) => (typeof v === 'string' ? v.slice(0, n) : '');
const num = v => (Number.isFinite(v) ? v : null);

async function handlePing(req, res) {
  let j;
  try { j = JSON.parse(await readBody(req)); } catch (e) { return send(res, 400, { ok: false }); }
  const id = str(j.id, 16).toLowerCase();
  if (!/^[0-9a-f]{6,16}$/.test(id)) return send(res, 400, { ok: false });

  let c = db.clocks[id];
  const out = { ok: true };
  if (!c) {
    if (Object.keys(db.clocks).length >= MAX_CLOCKS) return send(res, 429, { ok: false });
    c = db.clocks[id] = { name: '', firstSeen: Date.now() };
  }
  if (!c.key || c.resetKey) {
    c.key = crypto.randomBytes(16).toString('hex');
    delete c.resetKey;
    out.key = c.key;
  } else if (str(j.key, 64) !== c.key) {
    c.rejected = Date.now();
    save();
    return send(res, 403, { ok: false });
  }
  Object.assign(c, {
    lastSeen: Date.now(),
    ver: str(j.ver, 24),
    city: str(j.city, 96),
    up: num(j.up),
    rssi: num(j.rssi),
    heap: num(j.heap),
    ip: clientIp(req),
  });
  save();
  send(res, 200, out);
}

function listClocks() {
  const now = Date.now();
  return Object.entries(db.clocks)
    .map(([id, c]) => ({
      id, name: c.name || '', ver: c.ver || '', city: c.city || '', up: c.up, rssi: c.rssi, heap: c.heap,
      ip: c.ip || '', lastSeen: c.lastSeen || 0, firstSeen: c.firstSeen || 0, rejected: c.rejected || 0,
      resetKey: !!c.resetKey, online: !!c.lastSeen && now - c.lastSeen < ONLINE_MS,
    }))
    .sort((a, b) => (b.online - a.online) || (a.name || a.id).localeCompare(b.name || b.id, 'ru'));
}

async function handleEdit(req, res, id) {
  const c = db.clocks[id];
  if (!c) return send(res, 404, { ok: false });
  let j;
  try { j = JSON.parse(await readBody(req)); } catch (e) { return send(res, 400, { ok: false }); }
  if (j.delete) delete db.clocks[id];
  else {
    if (typeof j.name === 'string') c.name = j.name.trim().slice(0, 40);
    if (j.resetKey) c.resetKey = true;
  }
  save();
  send(res, 200, { ok: true });
}

const PAGE = fs.readFileSync(path.join(__dirname, 'index.html'), 'utf8');

http.createServer(async (req, res) => {
  try {
    const url = new URL(req.url, 'http://x');
    if (req.method === 'POST' && url.pathname === '/api/ping') return await handlePing(req, res);

    if (!authorized(req)) {
      res.writeHead(401, { 'WWW-Authenticate': 'Basic realm="clocks", charset="UTF-8"' });
      return res.end();
    }
    if (req.method === 'GET' && url.pathname === '/') return send(res, 200, PAGE, 'text/html');
    if (req.method === 'GET' && url.pathname === '/api/clocks') return send(res, 200, { now: Date.now(), clocks: listClocks() });
    const m = url.pathname.match(/^\/api\/clocks\/([0-9a-f]{6,16})$/);
    if (req.method === 'POST' && m) return await handleEdit(req, res, m[1]);
    send(res, 404, { ok: false });
  } catch (e) {
    console.error(e);
    if (!res.headersSent) send(res, 500, { ok: false });
  }
}).listen(PORT, () => console.log(`clock-monitor on :${PORT}, ${Object.keys(db.clocks).length} clocks`));
