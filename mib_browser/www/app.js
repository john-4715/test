// app.js - MIB 浏览器前端
(function () {
  "use strict";

  const API = "cgi-bin/snmp.cgi";
  const $ = (id) => document.getElementById(id);

  // ---------------- MIB 树数据 ----------------
  // byOid: "1.3.6.1" -> { name, oid, parent, children[] }
  const byOid = new Map();
  const byName = new Map(); // "ifDescr" -> 节点（同名时取第一个）
  let roots = [];
  let selectedOid = null;
  const liByOid = new Map(); // 已渲染的树节点

  function buildTree(nodes) {
    for (const [name, oid] of nodes) {
      const n = { name, oid, parent: null, children: [] };
      byOid.set(oid, n);
      if (!byName.has(name)) byName.set(name, n);
    }
    for (const n of byOid.values()) {
      const p = byOid.get(parentOid(n.oid));
      if (p) { n.parent = p; p.children.push(n); } else roots.push(n);
    }
    const lastNum = (n) => Number(n.oid.slice(n.oid.lastIndexOf(".") + 1));
    for (const n of byOid.values()) n.children.sort((a, b) => lastNum(a) - lastNum(b));
    roots.sort((a, b) => a.oid.localeCompare(b.oid, undefined, { numeric: true }));
  }

  function parentOid(oid) {
    const i = oid.lastIndexOf(".");
    return i < 0 ? "" : oid.slice(0, i);
  }

  // 把数字 OID 换成 "名字.实例"，例如 .1.3.6.1.2.1.1.1.0 -> sysDescr.0
  function oidToName(oid) {
    let base = oid.replace(/^\./, "");
    let suffix = "";
    while (base) {
      const n = byOid.get(base);
      if (n) return n.name + suffix;
      const i = base.lastIndexOf(".");
      if (i < 0) break;
      suffix = base.slice(i) + suffix;
      base = base.slice(0, i);
    }
    return oid;
  }

  function kindOf(n) {
    if (/Table$/.test(n.name)) return ["▦", "表"];
    if (/Entry$/.test(n.name)) return ["▤", "表项"];
    if (!n.children.length) return ["•", "叶子节点"];
    return ["", ""];
  }

  // ---------------- 树渲染（展开时才创建子节点，避免一次渲染几千个 DOM） ----------------
  function makeLi(n, highlight) {
    const li = document.createElement("li");
    li.setAttribute("role", "treeitem");
    const row = document.createElement("div");
    row.className = "node";
    row.dataset.oid = n.oid;
    const [glyph, title] = kindOf(n);
    row.innerHTML =
      '<span class="twisty">' + (n.children.length ? "▸" : "") + "</span>" +
      '<span class="kind" title="' + title + '">' + glyph + "</span>" +
      '<span class="label"></span><span class="oidnum"></span>';
    setLabel(row.querySelector(".label"), n.name, highlight);
    setLabel(row.querySelector(".oidnum"), n.oid, highlight);
    if (n.oid === selectedOid) row.classList.add("selected");
    li.appendChild(row);
    if (!highlight) liByOid.set(n.oid, li);
    return li;
  }

  function setLabel(el, text, q) {
    if (!q) { el.textContent = text; return; }
    const i = text.toLowerCase().indexOf(q);
    if (i < 0) { el.textContent = text; return; }
    el.append(text.slice(0, i));
    const m = document.createElement("mark");
    m.textContent = text.slice(i, i + q.length);
    el.append(m, text.slice(i + q.length));
  }

  function renderRoots() {
    liByOid.clear();
    const ul = document.createElement("ul");
    for (const n of roots) ul.appendChild(makeLi(n));
    $("tree").replaceChildren(ul);
  }

  function isExpanded(oid) {
    const li = liByOid.get(oid);
    return !!(li && li.querySelector(":scope > ul"));
  }

  function expand(oid) {
    const n = byOid.get(oid), li = liByOid.get(oid);
    if (!n || !li || !n.children.length || isExpanded(oid)) return;
    const ul = document.createElement("ul");
    ul.setAttribute("role", "group");
    for (const c of n.children) ul.appendChild(makeLi(c));
    li.appendChild(ul);
    li.querySelector(".twisty").textContent = "▾";
  }

  function collapse(oid) {
    const li = liByOid.get(oid);
    const ul = li && li.querySelector(":scope > ul");
    if (!ul) return;
    // 删除子树前移除缓存，避免引用已删除的 DOM
    ul.querySelectorAll(".node").forEach((r) => liByOid.delete(r.dataset.oid));
    ul.remove();
    li.querySelector(".twisty").textContent = "▸";
  }

  // 从根开始逐级展开到 oid（includeSelf 为 false 时只展开祖先）
  function expandTo(oid, includeSelf) {
    const path = [];
    for (let n = byOid.get(oid); n; n = n.parent) path.unshift(n.oid);
    if (!includeSelf) path.pop();
    for (const p of path) expand(p);
  }

  // 展开祖先节点并滚动到目标节点
  function reveal(oid) {
    if ($("search").value) { $("search").value = ""; renderRoots(); }
    expandTo(oid, false);
    const li = liByOid.get(oid);
    if (li) li.firstChild.scrollIntoView({ block: "center" });
  }

  function selectNode(oid) {
    const n = byOid.get(oid);
    if (!n) return;
    document.querySelectorAll(".node.selected").forEach((r) => r.classList.remove("selected"));
    document.querySelectorAll('.node[data-oid="' + oid + '"]').forEach((r) => r.classList.add("selected"));
    selectedOid = oid;
    // 标量（叶子且父节点不是表项）自动补 .0，方便直接 Get
    const scalar = !n.children.length && !(n.parent && /Entry$/.test(n.parent.name));
    $("oid").value = n.name + (scalar ? ".0" : "");
    loadInfo(n.name);
  }

  function renderSearch(q) {
    const hits = [];
    for (const n of byOid.values()) {
      if (n.name.toLowerCase().includes(q) || n.oid.includes(q)) {
        hits.push(n);
        if (hits.length >= 300) break;
      }
    }
    const ul = document.createElement("ul");
    ul.className = "hit";
    for (const n of hits) ul.appendChild(makeLi(n, q));
    const box = $("tree");
    if (!hits.length) box.innerHTML = '<div class="muted pad">没有匹配的节点</div>';
    else box.replaceChildren(ul);
    if (hits.length >= 300) box.insertAdjacentHTML("beforeend", '<div class="muted pad">只显示前 300 条，请输入更精确的关键字</div>');
  }

  $("tree").addEventListener("click", (e) => {
    const row = e.target.closest(".node");
    if (!row) return;
    const oid = row.dataset.oid;
    if (row.closest(".hit")) { reveal(oid); selectNode(oid); return; }
    if (e.target.classList.contains("twisty")) {
      isExpanded(oid) ? collapse(oid) : expand(oid);
      return;
    }
    selectNode(oid);
    if (!isExpanded(oid)) expand(oid);
  });

  // 双击节点：遍历该子树
  $("tree").addEventListener("dblclick", (e) => {
    const row = e.target.closest(".node");
    if (!row) return;
    $("oid").value = byOid.get(row.dataset.oid).name;
    runOp("walk");
  });

  let searchTimer = 0;
  $("search").addEventListener("input", () => {
    clearTimeout(searchTimer);
    searchTimer = setTimeout(() => {
      const q = $("search").value.trim().toLowerCase();
      q ? renderSearch(q) : renderRoots();
    }, 150);
  });

  // ---------------- 与后端通信 ----------------
  async function api(body) {
    const res = await fetch(API, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(body),
    });
    let data;
    try { data = await res.json(); } catch (_) { throw new Error("服务器返回的不是 JSON（HTTP " + res.status + "），请检查 lighttpd 的 CGI 配置"); }
    if (!res.ok || data.error) throw new Error(data.error || "HTTP " + res.status);
    return data;
  }

  function agentParams(write) {
    const v = $("version").value;
    const p = {
      host: $("host").value.trim(),
      port: Number($("port").value),
      version: v,
      timeout: Number($("timeout").value),
      retries: Number($("retries").value),
    };
    if (v === "3") {
      Object.assign(p, {
        user: $("user").value,
        level: $("level").value,
        authProto: $("authProto").value,
        authPass: $("authPass").value,
        privProto: $("privProto").value,
        privPass: $("privPass").value,
      });
    } else {
      p.community = write ? $("wcommunity").value : $("community").value;
    }
    return p;
  }

  async function loadInfo(oid) {
    $("info-title").textContent = oid;
    $("info-body").textContent = "加载中…";
    try {
      const res = await fetch(API + "?op=info&oid=" + encodeURIComponent(oid));
      const d = await res.json();
      $("info-body").textContent = d.error ? d.error : d.detail;
      $("info-body").classList.toggle("muted", !!d.error);
    } catch (e) {
      $("info-body").textContent = "无法获取节点详情：" + e.message;
    }
  }

  // ---------------- 操作 ----------------
  const opNames = { get: "Get", getnext: "GetNext", walk: "Walk", table: "表格视图", set: "Set" };
  let busy = false;

  async function runOp(op) {
    if (busy) return;
    const oid = $("oid").value.trim();
    if (!oid) { setStatus("请输入 OID", "error"); return; }

    const body = Object.assign({ op, oid }, agentParams(op === "set"));
    if (op === "set") {
      body.type = $("settype").value;
      body.value = $("setvalue").value;
      if (!confirm("确认对 " + body.host + " 执行 SET？\n\n" + oid + " = (" + body.type + ") " + body.value)) return;
    }

    busy = true;
    document.querySelectorAll("button[data-op]").forEach((b) => (b.disabled = true));
    setStatus(opNames[op] + " " + oid + " …", "busy");
    try {
      const d = await api(body);
      if (op === "table") {
        showTable(d.columns, d.rows);
        setStatus(d.rows.length + " 行，耗时 " + d.elapsed + " 秒", "ok");
      } else {
        showVars(d.rows);
        let msg = d.rows.length + " 条结果，耗时 " + d.elapsed + " 秒";
        if (d.truncated) msg += "（已达上限 " + d.limit + " 条，结果被截断）";
        if (op === "set") msg = "SET 成功。" + msg;
        setStatus(msg, d.truncated ? "error" : "ok");
        // GetNext 后把 OID 前进到返回值，连续点击即可逐条遍历
        if (op === "getnext" && d.rows.length) $("oid").value = d.rows[0].oid;
      }
      if (d.warning) setStatus($("status").textContent + "\n" + d.warning, "error");
    } catch (e) {
      setStatus(opNames[op] + " 失败：" + e.message, "error");
    } finally {
      busy = false;
      document.querySelectorAll("button[data-op]").forEach((b) => (b.disabled = false));
    }
  }

  document.querySelectorAll("button[data-op]").forEach((b) =>
    b.addEventListener("click", () => runOp(b.dataset.op)));
  $("oid").addEventListener("keydown", (e) => { if (e.key === "Enter") runOp("get"); });
  $("setvalue").addEventListener("keydown", (e) => { if (e.key === "Enter") runOp("set"); });

  function setStatus(text, cls) {
    $("status").textContent = text;
    $("status").className = "status " + (cls || "");
  }

  // ---------------- 结果表格 ----------------
  let current = { columns: [], rows: [] };

  function showVars(rows) {
    current = {
      columns: ["#", "名称", "OID", "类型", "值"],
      rows: rows.map((r, i) => [String(i + 1), oidToName(r.oid), r.oid, r.type, r.value]),
      oidCol: 2,
    };
    renderResult();
  }

  function showTable(columns, rows) {
    current = { columns, rows, oidCol: -1 };
    renderResult();
  }

  function renderResult() {
    const q = $("filter").value.trim().toLowerCase();
    const thead = document.createElement("tr");
    for (const c of current.columns) {
      const th = document.createElement("th");
      th.textContent = c;
      thead.appendChild(th);
    }
    $("result").tHead.replaceChildren(thead);

    const frag = document.createDocumentFragment();
    for (const r of current.rows) {
      if (q && !r.some((v) => v.toLowerCase().includes(q))) continue;
      const tr = document.createElement("tr");
      r.forEach((v, i) => {
        const td = document.createElement("td");
        td.textContent = v;
        if (current.oidCol > 0 && i === 1) td.className = "name";
        if (current.oidCol > 0 && i === r.length - 1) td.className = "val";
        tr.appendChild(td);
      });
      if (current.oidCol > 0) tr.dataset.oid = r[current.oidCol];
      frag.appendChild(tr);
    }
    $("result").tBodies[0].replaceChildren(frag);
  }

  // 点击结果行：把 OID 填回输入框，并在树中定位
  $("result").addEventListener("click", (e) => {
    const tr = e.target.closest("tbody tr");
    if (!tr || !tr.dataset.oid) return;
    $("oid").value = oidToName(tr.dataset.oid);
    let base = tr.dataset.oid.replace(/^\./, "");
    while (base && !byOid.has(base)) base = parentOid(base);
    if (base) { reveal(base); selectNode(base); $("oid").value = oidToName(tr.dataset.oid); }
  });

  $("filter").addEventListener("input", renderResult);
  $("clear").addEventListener("click", () => {
    current = { columns: [], rows: [] };
    renderResult();
    setStatus("就绪");
  });

  $("export").addEventListener("click", () => {
    if (!current.rows.length) return;
    const esc = (v) => '"' + String(v).replace(/"/g, '""') + '"';
    const csv = [current.columns, ...current.rows].map((r) => r.map(esc).join(",")).join("\r\n");
    const a = document.createElement("a");
    a.href = URL.createObjectURL(new Blob(["﻿" + csv], { type: "text/csv;charset=utf-8" }));
    a.download = "snmp_" + new Date().toISOString().replace(/[:.]/g, "-") + ".csv";
    a.click();
    URL.revokeObjectURL(a.href);
  });

  // ---------------- 代理参数：切换版本、记住设置 ----------------
  function updateVersionFields() {
    const v3 = $("version").value === "3";
    document.querySelector(".v12").hidden = v3;
    document.querySelector(".v3").hidden = !v3;
    const level = $("level").value;
    document.querySelector(".auth").hidden = level === "noAuthNoPriv";
    document.querySelector(".priv").hidden = level !== "authPriv";
  }
  $("version").addEventListener("change", updateVersionFields);
  $("level").addEventListener("change", updateVersionFields);

  // 只保存非敏感字段（不保存团体名和密码）
  const SAVED = ["host", "port", "version", "timeout", "retries", "user", "level", "authProto", "privProto"];
  try {
    const s = JSON.parse(localStorage.getItem("mibBrowser.agent") || "{}");
    for (const k of SAVED) if (s[k] != null) $(k).value = s[k];
  } catch (_) { /* 无痕模式等情况下 localStorage 不可用 */ }
  $("agent").addEventListener("change", () => {
    try {
      const s = {};
      for (const k of SAVED) s[k] = $(k).value;
      localStorage.setItem("mibBrowser.agent", JSON.stringify(s));
    } catch (_) { /* 忽略 */ }
  });
  updateVersionFields();

  // ---------------- 系统信息（C++ CGI 示例） ----------------
  const SYSINFO = "cgi-bin/sysinfo.cgi";

  // 每秒向服务器取一次系统时间；页面在后台时暂停，避免无意义的请求
  async function refreshTime() {
    if (document.hidden || $("view-mib").hidden) return;
    try {
      const d = await (await fetch(SYSINFO + "?op=time")).json();
      if (d.error) throw new Error(d.error);
      $("sys-time").textContent = d.time;
      $("sys-tz").textContent = d.timezone;
      $("sys-uptime").textContent = d.uptime;
      $("sys-host").textContent = d.hostname;
    } catch (e) {
      $("sys-time").textContent = "获取失败";
      $("sys-tz").textContent = "（sysinfo.cgi 未编译或 CGI 未启用）";
    }
  }
  refreshTime();
  setInterval(refreshTime, 1000);
  document.addEventListener("visibilitychange", refreshTime);

  $("trap-btn").addEventListener("click", async () => {
    const btn = $("trap-btn"), out = $("trap-result");
    btn.disabled = true;
    out.hidden = false;
    out.className = "status sys-result busy";
    out.textContent = "正在采样 CPU 使用率并发送 trap…";
    try {
      const res = await fetch(SYSINFO + "?op=trap", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: "{}",
      });
      const d = await res.json();
      if (!res.ok || d.error) throw new Error(d.error || "HTTP " + res.status);
      const vb = Object.entries(d.varbinds).map(([oid, v]) => "  " + oidToName(oid) + " = " + v).join("\n");
      out.className = "status sys-result ok";
      out.textContent = d.time + "  CPU 使用率 " + d.cpuUsage.toFixed(2) + "%，已发送 trap 到 " + d.target +
        "\n  " + oidToName(d.trapOid) + "\n" + vb;
    } catch (e) {
      out.className = "status sys-result error";
      out.textContent = "上报失败：" + e.message;
    } finally {
      btn.disabled = false;
    }
  });

  // ---------------- Trap 查看 ----------------
  const TRAPS = "cgi-bin/traps.cgi";
  const MAX_TRAPS = 1000;   // 页面最多保留的 trap 条数
  let traps = [];           // 按 id 从小到大
  let trapLastId = 0;       // 已获取的最大 id，下次只取比它新的
  let trapHideUpTo = 0;     // “清空列表”后，隐藏 id 不大于它的 trap
  let trapLoaded = false;
  let trapLoading = false;
  const openTraps = new Set();

  // 把 "IF-MIB::linkUp"、"NET-SNMP-MIB::netSnmpPlaypen.100.1.1"、".1.3.6.1..." 统一换成 MIB 树中最具体的名字
  function resolveOid(text) {
    if (!text || !byOid.size) return text;
    if (/^\.?\d+(\.\d+)+$/.test(text)) return oidToName(text);
    const m = /^([\w-]+)::([\w-]+)((?:\.\d+)*)$/.exec(text);
    if (m) {
      const n = byName.get(m[2]);
      return n ? oidToName(n.oid + m[3]) : m[2] + m[3];
    }
    return text;
  }

  // 只有看起来是 OID 的值才翻译名字，避免把 IP 地址等误当作 OID
  function resolveValue(v) {
    if (/^[\w-]+::[\w-]+(\.\d+)*$/.test(v) || /^\.\d+(\.\d+)+$/.test(v)) return resolveOid(v);
    return v.length > 1 && v[0] === '"' && v[v.length - 1] === '"' ? v.slice(1, -1) : v;
  }

  function el(tag, cls, text) {
    const e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text != null) e.textContent = text;
    return e;
  }

  async function loadTraps() {
    if (trapLoading) return;
    trapLoading = true;
    let again = false;
    try {
      const res = await fetch(TRAPS + "?op=list&after=" + trapLastId);
      const d = await res.json();
      if (!res.ok || d.error) throw new Error(d.error || "HTTP " + res.status);
      showTrapConfig(d);
      if (d.lastId < trapLastId) {
        // 记录文件被删除重建，id 从头开始：清空后重新加载
        traps = [];
        trapLastId = trapHideUpTo = 0;
        again = true;
        return;
      }
      const fresh = new Set();
      for (const t of d.traps) {
        traps.push(t);
        if (trapLoaded) fresh.add(t.id);
      }
      if (traps.length > MAX_TRAPS) traps = traps.slice(-MAX_TRAPS);
      trapLastId = d.lastId;
      if (d.traps.length || !trapLoaded) renderTraps(fresh);
      trapLoaded = true;
      // 读取成功后只清除之前的错误提示，保留“已发送测试 trap”等信息
      if ($("trap-status").classList.contains("error")) $("trap-status").textContent = "";
    } catch (e) {
      $("trap-status").className = "status error";
      $("trap-status").textContent = "读取 trap 失败：" + e.message;
    } finally {
      trapLoading = false;
      if (again) loadTraps();
    }
  }

  function showTrapConfig(d) {
    const box = $("trap-config");
    box.replaceChildren();
    const c = d.config || {};
    if (!c.readable) {
      box.append(el("span", "warn-text", "无法读取 snmptrapd 配置 " + (c.path || "")));
    } else {
      box.append("snmptrapd 转发到：");
      box.append(el("b", null, c.forward && c.forward.length ? c.forward.join("，") : "未配置转发"));
      box.append(" · ");
      if (c.recorder) box.append("记录器已配置");
      else box.append(el("span", "warn-text", "snmptrapd 未配置 trap-recorder，本页收不到新的 trap，请执行 sudo ./install.sh"));
    }
    box.append(" · 记录文件 " + d.logPath + (d.logExists ? "，共 " + d.total + " 条" : "（尚未创建）"));
  }

  function trapText(t) {
    const parts = [t.source, t.host, t.trapOid, resolveOid(t.trapOid)];
    for (const [o, v] of t.varbinds) parts.push(o, resolveOid(o), v);
    return parts.join("\n").toLowerCase();
  }

  function renderTraps(fresh) {
    const q = $("trap-filter").value.trim().toLowerCase();
    const shown = traps.filter((t) => t.id > trapHideUpTo && (!q || trapText(t).includes(q))).reverse();
    const frag = document.createDocumentFragment();
    for (const t of shown) {
      const tr = el("tr");
      tr.dataset.id = t.id;
      if (fresh && fresh.has(t.id)) tr.classList.add("fresh");
      tr.append(el("td", null, String(t.id)), el("td", null, t.time));

      const src = el("td", null, t.source || t.host);
      if (t.host && t.host !== t.source) src.append(el("span", "sub", t.host));
      tr.append(src);

      const type = el("td", "name", resolveOid(t.trapOid) || "（无 snmpTrapOID）");
      type.title = t.trapOid;
      tr.append(type);

      const vars = el("td", "vars");
      vars.append(el("span", null, t.varbinds.map(([o, v]) => resolveOid(o) + " = " + resolveValue(v)).join("；")));
      tr.append(vars);
      frag.append(tr);

      if (openTraps.has(t.id)) {
        tr.classList.add("open");
        frag.append(trapDetail(t));
      }
    }
    $("trap-body").replaceChildren(frag);
    const visible = traps.filter((t) => t.id > trapHideUpTo).length;
    $("trap-count").textContent = q ? "显示 " + shown.length + " / " + visible + " 条" : visible + " 条";
    $("trap-empty").hidden = shown.length > 0;
    $("trap-empty").textContent = visible ? "没有符合筛选条件的 trap。"
      : trapHideUpTo ? "列表已清空，新收到的 trap 会显示在这里。" : "还没有收到 trap。";
  }

  function trapDetail(t) {
    const tr = el("tr", "detail");
    const td = el("td");
    td.colSpan = 5;
    td.append(el("div", "detail-meta",
      "传输：" + t.transport + "    发送方运行时长：" + (t.uptime || "—") + "    Trap OID：" + t.trapOid));
    const table = el("table", "vb");
    for (const [o, v] of t.varbinds) {
      const row = el("tr");
      const name = el("td", null, resolveOid(o));
      if (resolveOid(o) !== o) name.append(el("span", "raw", o));
      row.append(name, el("td", null, resolveValue(v)));
      table.append(row);
    }
    if (!t.varbinds.length) table.append(el("tr")).append(el("td", "muted", "（没有变量）"));
    td.append(table);
    tr.append(td);
    return tr;
  }

  $("trap-body").addEventListener("click", (e) => {
    const tr = e.target.closest("tr[data-id]");
    if (!tr) return;
    const id = Number(tr.dataset.id);
    openTraps.has(id) ? openTraps.delete(id) : openTraps.add(id);
    renderTraps();
  });
  $("trap-filter").addEventListener("input", () => renderTraps());
  $("trap-refresh").addEventListener("click", loadTraps);
  $("trap-clear").addEventListener("click", () => {
    trapHideUpTo = trapLastId;
    openTraps.clear();
    renderTraps();
  });

  $("trap-test").addEventListener("click", async () => {
    const btn = $("trap-test");
    btn.disabled = true;
    $("trap-status").className = "status busy";
    $("trap-status").textContent = "正在发送测试 trap…";
    try {
      const res = await fetch(SYSINFO + "?op=trap", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: "{}",
      });
      const d = await res.json();
      if (!res.ok || d.error) throw new Error(d.error || "HTTP " + res.status);
      $("trap-status").className = "status ok";
      $("trap-status").textContent = "已发送测试 trap 到 " + d.target + "（CPU 使用率 " + d.cpuUsage.toFixed(2) + "%）";
      setTimeout(loadTraps, 800);
    } catch (e) {
      $("trap-status").className = "status error";
      $("trap-status").textContent = "发送失败：" + e.message;
    } finally {
      btn.disabled = false;
    }
  });

  setInterval(() => {
    if (!$("view-traps").hidden && $("trap-auto").checked && !document.hidden) loadTraps();
  }, 3000);

  // ---------------- 页面切换（#mib / #traps，可直接收藏链接） ----------------
  function showView() {
    const view = location.hash === "#traps" ? "traps" : "mib";
    $("view-mib").hidden = view !== "mib";
    $("view-traps").hidden = view !== "traps";
    $("agent").hidden = view !== "mib";
    document.querySelectorAll(".tabs a").forEach((a) => a.classList.toggle("active", a.dataset.view === view));
    if (view === "traps") loadTraps();
    else refreshTime();
  }
  window.addEventListener("hashchange", showView);
  showView();

  // ---------------- 启动：加载 MIB 树 ----------------
  fetch(API + "?op=tree")
    .then((r) => r.json())
    .then((d) => {
      if (d.error) throw new Error(d.error);
      buildTree(d.nodes);
      renderRoots();
      // 默认展开到 mib-2 和 system，方便上手
      expandTo("1.3.6.1.2.1", true);
      setStatus("已加载 " + d.nodes.length + " 个 MIB 节点");
      // MIB 树加载后，trap 列表中的 OID 可以翻译成名字了
      if (trapLoaded) renderTraps();
    })
    .catch((e) => {
      $("tree").innerHTML = "";
      const div = document.createElement("div");
      div.className = "pad status error";
      div.textContent = "加载 MIB 树失败：" + e.message;
      $("tree").appendChild(div);
    });
})();
