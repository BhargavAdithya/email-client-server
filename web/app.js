'use strict';

const $ = (sel) => document.querySelector(sel);
const enc = encodeURIComponent;
const FOLDER_NAMES = { INBOX: 'Inbox', Sent: 'Sent', Local: 'Local copies (POP3)' };
const MAX_ATT_TOTAL = 10 * 1024 * 1024;

const state = { me: null, domain: '', folder: 'INBOX', messages: [], current: null, atts: [], timer: null };

/* ---------- helpers ---------- */

async function api(path, data) {
  const opts = data ? { method: 'POST', body: new URLSearchParams(data) } : {};
  const res = await fetch(path, opts);
  let json = {};
  try { json = await res.json(); } catch (e) { /* not JSON */ }
  if (!res.ok) {
    const err = new Error(json.error || `Request failed (${res.status})`);
    err.status = res.status;
    throw err;
  }
  return json;
}

function el(tag, attrs, ...kids) {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs || {})) {
    if (k === 'class') e.className = v;
    else if (k.startsWith('on')) e.addEventListener(k.slice(2), v);
    else e.setAttribute(k, v);
  }
  for (const k of kids) if (k !== null && k !== undefined && k !== false) e.append(k);
  return e;
}

let toastTimer;
function toast(msg, isError) {
  const t = $('#toast');
  t.textContent = msg;
  t.className = isError ? 'err' : '';
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => t.classList.add('hidden'), isError ? 6000 : 3500);
}

function show(sel, on) { $(sel).classList.toggle('hidden', !on); }

function fmtSize(n) {
  if (n < 1024) return n + ' B';
  if (n < 1024 * 1024) return (n / 1024).toFixed(1) + ' KB';
  return (n / 1024 / 1024).toFixed(1) + ' MB';
}

function fmtDate(s, long) {
  const d = new Date(s);
  if (isNaN(d)) return s || '';
  if (long) return d.toLocaleString();
  const now = new Date();
  if (d.toDateString() === now.toDateString()) return d.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' });
  return d.toLocaleDateString([], { month: 'short', day: 'numeric', year: d.getFullYear() === now.getFullYear() ? undefined : 'numeric' });
}

function addrOf(s) {
  const m = /<([^>]+)>/.exec(s || '');
  return (m ? m[1] : s || '').trim();
}

function handleError(e) {
  if (e.status === 401) { location.reload(); return; }
  toast(e.message, true);
}

/* ---------- sign in / register ---------- */

async function init() {
  try {
    const cfg = await api('/api/config');
    state.domain = cfg.domain;
    document.querySelectorAll('.domain').forEach((n) => { n.textContent = '@' + cfg.domain; });
    $('#reg-preview').textContent = 'username@' + cfg.domain;
  } catch (e) { /* ignore */ }
  try {
    const me = await api('/api/me');
    if (me.user) {
      state.me = me;
      startApp();
      return;
    }
  } catch (e) { /* fall through to sign in */ }
  show('#auth-view', true);
  $('#login-form').user.focus();
}

$('#to-register').addEventListener('click', (e) => {
  e.preventDefault(); show('#login-form', false); show('#register-form', true); $('#register-form').user.focus();
});
$('#to-login').addEventListener('click', (e) => {
  e.preventDefault(); show('#register-form', false); show('#login-form', true);
});
$('#register-form').user.addEventListener('input', (e) => {
  $('#reg-preview').textContent = (e.target.value.trim().toLowerCase() || 'username') + '@' + state.domain;
});

$('#login-form').addEventListener('submit', async (e) => {
  e.preventDefault();
  const f = e.target;
  $('#login-error').textContent = '';
  try {
    state.me = await api('/api/login', { user: f.user.value.trim().toLowerCase(), pass: f.pass.value });
    f.reset();
    startApp();
  } catch (err) { $('#login-error').textContent = err.message; }
});

$('#register-form').addEventListener('submit', async (e) => {
  e.preventDefault();
  const f = e.target;
  const user = f.user.value.trim().toLowerCase();
  $('#register-error').textContent = '';
  if (f.pass.value !== f.pass2.value) { $('#register-error').textContent = 'Passwords do not match'; return; }
  try {
    await api('/api/register', { user, pass: f.pass.value });
    state.me = await api('/api/login', { user, pass: f.pass.value });
    f.reset();
    startApp();
    toast('Account created: ' + state.me.address);
  } catch (err) { $('#register-error').textContent = err.message; }
});

$('#logout').addEventListener('click', async () => {
  try { await api('/api/logout', {}); } catch (e) { /* ignore */ }
  location.reload();
});

/* ---------- mailbox ---------- */

function startApp() {
  show('#auth-view', false);
  show('#app-view', true);
  $('#me').textContent = state.me.address;
  openFolder('INBOX');
  if (!state.timer) state.timer = setInterval(() => { if (state.folder === 'INBOX') loadList(true); }, 20000);
}

document.querySelectorAll('.folders li').forEach((li) => li.addEventListener('click', () => openFolder(li.dataset.folder)));
$('#refresh').addEventListener('click', () => loadList());

function setUnread(n) { $('#unread').textContent = n ? n : ''; }

function showEmptyReader() {
  $('#reader').replaceChildren(el('div', { class: 'empty' }, 'Select a message to read'));
}

async function openFolder(folder) {
  state.folder = folder;
  state.current = null;
  document.querySelectorAll('.folders li').forEach((li) => li.classList.toggle('active', li.dataset.folder === folder));
  $('#folder-title').textContent = FOLDER_NAMES[folder];
  $('#messages').replaceChildren(el('div', { class: 'empty' }, 'Loading...'));
  showEmptyReader();
  await loadList();
}

async function loadList(quiet) {
  const folder = state.folder;
  try {
    const r = await api('/api/messages?folder=' + enc(folder));
    if (folder !== state.folder) return;
    state.messages = r.messages.sort((a, b) => (Date.parse(b.date) || 0) - (Date.parse(a.date) || 0));
    if (folder === 'INBOX') setUnread(state.messages.filter((m) => !m.seen).length);
    renderList();
  } catch (e) {
    if (!quiet) handleError(e);
  }
}

function renderList() {
  const box = $('#messages');
  box.textContent = '';
  if (!state.messages.length) {
    box.append(el('div', { class: 'empty' },
      state.folder === 'Local' ? 'No local copies yet. Use "Download with POP3".' : 'No messages'));
    return;
  }
  for (const m of state.messages) {
    const who = state.folder === 'Sent' ? 'To: ' + m.to : m.from;
    const cls = 'item' + (m.seen ? '' : ' unread') + (m.id === state.current ? ' active' : '');
    box.append(el('div', { class: cls, onclick: () => openMessage(m.id) },
      el('div', { class: 'row' }, el('span', { class: 'from' }, who), el('span', { class: 'date' }, fmtDate(m.date))),
      el('div', { class: 'row' },
        el('span', { class: 'subj' }, m.subject || '(no subject)'),
        m.attach ? el('span', { title: 'Has attachments' }, '\u{1F4CE}') : null)));
  }
}

async function openMessage(id) {
  state.current = id;
  renderList();
  try {
    const m = await api(`/api/message?folder=${enc(state.folder)}&id=${enc(id)}`);
    const item = state.messages.find((x) => x.id === id);
    if (item && !item.seen) {
      item.seen = true; /* the IMAP FETCH BODY[] set \Seen on the server */
      if (state.folder === 'INBOX') setUnread(state.messages.filter((x) => !x.seen).length);
      renderList();
    }
    renderMessage(m);
  } catch (e) { handleError(e); }
}

function renderMessage(m) {
  const folder = state.folder;
  const q = `folder=${enc(folder)}&id=${enc(m.id)}`;
  const tools = el('div', { class: 'tools' });
  if (folder !== 'Sent') tools.append(el('button', { onclick: () => reply(m) }, 'Reply'));
  if (folder === 'INBOX') tools.append(el('button', { onclick: () => markUnread(m) }, 'Mark as unread'));
  tools.append(el('button', { onclick: () => window.open('/api/raw?' + q, '_blank') }, 'Show original'));
  tools.append(el('button', { class: 'danger', onclick: () => deleteMessage(m) }, 'Delete'));

  const meta = el('table', { class: 'meta' });
  const row = (k, v) => { if (v) meta.append(el('tr', {}, el('th', {}, k), el('td', {}, v))); };
  row('From', m.from);
  row('To', m.to);
  row('Cc', m.cc);
  row('Date', fmtDate(m.date, true));

  const where = folder === 'Local'
    ? 'Local copy stored on this client machine (downloaded with POP3)'
    : 'Server copy stored on the mail server (read with IMAP)';

  const reader = $('#reader');
  reader.replaceChildren(tools, el('h2', {}, m.subject || '(no subject)'), meta,
    el('div', { class: 'where small muted' }, where + ' · ' + fmtSize(m.size)),
    el('pre', { class: 'body' }, m.body));

  if (m.attachments.length) {
    const box = el('div', { class: 'atts' });
    for (const a of m.attachments) {
      const url = `/api/attachment?${q}&part=${a.part}`;
      const card = el('div', { class: 'att' });
      if (/^image\/(png|jpeg|gif|webp|bmp)$/i.test(a.type)) card.append(el('img', { src: url + '&inline=1', alt: a.name }));
      card.append(el('a', { href: url, download: a.name }, a.name), el('span', { class: 'small muted' }, a.type + ' · ' + fmtSize(a.size)));
      box.append(card);
    }
    reader.append(el('h3', {}, `${m.attachments.length} attachment${m.attachments.length > 1 ? 's' : ''}`), box);
  }
}

async function markUnread(m) {
  try {
    await api('/api/flag', { folder: state.folder, id: m.id, seen: 0 });
    const item = state.messages.find((x) => x.id === m.id);
    if (item) item.seen = false;
    state.current = null;
    setUnread(state.messages.filter((x) => !x.seen).length);
    renderList();
    showEmptyReader();
  } catch (e) { handleError(e); }
}

async function deleteMessage(m) {
  const where = state.folder === 'Local' ? 'this local copy' : 'this message from the server';
  if (!confirm(`Delete ${where}?`)) return;
  try {
    await api('/api/delete', { folder: state.folder, id: m.id });
    toast('Message deleted');
    showEmptyReader();
    state.current = null;
    loadList();
  } catch (e) { handleError(e); }
}

/* ---------- POP3 ---------- */

$('#pop3-btn').addEventListener('click', async () => {
  const btn = $('#pop3-btn');
  btn.disabled = true;
  btn.textContent = 'Downloading...';
  try {
    const r = await api('/api/pop3', { keep: $('#keep-copy').checked ? 1 : 0 });
    let msg = `POP3: ${r.downloaded} new message(s) saved as local copies (${r.total} on server)`;
    if (r.deleted) msg += `, ${r.deleted} removed from the server`;
    toast(msg);
    if (state.folder !== 'Sent') loadList();
  } catch (e) { handleError(e); }
  btn.disabled = false;
  btn.textContent = 'Download with POP3';
});

/* ---------- compose ---------- */

function openCompose(v) {
  const f = $('#compose-form');
  f.reset();
  state.atts = [];
  renderAtts();
  for (const k of ['to', 'cc', 'bcc', 'subject', 'body']) f[k].value = (v && v[k]) || '';
  show('#compose', true);
  if (v && v.to) { f.body.focus(); f.body.setSelectionRange(0, 0); } else f.to.focus();
}

function reply(m) {
  const quoted = (m.body || '').replace(/\s+$/, '').split('\n').map((l) => '> ' + l).join('\n');
  openCompose({
    to: addrOf(m.from),
    subject: /^re:/i.test(m.subject) ? m.subject : 'Re: ' + (m.subject || ''),
    body: `\n\nOn ${fmtDate(m.date, true)}, ${m.from} wrote:\n${quoted}\n`,
  });
}

function closeCompose() {
  const f = $('#compose-form');
  const dirty = ['to', 'cc', 'bcc', 'subject', 'body'].some((k) => f[k].value.trim()) || state.atts.length;
  if (dirty && !confirm('Discard this message?')) return;
  show('#compose', false);
}

$('#compose-btn').addEventListener('click', () => openCompose());
$('#compose-close').addEventListener('click', closeCompose);

function readBase64(file) {
  return new Promise((resolve, reject) => {
    const r = new FileReader();
    r.onload = () => { const s = String(r.result); resolve(s.slice(s.indexOf(',') + 1)); };
    r.onerror = () => reject(r.error);
    r.readAsDataURL(file);
  });
}

$('#att-input').addEventListener('change', async (e) => {
  for (const file of e.target.files) {
    const used = state.atts.reduce((s, a) => s + a.size, 0);
    if (used + file.size > MAX_ATT_TOTAL) { toast(`"${file.name}" was not added: attachments are limited to 10 MB in total`, true); continue; }
    try {
      state.atts.push({ name: file.name, type: file.type || 'application/octet-stream', size: file.size, data: await readBase64(file) });
    } catch (err) { toast(`Could not read "${file.name}"`, true); }
  }
  e.target.value = '';
  renderAtts();
});

function renderAtts() {
  $('#att-list').replaceChildren(...state.atts.map((a, i) => el('span', { class: 'chip' },
    `${a.name} (${fmtSize(a.size)})`,
    el('button', { type: 'button', title: 'Remove', onclick: () => { state.atts.splice(i, 1); renderAtts(); } }, '✕'))));
}

$('#compose-form').addEventListener('submit', async (e) => {
  e.preventDefault();
  const f = e.target;
  if (!f.to.value.trim()) { toast('Please add at least one recipient', true); f.to.focus(); return; }
  if (!f.subject.value.trim() && !confirm('Send this message without a subject?')) return;
  const data = {
    to: f.to.value, cc: f.cc.value, bcc: f.bcc.value, subject: f.subject.value, body: f.body.value,
    att_count: state.atts.length,
  };
  state.atts.forEach((a, i) => {
    data[`att${i}_name`] = a.name;
    data[`att${i}_type`] = a.type;
    data[`att${i}_data`] = a.data;
  });
  const btn = $('#send-btn');
  btn.disabled = true;
  btn.textContent = 'Sending...';
  try {
    const r = await api('/api/send', data);
    show('#compose', false);
    toast(r.warning || `Message sent to ${r.recipients} recipient(s)`, !!r.warning);
    if (state.folder !== 'Local') loadList(true);
  } catch (err) { handleError(err); }
  btn.disabled = false;
  btn.textContent = 'Send';
});

document.addEventListener('keydown', (e) => {
  if (e.key === 'Escape' && !$('#compose').classList.contains('hidden')) closeCompose();
});

init();
