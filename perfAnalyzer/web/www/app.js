// app.js - perf flame graph analysis page: data package upload, job list, flame graphs and reports
'use strict';

const API_UPLOAD = 'cgi-bin/upload.cgi';
const API_JOBS = 'cgi-bin/jobs.cgi';
const API_SYMFS = 'cgi-bin/symfs.cgi';

const STATE_TEXT = { queued: 'Queued', running: 'Processing', done: 'Done', failed: 'Failed' };
const TYPE_TEXT = { capture: 'Capture package', bottleneck: 'Bottleneck results', except: 'Exception log' };
// Tab -> result files it needs
const TAB_FILES = {
  flame: ['flame.svg'],
  memflame: ['flame_mem.svg'],
  offcpuflame: ['flame_offcpu.svg'],
  offcpu: ['offcpu_report.md'],
  perf: ['perf_report.md'],
  bottleneck: ['bottleneck_report.md'],
  except: ['except_report.md'],
  info: ['info.txt'],
  log: [],
};

const $ = (sel) => document.querySelector(sel);

let jobs = [];
let selectedId = null;
let currentTab = null;
let tabPinned = false;      // Stays fixed once the user picks a tab, otherwise chosen automatically from the job state
let shownKey = '';          // State of the content shown in the details pane; reload only when it changes
let pollTimer = null;
let chosenFile = null;
let symfs = { status: { state: 'none' }, pending: [] };  // State of the uploaded symbol table (returned by jobs.cgi?op=list)
let symfsUploading = false;

// ---------------- Helpers ----------------

function esc(s) {
  return String(s).replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
}

function fmtSize(n) {
  if (n == null || n === '') return '';
  n = Number(n);
  if (n < 1024) return n + ' B';
  if (n < 1024 * 1024) return (n / 1024).toFixed(1) + ' KB';
  return (n / 1024 / 1024).toFixed(1) + ' MB';
}

function fileUrl(id, name, download) {
  return `${API_JOBS}?op=file&id=${encodeURIComponent(id)}&name=${encodeURIComponent(name)}${download ? '&download=1' : ''}`;
}

async function api(url, options) {
  const resp = await fetch(url, options);
  let data = null;
  try { data = await resp.json(); } catch (e) { /* not JSON */ }
  if (!resp.ok) throw new Error((data && data.error) || `HTTP ${resp.status}`);
  return data;
}

async function fetchText(url) {
  const resp = await fetch(url, { cache: 'no-store' });
  if (!resp.ok) {
    let msg = `HTTP ${resp.status}`;
    try { msg = (await resp.json()).error || msg; } catch (e) { /* ignore */ }
    throw new Error(msg);
  }
  return resp.text();
}

// ---------------- Markdown rendering (only the syntax used in the reports) ----------------

function inline(text) {
  return text.split(/(`[^`]+`)/).map((part) => {
    if (part.length > 1 && part.startsWith('`') && part.endsWith('`')) return `<code>${esc(part.slice(1, -1))}</code>`;
    // **bold**: must follow line start/whitespace/punctuation (ASCII or Chinese, reports may contain both), so CpcMsg** in a function signature is not taken as bold
    return esc(part).replace(/(^|[\s>\uFF08(\uFF1A:\uFF0C,\u3001])\*\*([^*\s](?:[^*]*?[^*\s])?)\*\*(?=$|[\s\uFF08(\uFF1A:\uFF0C,\u3002\uFF09)\u3001\uFF1B;])/g, '$1<strong>$2</strong>');
  }).join('');
}

function splitRow(line) {
  let s = line.trim();
  if (s.startsWith('|')) s = s.slice(1);
  if (s.endsWith('|')) s = s.slice(0, -1);
  return s.split('|').map((c) => c.trim());
}

const LIST_RE = /^(\s*)([-*+]|\d+[.)])\s+(.*)$/;

function renderMarkdown(md) {
  const lines = md.replace(/\r\n?/g, '\n').split('\n');
  let i = 0;
  let html = '';
  let para = [];
  const flushPara = () => {
    if (para.length) html += '<p>' + para.map(inline).join('<br>') + '</p>';
    para = [];
  };

  // Lists: nesting by indentation; an indented non-list line continues the previous item
  function parseList() {
    const first = lines[i].match(LIST_RE);
    const indent = first[1].length;
    const ordered = /\d/.test(first[2]);
    const start = ordered ? parseInt(first[2], 10) : 1;
    let out = ordered ? (start !== 1 ? `<ol start="${start}">` : '<ol>') : '<ul>';
    let open = false;
    while (i < lines.length) {
      const line = lines[i];
      const m = line.match(LIST_RE);
      if (!m) {
        if (open && line.trim() !== '' && /^\s+/.test(line) && !/^\s*(```|~~~)/.test(line)) {
          out += '<br>' + inline(line.trim());
          i++;
          continue;
        }
        break;
      }
      const ind = m[1].length;
      if (ind < indent) break;
      if (ind > indent) {
        out += parseList();
        continue;
      }
      if (/\d/.test(m[2]) !== ordered) break;
      if (open) out += '</li>';
      out += '<li>' + inline(m[3]);
      open = true;
      i++;
    }
    if (open) out += '</li>';
    return out + (ordered ? '</ol>' : '</ul>');
  }

  while (i < lines.length) {
    const line = lines[i];
    const fence = line.match(/^\s*(```|~~~)/);
    if (fence) {
      flushPara();
      const buf = [];
      i++;
      while (i < lines.length && !lines[i].trim().startsWith(fence[1])) buf.push(lines[i++]);
      i++;
      html += '<pre><code>' + esc(buf.join('\n')) + '</code></pre>';
      continue;
    }
    const h = line.match(/^(#{1,6})\s+(.*)$/);
    if (h) {
      flushPara();
      const n = h[1].length;
      html += `<h${n}>${inline(h[2].replace(/\s+#+\s*$/, ''))}</h${n}>`;
      i++;
      continue;
    }
    if (/^\s*([-*_])(\s*\1){2,}\s*$/.test(line)) {
      flushPara();
      html += '<hr>';
      i++;
      continue;
    }
    if (/^\s*\|/.test(line) && i + 1 < lines.length && /^\s*\|?\s*:?-{3,}:?\s*(\|\s*:?-{3,}:?\s*)*\|?\s*$/.test(lines[i + 1])) {
      flushPara();
      const head = splitRow(line);
      i += 2;
      const rows = [];
      while (i < lines.length && /^\s*\|/.test(lines[i])) rows.push(splitRow(lines[i++]));
      html += '<table><thead><tr>' + head.map((c) => `<th>${inline(c)}</th>`).join('') + '</tr></thead><tbody>' +
        rows.map((r) => '<tr>' + head.map((_, k) => `<td>${inline(r[k] || '')}</td>`).join('') + '</tr>').join('') +
        '</tbody></table>';
      continue;
    }
    if (LIST_RE.test(line)) {
      flushPara();
      html += parseList();
      continue;
    }
    if (/^>\s?/.test(line)) {
      flushPara();
      const buf = [];
      while (i < lines.length && /^>\s?/.test(lines[i])) buf.push(lines[i++].replace(/^>\s?/, ''));
      html += '<blockquote>' + renderMarkdown(buf.join('\n')) + '</blockquote>';
      continue;
    }
    if (line.trim() === '') {
      flushPara();
      i++;
      continue;
    }
    para.push(line.trim());
    i++;
  }
  flushPara();
  return html;
}

// ---------------- Upload ----------------

function chooseFile(file) {
  chosenFile = file || null;
  const drop = $('#drop');
  if (chosenFile) {
    $('#drop-text').textContent = `${chosenFile.name} (${fmtSize(chosenFile.size)})`;
    drop.classList.add('has-file');
  } else {
    $('#drop-text').textContent = 'Drop a .tar.gz here, or click to choose a file';
    drop.classList.remove('has-file');
  }
  $('#upload').disabled = !chosenFile;
  showUploadMsg('', '');
}

function showUploadMsg(text, kind) {
  const el = $('#upload-msg');
  el.hidden = !text;
  el.textContent = text;
  el.className = 'msg ' + (kind || '');
}

// Upload a file (the request body is the file itself), showing progress on the progress bar given by progressSel; when finished calls done(ok, data|error message)
function sendFile(url, file, progressSel, done) {
  const xhr = new XMLHttpRequest();
  const box = $(progressSel);
  const bar = box.querySelector('.bar');
  const text = box.querySelector('.text');
  const started = Date.now();
  bar.style.width = '0';
  text.textContent = '';
  box.hidden = false;

  xhr.upload.onprogress = (e) => {
    if (!e.lengthComputable) return;
    const pct = (e.loaded / e.total) * 100;
    const speed = e.loaded / Math.max((Date.now() - started) / 1000, 0.1);
    bar.style.width = pct.toFixed(1) + '%';
    text.textContent = `${pct.toFixed(0)}%  ${fmtSize(e.loaded)} / ${fmtSize(e.total)}  ${fmtSize(speed)}/s`;
  };
  xhr.onload = () => {
    box.hidden = true;
    let data = null;
    try { data = JSON.parse(xhr.responseText); } catch (e) { /* ignore */ }
    if (xhr.status === 200 && data && data.ok) done(true, data);
    else done(false, (data && data.error) || `HTTP ${xhr.status}`);
  };
  xhr.onerror = () => {
    box.hidden = true;
    done(false, 'Network error');
  };
  xhr.open('POST', url);
  xhr.setRequestHeader('Content-Type', 'application/octet-stream');
  xhr.send(file);
}

function upload() {
  if (!chosenFile) return;
  if (!/\.(tar\.gz|tgz)$/i.test(chosenFile.name) &&
      !confirm(`${chosenFile.name} is not a .tar.gz file. Upload it anyway?`)) return;

  const qs = new URLSearchParams({
    name: chosenFile.name,
    platform: $('#platform').value,
    variant: $('#variant').value,
  });
  $('#upload').disabled = true;
  showUploadMsg('', '');
  sendFile(`${API_UPLOAD}?${qs}`, chosenFile, '#progress', (ok, res) => {
    if (ok) {
      chooseFile(null);
      $('#file').value = '';
      showUploadMsg('Upload complete. Processing in the background; the results are shown automatically when done.', 'ok');
      selectJob(res.id, null);   // Show the log while processing, switch to the flame graph automatically when done
      loadJobs();
    } else {
      showUploadMsg('Upload failed: ' + res, 'error');
      $('#upload').disabled = !chosenFile;
    }
  });
}

// ---------------- Symbol table (<rootfs>.syms.tar.gz generated by the G4 build) ----------------

function showSymfsMsg(text, kind) {
  const el = $('#symfs-msg');
  el.hidden = !text;
  el.textContent = text;
  el.className = 'msg ' + (kind || '');
}

function symfsBusy() {
  return symfsUploading || symfs.pending.length > 0 || !!symfs.status.busy;
}

function renderSymfs() {
  const s = symfs.status || {};
  const lines = [];
  if (s.busy) {
    lines.push(`<span class="dot busy"></span>${esc(s.busy)}...`);
  } else if (s.state === 'ready') {
    lines.push(`<span class="dot ready"></span>Using uploaded <strong>${esc(s.name || '')}</strong>`);
    lines.push(`<span class="muted">${esc(s.files || '?')} files, ${esc(s.mb || '?')} MB · added ${esc(s.installed || '')}</span>`);
  } else {
    lines.push('<span class="dot"></span>Not added: flame graphs show only kernel function names, user-space function names cannot be resolved');
  }
  for (const p of symfs.pending) {
    const what = p.op === 'add' ? `Add ${(p.meta && p.meta.name) || ''} (${fmtSize(p.meta && p.meta.size)})` : 'Delete';
    lines.push(`<span class="muted">Queued: ${esc(what)}</span>`);
  }
  $('#symfs-info').innerHTML = lines.join('<br>');
  $('#symfs-info').classList.remove('muted');

  // Error of the last operation (cleared when the next operation starts)
  if (s.error) showSymfsMsg(s.error, 'error');
  else if (!symfsBusy()) showSymfsMsg('', '');   // Hints such as "extracting in the background" are cleared when processing finishes

  const hasDir = s.state === 'ready' || symfs.pending.some((p) => p.op === 'add');
  $('#symfs-add').disabled = symfsUploading;
  $('#symfs-add').textContent = s.state === 'ready' ? 'Replace' : 'Add';
  $('#symfs-del').disabled = symfsUploading || !hasDir || symfs.pending.some((p) => p.op === 'del') || s.busy === 'Deleting';
}

function addSymfs(file) {
  if (!file) return;
  if (!/\.syms\.tar\.gz$/i.test(file.name) &&
      !confirm(`${file.name} does not look like a symbol table package (<rootfs>.syms.tar.gz generated by the G4 build). Upload it anyway?`)) return;
  if (symfs.status.state === 'ready' &&
      !confirm(`Replace the current symbol table (${symfs.status.name || ''}) with ${file.name}?`)) return;
  symfsUploading = true;
  showSymfsMsg('', '');
  renderSymfs();
  sendFile(`${API_SYMFS}?op=add&name=${encodeURIComponent(file.name)}`, file, '#symfs-progress', (ok, res) => {
    symfsUploading = false;
    $('#symfs-file').value = '';
    if (ok) showSymfsMsg('Upload complete. Extracting in the background; new jobs will use it when done.', 'ok');
    else showSymfsMsg('Upload failed: ' + res, 'error');
    loadJobs();
  });
}

async function deleteSymfs() {
  if (!confirm('Delete the uploaded symbol table? Later jobs will not be able to resolve user-space function names.')) return;
  try {
    await api(`${API_SYMFS}?op=delete`, { method: 'POST' });
    showSymfsMsg('', '');
  } catch (e) {
    showSymfsMsg('Delete failed: ' + e.message, 'error');
  }
  loadJobs();
}

// ---------------- Job list ----------------

function jobById(id) {
  return jobs.find((j) => j.id === id);
}

function outputsOf(job) {
  const s = (job && job.status && job.status.outputs) || '';
  return s ? s.split(',') : [];
}

async function loadJobs() {
  clearTimeout(pollTimer);
  // No requests while the page is in the background; refresh at once when it comes back to the foreground (visibilitychange)
  if (document.hidden) {
    pollTimer = setTimeout(loadJobs, 5000);
    return;
  }
  try {
    const data = await api(`${API_JOBS}?op=list`, { cache: 'no-store' });
    jobs = data.jobs || [];
    if (data.maxUploadMb) $('#limit').textContent = `Max ${data.maxUploadMb} MB.`;
    if (data.maxSymfsMb) $('#symfs-limit').textContent = `Max ${data.maxSymfsMb} MB.`;
    if (data.symfs) symfs = { status: data.symfs.status || { state: 'none' }, pending: data.symfs.pending || [] };
    renderSymfs();
    renderJobs();
    $('#jobs-state').textContent = '';
    if (selectedId) renderDetail(false);
  } catch (e) {
    $('#jobs-state').textContent = 'Load failed: ' + e.message;
  }
  // Refresh every 2 s while jobs are queued or processing, otherwise every 30 s
  const busy = symfsBusy() || jobs.some((j) => ['queued', 'running'].includes(j.status && j.status.state));
  pollTimer = setTimeout(loadJobs, busy ? 2000 : 30000);
}

function renderJobs() {
  const box = $('#jobs');
  // Clear: enabled when there are jobs that can be deleted (not processing)
  $('#clear-jobs').disabled = !jobs.some((j) => (j.status && j.status.state) !== 'running');
  if (!jobs.length) {
    box.innerHTML = '<div class="muted pad">No jobs yet. Upload a data package first.</div>';
    return;
  }
  box.innerHTML = jobs.map((j) => {
    const st = (j.status && j.status.state) || 'queued';
    const m = j.meta || {};
    const type = TYPE_TEXT[j.status && j.status.type] || '';
    const step = st === 'running' ? ` · ${j.status.step || ''}` : '';
    return `<div class="job${j.id === selectedId ? ' selected' : ''}" data-id="${esc(j.id)}">
      <span class="name">${esc(m.name || j.id)}</span>
      <span class="badge ${st}">${STATE_TEXT[st] || st}</span>
      <button type="button" class="job-del" title="${st === 'running' ? 'Processing, can be deleted when done' : 'Delete this job'}"${st === 'running' ? ' disabled' : ''}>Delete</button>
      <span class="sub">${esc(m.uploaded || '')} · ${fmtSize(m.size)}${type ? ' · ' + type : ''}${esc(step)}</span>
    </div>`;
  }).join('');
}

// ---------------- Details ----------------

function defaultTab(job) {
  const outs = outputsOf(job);
  if (outs.includes('flame.svg')) return 'flame';
  if (outs.includes('bottleneck_report.md')) return 'bottleneck';
  if (outs.includes('perf_report.md')) return 'perf';
  if (outs.includes('except_report.md')) return 'except';
  return 'log';
}

function tabEnabled(job, tab) {
  const need = TAB_FILES[tab];
  if (!need) return false;   // Unknown tab (old tab name in a link, old cached page)
  return need.length === 0 || need.every((f) => outputsOf(job).includes(f));
}

function selectJob(id, tab) {
  selectedId = id;
  currentTab = tab || null;
  tabPinned = !!tab;
  shownKey = '';
  const params = new URLSearchParams({ job: id });
  if (tab) params.set('tab', tab);
  history.replaceState(null, '', '#' + params);
  renderJobs();
  renderDetail(true);
}

function renderDetail(force) {
  const job = jobById(selectedId);
  $('#detail-empty').hidden = !!job;
  $('#detail-body').hidden = !job;
  if (!job) {
    if (selectedId && jobs.length) $('#detail-empty').textContent = 'Job not found (it may have been deleted).';
    return;
  }
  const m = job.meta || {};
  const s = job.status || {};
  const st = s.state || 'queued';

  $('#d-name').textContent = m.name || job.id;
  const platform = m.platform && m.platform !== 'auto' ? ` · Platform ${m.platform.toUpperCase()}${m.platform === 'e3' ? ' ' + (m.variant || '') : ''}` : '';
  $('#d-sub').innerHTML = `${esc(job.id)} · uploaded ${esc(m.uploaded || '')} · ${fmtSize(m.size)}` +
    `${s.type ? ' · ' + esc(TYPE_TEXT[s.type] || s.type) : ''}${esc(platform)}` +
    `${s.symfs ? ' · Symbols: ' + esc(s.symfs) : ''}` +
    `${s.finished ? ' · finished ' + esc(s.finished) : ''}` +
    ` · <button id="d-delete" type="button" class="danger"${st === 'running' ? ' disabled' : ''}>Delete</button>`;
  $('#d-delete').onclick = () => deleteJob(job.id);

  const badge = $('#d-state');
  badge.className = 'badge ' + st;
  badge.textContent = (STATE_TEXT[st] || st) + (st === 'running' && s.step ? `: ${s.step}` : '');

  $('#d-error').hidden = !s.error;
  $('#d-error').textContent = s.error ? 'Error: ' + s.error : '';
  $('#d-warn').hidden = !s.warnings;
  $('#d-warn').textContent = s.warnings || '';
  // Notes: not problems, e.g. no memory flame graph because there were no page faults during the capture
  $('#d-note').hidden = !s.notes;
  $('#d-note').textContent = s.notes || '';

  if (!tabPinned || !currentTab || !tabEnabled(job, currentTab)) currentTab = defaultTab(job);
  document.querySelectorAll('#tabs a').forEach((a) => {
    const t = a.dataset.tab;
    a.classList.toggle('active', t === currentTab);
    a.classList.toggle('disabled', !tabEnabled(job, t));
  });

  // Reload the tab content only when the state, step or results change (the processing log refreshes with each poll while processing)
  const key = [job.id, currentTab, st, s.outputs || '', currentTab === 'log' ? s.updated : ''].join('|');
  if (force || key !== shownKey) {
    shownKey = key;
    loadTab(job, currentTab);
  }
}

// Flame graph zoom: the SVG generated by flamegraph.pl has a fixed width (1200); set the root element's CSS width/height by the scale (it has a viewBox, so the content scales with it).
// Do not change the width attribute: the script inside the SVG uses it for click-to-zoom, and changing it misaligns. The iframe has the same origin as the page, so its document can be accessed directly.
// The scale is kept when switching jobs or tabs: 'fit' means fit to width, otherwise a number
const ZOOM_STEPS = [0.25, 0.33, 0.5, 0.67, 0.75, 0.9, 1, 1.1, 1.25, 1.5, 1.75, 2, 2.5, 3, 4];
let flameZoom = 'fit';
try { const z = localStorage.getItem('perfweb.flameZoom'); if (z) flameZoom = z === 'fit' ? 'fit' : (parseFloat(z) || 'fit'); } catch (e) { /* no local storage */ }

function setupFlameZoom(body) {
  const frame = body.querySelector('.flame-frame');
  const level = body.querySelector('.zoom-level');
  let base = null; // original SVG width/height
  let current = 1;

  const svgEl = () => {
    try {
      const d = frame.contentDocument;
      return d && d.documentElement && d.documentElement.tagName.toLowerCase() === 'svg' ? d.documentElement : null;
    } catch (e) { return null; }
  };
  const fitScale = () => {
    let w = frame.clientWidth;
    // When the height exceeds the view area there is a vertical scrollbar; leave room for its width
    if (base.h * (w / base.w) > frame.clientHeight) w -= 18;
    return Math.max(0.1, w / base.w);
  };
  const apply = () => {
    const el = svgEl();
    if (!el || !base) return;
    current = flameZoom === 'fit' ? fitScale() : flameZoom;
    el.style.width = Math.round(base.w * current) + 'px';
    el.style.height = Math.round(base.h * current) + 'px';
    level.textContent = Math.round(current * 100) + '%' + (flameZoom === 'fit' ? ' (fit width)' : '');
    try { localStorage.setItem('perfweb.flameZoom', String(flameZoom)); } catch (e) { /* no local storage */ }
  };

  const init = () => {
    const el = svgEl();
    if (!el) return;
    const vb = el.viewBox && el.viewBox.baseVal;
    base = vb && vb.width ? { w: vb.width, h: vb.height }
      : { w: el.width.baseVal.value || 1200, h: el.height.baseVal.value || 600 };
    apply();
  };
  frame.addEventListener('load', init);
  // If already loaded (cached), the load event may have been missed
  try { if (frame.contentDocument && frame.contentDocument.readyState === 'complete') init(); } catch (e) { /* cross-origin */ }
  body.querySelector('.zoom-tools').addEventListener('click', (e) => {
    const b = e.target.closest('button[data-zoom]');
    if (!b || !base) return;
    const op = b.dataset.zoom;
    if (op === 'fit') flameZoom = 'fit';
    else if (op === 'in') flameZoom = ZOOM_STEPS.find((z) => z > current + 0.001) || ZOOM_STEPS[ZOOM_STEPS.length - 1];
    else flameZoom = [...ZOOM_STEPS].reverse().find((z) => z < current - 0.001) || ZOOM_STEPS[0];
    apply();
  });
  // In fit-width mode, follow window size changes
  const ro = new ResizeObserver(() => { if (flameZoom === 'fit' && document.body.contains(frame)) apply(); });
  ro.observe(frame);
  const stop = new MutationObserver(() => { if (!document.body.contains(frame)) { ro.disconnect(); stop.disconnect(); } });
  stop.observe(body, { childList: true });
}

async function loadTab(job, tab) {
  const body = $('#tab-body');
  const id = job.id;
  const stillShown = () => selectedId === id && currentTab === tab;
  try {
    if (tab === 'flame' || tab === 'memflame' || tab === 'offcpuflame') {
      const svg = { flame: 'flame.svg', memflame: 'flame_mem.svg', offcpuflame: 'flame_offcpu.svg' }[tab];
      const hint = {
        flame: 'Width is the share of CPU time',
        memflame: 'Each sample is one page fault (first write to a new memory page, 4 KB); width is the amount of newly used memory. The top frames are mostly memset/memcpy; look down to see who called them',
        offcpuflame: 'Width is the time threads spent off CPU (us): waiting for locks, IO, events, timers, and for the CPU after preemption. Idle threads waiting for events are also wide; focus on places that should not wait, such as locks (futex), IO and page faults. Only switches with a call stack are counted (1 in every N with -C N)',
      }[tab];
      body.innerHTML = `<div class="tab-tools">
          <span class="muted">Click a function to zoom in, Ctrl+F to search; ${hint}</span><span class="spacer"></span>
          <span class="zoom-tools">
            <button type="button" data-zoom="out" title="Zoom out">−</button>
            <span class="zoom-level" title="Current zoom level">100%</span>
            <button type="button" data-zoom="in" title="Zoom in">+</button>
            <button type="button" data-zoom="fit" title="Scale to the width of the view area">Fit width</button>
          </span>
          <a href="${fileUrl(id, svg)}" target="_blank" rel="noopener"><button type="button">Open in new window</button></a>
          <a href="${fileUrl(id, svg, true)}"><button type="button">Download SVG</button></a>
        </div>
        <iframe class="flame-frame" src="${fileUrl(id, svg)}" title="Flame graph"></iframe>`;
      setupFlameZoom(body);
      return;
    }
    if (tab === 'perf' || tab === 'bottleneck' || tab === 'offcpu' || tab === 'except') {
      const name = { perf: 'perf_report.md', bottleneck: 'bottleneck_report.md', offcpu: 'offcpu_report.md',
        except: 'except_report.md' }[tab];
      body.innerHTML = '<div class="muted">Loading...</div>';
      const text = await fetchText(fileUrl(id, name));
      if (!stillShown()) return;
      body.innerHTML = `<div class="tab-tools"><span class="spacer"></span>
          <a href="${fileUrl(id, name, true)}"><button type="button">Download ${name}</button></a></div>
        <div class="md">${renderMarkdown(text)}</div>`;
      return;
    }
    if (tab === 'info') {
      const text = await fetchText(fileUrl(id, 'info.txt'));
      if (!stillShown()) return;
      body.innerHTML = `<pre class="log">${esc(text)}</pre>`;
      return;
    }
    // Processing log: worker.log + gen_flame.log (queued jobs have no log yet)
    const parts = [];
    for (const name of ['worker.log', 'gen_flame.log', 'gen_flame_mem.log', 'gen_flame_offcpu.log']) {
      try {
        parts.push(`<div class="log-title">${name}</div><pre class="log">${esc(await fetchText(fileUrl(id, name)))}</pre>`);
      } catch (e) { /* file does not exist yet */ }
    }
    if (!stillShown()) return;
    const st = job.status && job.status.state;
    body.innerHTML = parts.join('') ||
      `<div class="muted">${st === 'queued' ? 'Job queued, waiting for background processing...' : 'No log.'}</div>`;
  } catch (e) {
    if (stillShown()) body.innerHTML = `<div class="msg error">Load failed: ${esc(e.message)}</div>`;
  }
}

async function deleteJob(id) {
  const job = jobById(id);
  const name = (job && job.meta && job.meta.name) || id;
  if (!confirm(`Delete job ${name} and all its results?`)) return;
  try {
    await api(API_JOBS, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ op: 'delete', id }),
    });
    if (selectedId === id) clearSelection();
    loadJobs();
  } catch (e) {
    alert('Delete failed: ' + e.message);
  }
}

function clearSelection() {
  selectedId = null;
  history.replaceState(null, '', '#');
  $('#detail-empty').textContent = 'Select a job on the left to view its flame graphs and reports.';
}

async function clearJobs() {
  const n = jobs.filter((j) => (j.status && j.status.state) !== 'running').length;
  const running = jobs.length - n;
  if (!confirm(`Delete all ${n} jobs and their results (including queued ones)?` +
      (running ? `\n${running} jobs being processed will not be deleted.` : ''))) return;
  try {
    const r = await api(API_JOBS, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ op: 'clear' }),
    });
    const sel = jobById(selectedId);
    if (sel && (sel.status && sel.status.state) !== 'running') clearSelection();
    let msg = `Deleted ${r.deleted} jobs`;
    if (r.running) msg += `, kept ${r.running} jobs being processed`;
    if (r.failed) msg += `, ${r.failed} could not be deleted (processing may have just started), try again later`;
    $('#jobs-state').textContent = msg;
    await loadJobs();
    $('#jobs-state').textContent = msg;
  } catch (e) {
    alert('Clear failed: ' + e.message);
  }
}

// ---------------- Initialization ----------------

// Version info (version.json: version, author; build is added at install time)
async function loadVersion() {
  try {
    const resp = await fetch('version.json', { cache: 'no-store' });
    if (!resp.ok) return;
    const v = await resp.json();
    const parts = [];
    if (v.version) parts.push('Version ' + v.version);
    if (v.build) parts.push('installed ' + v.build);
    if (v.author) parts.push('author ' + v.author);
    $('#version').textContent = parts.join(' · ');
  } catch (e) { /* show nothing when there is no version info */ }
}

function init() {
  loadVersion();
  const fileInput = $('#file');
  const drop = $('#drop');
  fileInput.addEventListener('change', () => chooseFile(fileInput.files[0]));
  drop.addEventListener('keydown', (e) => {
    if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); fileInput.click(); }
  });
  ['dragenter', 'dragover'].forEach((ev) => drop.addEventListener(ev, (e) => {
    e.preventDefault();
    drop.classList.add('over');
  }));
  ['dragleave', 'drop'].forEach((ev) => drop.addEventListener(ev, (e) => {
    e.preventDefault();
    drop.classList.remove('over');
  }));
  drop.addEventListener('drop', (e) => {
    if (e.dataTransfer.files.length) chooseFile(e.dataTransfer.files[0]);
  });

  $('#platform').addEventListener('change', () => { $('#variant-wrap').hidden = $('#platform').value !== 'e3'; });
  $('#upload').addEventListener('click', upload);
  $('#refresh').addEventListener('click', loadJobs);
  $('#symfs-add').addEventListener('click', () => $('#symfs-file').click());
  $('#symfs-file').addEventListener('change', () => addSymfs($('#symfs-file').files[0]));
  $('#symfs-del').addEventListener('click', deleteSymfs);

  $('#clear-jobs').addEventListener('click', clearJobs);
  $('#jobs').addEventListener('click', (e) => {
    const del = e.target.closest('.job-del');
    if (del) {
      deleteJob(del.closest('.job').dataset.id);
      return;
    }
    const row = e.target.closest('.job');
    if (row) selectJob(row.dataset.id, null);
  });
  $('#tabs').addEventListener('click', (e) => {
    const a = e.target.closest('a[data-tab]');
    if (!a || a.classList.contains('disabled')) return;
    selectJob(selectedId, a.dataset.tab);
  });
  document.addEventListener('visibilitychange', () => { if (!document.hidden) loadJobs(); });

  // #job=<id>&tab=<tab>: restored on page reload or from a shared link
  const params = new URLSearchParams(location.hash.slice(1));
  if (params.get('job')) {
    selectedId = params.get('job');
    currentTab = TAB_FILES[params.get('tab')] ? params.get('tab') : null;
    tabPinned = !!currentTab;
  }
  loadJobs();
}

init();
