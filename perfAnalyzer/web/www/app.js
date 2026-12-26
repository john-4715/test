// app.js - perf 火焰图分析页面：上传数据包、任务列表、火焰图和报告展示
'use strict';

const API_UPLOAD = 'cgi-bin/upload.cgi';
const API_JOBS = 'cgi-bin/jobs.cgi';
const API_SYMFS = 'cgi-bin/symfs.cgi';

const STATE_TEXT = { queued: '排队中', running: '处理中', done: '完成', failed: '失败' };
const TYPE_TEXT = { capture: '采集包', bottleneck: '瓶颈结果', except: '异常日志' };
// 标签页 → 需要的结果文件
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
let tabPinned = false;      // 用户手动选过标签后保持不变，否则随任务状态自动选择
let shownKey = '';          // 当前详情页显示的内容对应的状态，变化时才重新加载
let pollTimer = null;
let chosenFile = null;
let symfs = { status: { state: 'none' }, pending: [] };  // 上传的符号表状态（jobs.cgi?op=list 返回）
let symfsUploading = false;

// ---------------- 工具 ----------------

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
  try { data = await resp.json(); } catch (e) { /* 非 JSON */ }
  if (!resp.ok) throw new Error((data && data.error) || `HTTP ${resp.status}`);
  return data;
}

async function fetchText(url) {
  const resp = await fetch(url, { cache: 'no-store' });
  if (!resp.ok) {
    let msg = `HTTP ${resp.status}`;
    try { msg = (await resp.json()).error || msg; } catch (e) { /* 忽略 */ }
    throw new Error(msg);
  }
  return resp.text();
}

// ---------------- Markdown 渲染（只支持报告中用到的语法） ----------------

function inline(text) {
  return text.split(/(`[^`]+`)/).map((part) => {
    if (part.length > 1 && part.startsWith('`') && part.endsWith('`')) return `<code>${esc(part.slice(1, -1))}</code>`;
    // **加粗**：前面是行首/空白/标点，避免把函数签名里的 CpcMsg** 当成加粗
    return esc(part).replace(/(^|[\s>（(：:，,、])\*\*([^*\s](?:[^*]*?[^*\s])?)\*\*(?=$|[\s（(：:，,。）)、；;])/g, '$1<strong>$2</strong>');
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

  // 列表：按缩进处理嵌套，缩进的非列表行作为上一项的续行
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

// ---------------- 上传 ----------------

function chooseFile(file) {
  chosenFile = file || null;
  const drop = $('#drop');
  if (chosenFile) {
    $('#drop-text').textContent = `${chosenFile.name}（${fmtSize(chosenFile.size)}）`;
    drop.classList.add('has-file');
  } else {
    $('#drop-text').textContent = '拖放 .tar.gz 到这里，或点击选择文件';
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

// 上传文件（请求体就是文件本身），在 progressSel 指定的进度条上显示进度；完成后调用 done(ok, data|错误信息)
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
    try { data = JSON.parse(xhr.responseText); } catch (e) { /* 忽略 */ }
    if (xhr.status === 200 && data && data.ok) done(true, data);
    else done(false, (data && data.error) || `HTTP ${xhr.status}`);
  };
  xhr.onerror = () => {
    box.hidden = true;
    done(false, '网络错误');
  };
  xhr.open('POST', url);
  xhr.setRequestHeader('Content-Type', 'application/octet-stream');
  xhr.send(file);
}

function upload() {
  if (!chosenFile) return;
  if (!/\.(tar\.gz|tgz)$/i.test(chosenFile.name) &&
      !confirm(`${chosenFile.name} 不是 .tar.gz 文件，仍要上传吗？`)) return;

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
      showUploadMsg('上传完成，正在后台处理，处理完成后会自动显示结果。', 'ok');
      selectJob(res.id, null);   // 处理中显示日志，完成后自动切到火焰图
      loadJobs();
    } else {
      showUploadMsg('上传失败：' + res, 'error');
      $('#upload').disabled = !chosenFile;
    }
  });
}

// ---------------- 符号表（G4 编译生成的 <rootfs>.syms.tar.gz） ----------------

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
    lines.push(`<span class="dot busy"></span>${esc(s.busy)}…`);
  } else if (s.state === 'ready') {
    lines.push(`<span class="dot ready"></span>使用上传的 <strong>${esc(s.name || '')}</strong>`);
    lines.push(`<span class="muted">${esc(s.files || '?')} 个文件，${esc(s.mb || '?')} MB · 添加于 ${esc(s.installed || '')}</span>`);
  } else {
    lines.push('<span class="dot"></span>未添加：火焰图中只有内核函数名，用户态函数名无法解析');
  }
  for (const p of symfs.pending) {
    const what = p.op === 'add' ? `添加 ${(p.meta && p.meta.name) || ''}（${fmtSize(p.meta && p.meta.size)}）` : '删除';
    lines.push(`<span class="muted">排队中：${esc(what)}</span>`);
  }
  $('#symfs-info').innerHTML = lines.join('<br>');
  $('#symfs-info').classList.remove('muted');

  // 上次操作的错误（下次操作开始时清除）
  if (s.error) showSymfsMsg(s.error, 'error');
  else if (!symfsBusy()) showSymfsMsg('', '');   // “后台正在解压”等提示在处理完成后清除

  const hasDir = s.state === 'ready' || symfs.pending.some((p) => p.op === 'add');
  $('#symfs-add').disabled = symfsUploading;
  $('#symfs-add').textContent = s.state === 'ready' ? '替换' : '添加';
  $('#symfs-del').disabled = symfsUploading || !hasDir || symfs.pending.some((p) => p.op === 'del') || s.busy === '正在删除';
}

function addSymfs(file) {
  if (!file) return;
  if (!/\.syms\.tar\.gz$/i.test(file.name) &&
      !confirm(`${file.name} 看起来不是符号表包（G4 编译生成的 <rootfs>.syms.tar.gz），仍要上传吗？`)) return;
  if (symfs.status.state === 'ready' &&
      !confirm(`用 ${file.name} 替换当前的符号表（${symfs.status.name || ''}）？`)) return;
  symfsUploading = true;
  showSymfsMsg('', '');
  renderSymfs();
  sendFile(`${API_SYMFS}?op=add&name=${encodeURIComponent(file.name)}`, file, '#symfs-progress', (ok, res) => {
    symfsUploading = false;
    $('#symfs-file').value = '';
    if (ok) showSymfsMsg('上传完成，后台正在解压，完成后新任务会使用它。', 'ok');
    else showSymfsMsg('上传失败：' + res, 'error');
    loadJobs();
  });
}

async function deleteSymfs() {
  if (!confirm('删除上传的符号表？之后的任务将无法解析用户态函数名。')) return;
  try {
    await api(`${API_SYMFS}?op=delete`, { method: 'POST' });
    showSymfsMsg('', '');
  } catch (e) {
    showSymfsMsg('删除失败：' + e.message, 'error');
  }
  loadJobs();
}

// ---------------- 任务列表 ----------------

function jobById(id) {
  return jobs.find((j) => j.id === id);
}

function outputsOf(job) {
  const s = (job && job.status && job.status.outputs) || '';
  return s ? s.split(',') : [];
}

async function loadJobs() {
  clearTimeout(pollTimer);
  // 页面在后台时不请求，回到前台（visibilitychange）立即刷新
  if (document.hidden) {
    pollTimer = setTimeout(loadJobs, 5000);
    return;
  }
  try {
    const data = await api(`${API_JOBS}?op=list`, { cache: 'no-store' });
    jobs = data.jobs || [];
    if (data.maxUploadMb) $('#limit').textContent = `最大 ${data.maxUploadMb} MB。`;
    if (data.maxSymfsMb) $('#symfs-limit').textContent = `最大 ${data.maxSymfsMb} MB。`;
    if (data.symfs) symfs = { status: data.symfs.status || { state: 'none' }, pending: data.symfs.pending || [] };
    renderSymfs();
    renderJobs();
    $('#jobs-state').textContent = '';
    if (selectedId) renderDetail(false);
  } catch (e) {
    $('#jobs-state').textContent = '加载失败：' + e.message;
  }
  // 有排队或处理中的任务时 2 秒刷新一次，否则 30 秒
  const busy = symfsBusy() || jobs.some((j) => ['queued', 'running'].includes(j.status && j.status.state));
  pollTimer = setTimeout(loadJobs, busy ? 2000 : 30000);
}

function renderJobs() {
  const box = $('#jobs');
  // 清空：有可删除的任务（非处理中）时可用
  $('#clear-jobs').disabled = !jobs.some((j) => (j.status && j.status.state) !== 'running');
  if (!jobs.length) {
    box.innerHTML = '<div class="muted pad">还没有任务，先上传一个数据包。</div>';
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
      <button type="button" class="job-del" title="${st === 'running' ? '处理中，完成后才能删除' : '删除该任务'}"${st === 'running' ? ' disabled' : ''}>删除</button>
      <span class="sub">${esc(m.uploaded || '')} · ${fmtSize(m.size)}${type ? ' · ' + type : ''}${esc(step)}</span>
    </div>`;
  }).join('');
}

// ---------------- 详情 ----------------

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
  if (!need) return false;   // 未知的标签（链接中的旧标签名、缓存的旧页面）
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
    if (selectedId && jobs.length) $('#detail-empty').textContent = '任务不存在（可能已被删除）。';
    return;
  }
  const m = job.meta || {};
  const s = job.status || {};
  const st = s.state || 'queued';

  $('#d-name').textContent = m.name || job.id;
  const platform = m.platform && m.platform !== 'auto' ? ` · 平台 ${m.platform.toUpperCase()}${m.platform === 'e3' ? ' ' + (m.variant || '') : ''}` : '';
  $('#d-sub').innerHTML = `${esc(job.id)} · 上传于 ${esc(m.uploaded || '')} · ${fmtSize(m.size)}` +
    `${s.type ? ' · ' + esc(TYPE_TEXT[s.type] || s.type) : ''}${esc(platform)}` +
    `${s.symfs ? ' · 符号：' + esc(s.symfs) : ''}` +
    `${s.finished ? ' · 完成于 ' + esc(s.finished) : ''}` +
    ` · <button id="d-delete" type="button" class="danger"${st === 'running' ? ' disabled' : ''}>删除</button>`;
  $('#d-delete').onclick = () => deleteJob(job.id);

  const badge = $('#d-state');
  badge.className = 'badge ' + st;
  badge.textContent = (STATE_TEXT[st] || st) + (st === 'running' && s.step ? `：${s.step}` : '');

  $('#d-error').hidden = !s.error;
  $('#d-error').textContent = s.error ? '错误：' + s.error : '';
  $('#d-warn').hidden = !s.warnings;
  $('#d-warn').textContent = s.warnings || '';
  // 说明：不是问题，例如采集期间没有缺页所以没有内存火焰图
  $('#d-note').hidden = !s.notes;
  $('#d-note').textContent = s.notes || '';

  if (!tabPinned || !currentTab || !tabEnabled(job, currentTab)) currentTab = defaultTab(job);
  document.querySelectorAll('#tabs a').forEach((a) => {
    const t = a.dataset.tab;
    a.classList.toggle('active', t === currentTab);
    a.classList.toggle('disabled', !tabEnabled(job, t));
  });

  // 状态、步骤或结果变化时才重新加载标签页内容（处理日志在处理中时随轮询刷新）
  const key = [job.id, currentTab, st, s.outputs || '', currentTab === 'log' ? s.updated : ''].join('|');
  if (force || key !== shownKey) {
    shownKey = key;
    loadTab(job, currentTab);
  }
}

// 火焰图缩放：flamegraph.pl 生成的 SVG 宽度固定（1200），按比例设置根元素的 CSS 宽高（有 viewBox，内容随之缩放）。
// 不改 width 属性：SVG 内的脚本用它计算点击放大，改了会错位。iframe 与页面同源，可以直接操作其中的文档。
// 比例在切换任务、标签时保留：'fit' 为适应宽度，否则为数字
const ZOOM_STEPS = [0.25, 0.33, 0.5, 0.67, 0.75, 0.9, 1, 1.1, 1.25, 1.5, 1.75, 2, 2.5, 3, 4];
let flameZoom = 'fit';
try { const z = localStorage.getItem('perfweb.flameZoom'); if (z) flameZoom = z === 'fit' ? 'fit' : (parseFloat(z) || 'fit'); } catch (e) { /* 无本地存储 */ }

function setupFlameZoom(body) {
  const frame = body.querySelector('.flame-frame');
  const level = body.querySelector('.zoom-level');
  let base = null; // SVG 原始宽高
  let current = 1;

  const svgEl = () => {
    try {
      const d = frame.contentDocument;
      return d && d.documentElement && d.documentElement.tagName.toLowerCase() === 'svg' ? d.documentElement : null;
    } catch (e) { return null; }
  };
  const fitScale = () => {
    let w = frame.clientWidth;
    // 高度超出显示区域时会有竖向滚动条，留出它的宽度
    if (base.h * (w / base.w) > frame.clientHeight) w -= 18;
    return Math.max(0.1, w / base.w);
  };
  const apply = () => {
    const el = svgEl();
    if (!el || !base) return;
    current = flameZoom === 'fit' ? fitScale() : flameZoom;
    el.style.width = Math.round(base.w * current) + 'px';
    el.style.height = Math.round(base.h * current) + 'px';
    level.textContent = Math.round(current * 100) + '%' + (flameZoom === 'fit' ? '（适应宽度）' : '');
    try { localStorage.setItem('perfweb.flameZoom', String(flameZoom)); } catch (e) { /* 无本地存储 */ }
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
  // 已经加载完（缓存）时 load 可能已经错过
  try { if (frame.contentDocument && frame.contentDocument.readyState === 'complete') init(); } catch (e) { /* 跨域 */ }
  body.querySelector('.zoom-tools').addEventListener('click', (e) => {
    const b = e.target.closest('button[data-zoom]');
    if (!b || !base) return;
    const op = b.dataset.zoom;
    if (op === 'fit') flameZoom = 'fit';
    else if (op === 'in') flameZoom = ZOOM_STEPS.find((z) => z > current + 0.001) || ZOOM_STEPS[ZOOM_STEPS.length - 1];
    else flameZoom = [...ZOOM_STEPS].reverse().find((z) => z < current - 0.001) || ZOOM_STEPS[0];
    apply();
  });
  // 适应宽度时随窗口大小变化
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
        flame: '宽度代表占用 CPU 的比例',
        memflame: '每个样本是一次缺页（第一次写入一页新内存，4 KB），宽度代表新占用内存的多少；最上层多为 memset/memcpy，往下看是谁调用的',
        offcpuflame: '宽度代表线程离开 CPU 的时间（微秒）：等锁、IO、事件、定时器，以及被抢占后等 CPU；空闲线程等事件也很宽，重点看锁（futex）、IO、缺页等不该等的位置。只统计带调用栈的切换（-C N 时每 N 次 1 次）',
      }[tab];
      body.innerHTML = `<div class="tab-tools">
          <span class="muted">点击函数放大，Ctrl+F 搜索；${hint}</span><span class="spacer"></span>
          <span class="zoom-tools">
            <button type="button" data-zoom="out" title="缩小">−</button>
            <span class="zoom-level" title="当前显示比例">100%</span>
            <button type="button" data-zoom="in" title="放大">+</button>
            <button type="button" data-zoom="fit" title="按显示区域宽度缩放">适应宽度</button>
          </span>
          <a href="${fileUrl(id, svg)}" target="_blank" rel="noopener"><button type="button">新窗口打开</button></a>
          <a href="${fileUrl(id, svg, true)}"><button type="button">下载 SVG</button></a>
        </div>
        <iframe class="flame-frame" src="${fileUrl(id, svg)}" title="火焰图"></iframe>`;
      setupFlameZoom(body);
      return;
    }
    if (tab === 'perf' || tab === 'bottleneck' || tab === 'offcpu' || tab === 'except') {
      const name = { perf: 'perf_report.md', bottleneck: 'bottleneck_report.md', offcpu: 'offcpu_report.md',
        except: 'except_report.md' }[tab];
      body.innerHTML = '<div class="muted">正在加载…</div>';
      const text = await fetchText(fileUrl(id, name));
      if (!stillShown()) return;
      body.innerHTML = `<div class="tab-tools"><span class="spacer"></span>
          <a href="${fileUrl(id, name, true)}"><button type="button">下载 ${name}</button></a></div>
        <div class="md">${renderMarkdown(text)}</div>`;
      return;
    }
    if (tab === 'info') {
      const text = await fetchText(fileUrl(id, 'info.txt'));
      if (!stillShown()) return;
      body.innerHTML = `<pre class="log">${esc(text)}</pre>`;
      return;
    }
    // 处理日志：worker.log + gen_flame.log（排队中的任务还没有日志）
    const parts = [];
    for (const name of ['worker.log', 'gen_flame.log', 'gen_flame_mem.log', 'gen_flame_offcpu.log']) {
      try {
        parts.push(`<div class="log-title">${name}</div><pre class="log">${esc(await fetchText(fileUrl(id, name)))}</pre>`);
      } catch (e) { /* 文件还不存在 */ }
    }
    if (!stillShown()) return;
    const st = job.status && job.status.state;
    body.innerHTML = parts.join('') ||
      `<div class="muted">${st === 'queued' ? '任务排队中，等待后台处理…' : '没有日志。'}</div>`;
  } catch (e) {
    if (stillShown()) body.innerHTML = `<div class="msg error">加载失败：${esc(e.message)}</div>`;
  }
}

async function deleteJob(id) {
  const job = jobById(id);
  const name = (job && job.meta && job.meta.name) || id;
  if (!confirm(`删除任务 ${name} 及其全部结果？`)) return;
  try {
    await api(API_JOBS, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ op: 'delete', id }),
    });
    if (selectedId === id) clearSelection();
    loadJobs();
  } catch (e) {
    alert('删除失败：' + e.message);
  }
}

function clearSelection() {
  selectedId = null;
  history.replaceState(null, '', '#');
  $('#detail-empty').textContent = '在左侧选择一个任务查看火焰图和报告。';
}

async function clearJobs() {
  const n = jobs.filter((j) => (j.status && j.status.state) !== 'running').length;
  const running = jobs.length - n;
  if (!confirm(`删除全部 ${n} 个任务及其结果（包括排队中的）？` +
      (running ? `\n正在处理的 ${running} 个任务不会删除。` : ''))) return;
  try {
    const r = await api(API_JOBS, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ op: 'clear' }),
    });
    const sel = jobById(selectedId);
    if (sel && (sel.status && sel.status.state) !== 'running') clearSelection();
    let msg = `已删除 ${r.deleted} 个任务`;
    if (r.running) msg += `，${r.running} 个正在处理的任务保留`;
    if (r.failed) msg += `，${r.failed} 个删除失败（可能刚开始处理），请稍后再试`;
    $('#jobs-state').textContent = msg;
    await loadJobs();
    $('#jobs-state').textContent = msg;
  } catch (e) {
    alert('清空失败：' + e.message);
  }
}

// ---------------- 初始化 ----------------

// 版本信息（version.json：version、author，安装时加上 build）
async function loadVersion() {
  try {
    const resp = await fetch('version.json', { cache: 'no-store' });
    if (!resp.ok) return;
    const v = await resp.json();
    const parts = [];
    if (v.version) parts.push('版本 ' + v.version);
    if (v.build) parts.push('安装于 ' + v.build);
    if (v.author) parts.push('作者 ' + v.author);
    $('#version').textContent = parts.join(' · ');
  } catch (e) { /* 没有版本信息时不显示 */ }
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

  // #job=<id>&tab=<标签>：刷新页面或分享链接时恢复
  const params = new URLSearchParams(location.hash.slice(1));
  if (params.get('job')) {
    selectedId = params.get('job');
    currentTab = TAB_FILES[params.get('tab')] ? params.get('tab') : null;
    tabPinned = !!currentTab;
  }
  loadJobs();
}

init();
