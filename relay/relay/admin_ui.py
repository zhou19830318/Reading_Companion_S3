"""The /admin console page: one self-contained HTML document.

Kept out of admin_page.py so the route module reads as authentication and
payload code. The page needs no static files: the relay runs from a read-only
release directory and the page must work over an SSH tunnel, so CSS and JS ship
inside the document.

Design: an operations console in dark tech-noir style (deep black, cyan and
violet accents, monospace figures, a faint grid and scanlines). The sections
follow what the relay can actually be managed or observed with:

  overview    live session/socket/TTS usage against their limits, host capacity
  relay       what to paste into the reader's Voice Relay card
  providers   ASR / LLM / dictionary / text-to-image readiness
  capacity    the five runtime limits, auto-fit, reset, TTS cache
  devices     the server-managed device registry
  library     book upload and indexing state
  notes       annotations the devices synced
  telemetry   counters and latencies from /admin/metrics

No user text is ever interpolated into the markup: every rendered value goes
through escapeHtml, and the device token starts masked.
"""

from __future__ import annotations

PAGE = r"""<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="color-scheme" content="dark">
<title>Voice Relay · 控制台</title>
<style>
  :root {
    color-scheme: dark;
    --bg: #0d1626;
    --panel: #142132;
    --panel-2: #1a2a3f;
    --ink: #f4f9ff;
    --muted: #c0d1e4;
    --dim: #9db0c7;
    --line: rgba(140, 205, 240, 0.26);
    --line-strong: rgba(140, 205, 240, 0.5);
    --cyan: #22d3ee;
    --blue: #3b82f6;
    --violet: #a78bfa;
    --ok: #34d399;
    --warn: #fbbf24;
    --bad: #fb7185;
    --mono: ui-monospace, "JetBrains Mono", "Fira Code", "Cascadia Mono", Consolas, monospace;
    --sans: -apple-system, BlinkMacSystemFont, "Segoe UI", "Noto Sans SC", "PingFang SC", "Microsoft YaHei", sans-serif;
    --radius: 14px;
  }
  * { box-sizing: border-box; }
  html { scroll-behavior: smooth; }
  body {
    margin: 0;
    min-height: 100vh;
    font: 16px/1.7 var(--sans);
    color: var(--ink);
    background-color: var(--bg);
    background-image:
      linear-gradient(rgba(140, 205, 240, 0.07) 1px, transparent 1px),
      linear-gradient(90deg, rgba(140, 205, 240, 0.07) 1px, transparent 1px),
      radial-gradient(1100px 560px at 72% -12%, rgba(34, 211, 238, 0.12), transparent 62%),
      radial-gradient(820px 520px at -6% 4%, rgba(167, 139, 250, 0.10), transparent 60%);
    background-size: 46px 46px, 46px 46px, auto, auto;
    background-attachment: fixed;
  }
  body::after {
    content: "";
    position: fixed;
    inset: 0;
    pointer-events: none;
    background: repeating-linear-gradient(to bottom, rgba(255, 255, 255, 0.006) 0 1px, transparent 1px 4px);
    mix-blend-mode: overlay;
    z-index: 5;
  }
  a { color: var(--cyan); }
  code, .mono { font-family: var(--mono); font-variant-numeric: tabular-nums; }

  .shell { display: grid; grid-template-columns: 248px minmax(0, 1fr); min-height: 100vh; }

  /* Sidebar ---------------------------------------------------------- */
  .side {
    position: sticky;
    top: 0;
    align-self: start;
    height: 100vh;
    display: flex;
    flex-direction: column;
    gap: 18px;
    padding: 22px 18px;
    border-right: 1px solid var(--line);
    background: linear-gradient(180deg, rgba(20, 33, 50, 0.97), rgba(13, 22, 38, 0.97));
    backdrop-filter: blur(6px);
  }
  .brand { display: flex; align-items: center; gap: 11px; }
  .mark {
    width: 38px; height: 38px; flex: none;
    display: grid; place-items: center;
    border-radius: 11px;
    border: 1px solid var(--line-strong);
    background: linear-gradient(145deg, rgba(34, 211, 238, 0.20), rgba(167, 139, 250, 0.12));
    box-shadow: 0 0 22px rgba(34, 211, 238, 0.18) inset, 0 0 18px rgba(34, 211, 238, 0.10);
    color: var(--cyan);
  }
  .mark svg { width: 20px; height: 20px; }
  .brand-text { display: flex; flex-direction: column; font-weight: 650; letter-spacing: 0.02em; line-height: 1.25; }
  .brand-text small { color: var(--dim); font: 500 11.5px/1.4 var(--mono); letter-spacing: 0.14em; text-transform: uppercase; }
  .side-meta { display: flex; gap: 6px; flex-wrap: wrap; }
  .nav { display: flex; flex-direction: column; gap: 2px; margin-top: 2px; }
  .nav-item {
    position: relative;
    display: flex; align-items: center; gap: 10px;
    padding: 9px 12px;
    border-radius: 9px;
    color: var(--muted);
    text-decoration: none;
    font-size: 14.5px;
    transition: color 160ms ease, background-color 160ms ease;
  }
  .nav-item svg { width: 16px; height: 16px; flex: none; opacity: 0.8; }
  .nav-item:hover { color: var(--ink); background: rgba(56, 189, 248, 0.06); }
  .nav-item.active { color: var(--ink); background: rgba(34, 211, 238, 0.10); }
  .nav-item.active::before {
    content: "";
    position: absolute; left: 0; top: 8px; bottom: 8px;
    width: 2px; border-radius: 2px;
    background: linear-gradient(var(--cyan), var(--violet));
    box-shadow: 0 0 10px var(--cyan);
  }
  .side-foot { margin-top: auto; display: grid; gap: 6px; font-size: 12.5px; color: var(--dim); }
  .side-foot div { display: flex; gap: 8px; align-items: baseline; justify-content: space-between; }
  .side-foot code { color: var(--muted); font-size: 12px; word-break: break-all; text-align: right; }

  /* Content ---------------------------------------------------------- */
  .content { min-width: 0; padding: 26px clamp(16px, 3vw, 40px) 60px; }
  .top { display: flex; align-items: flex-end; gap: 18px; flex-wrap: wrap; margin-bottom: 22px; }
  .eyebrow { margin: 0 0 4px; font: 600 12px/1.4 var(--mono); letter-spacing: 0.18em; text-transform: uppercase; color: var(--cyan); }
  h1 { margin: 0; font-size: clamp(26px, 2.6vw, 32px); letter-spacing: 0.01em; }
  .top-actions { margin-left: auto; display: flex; align-items: center; gap: 10px; flex-wrap: wrap; }
  .live { display: inline-flex; align-items: center; gap: 8px; font-size: 14px; color: var(--muted); }
  .dot { width: 8px; height: 8px; border-radius: 50%; background: var(--dim); }
  .live.ok .dot { background: var(--ok); box-shadow: 0 0 10px var(--ok); animation: pulse 2.4s ease-in-out infinite; }
  .live.warn .dot { background: var(--warn); box-shadow: 0 0 10px var(--warn); }
  .live.bad .dot { background: var(--bad); box-shadow: 0 0 10px var(--bad); }
  .live.ok { color: var(--ok); }
  .live.warn { color: var(--warn); }
  .live.bad { color: var(--bad); }
  @keyframes pulse { 50% { opacity: 0.45; } }
  .updated { font: 13px/1.4 var(--mono); color: var(--dim); }
  main { display: grid; gap: 18px; max-width: 1180px; }

  /* Panels ----------------------------------------------------------- */
  .panel {
    position: relative;
    padding: 22px 24px 24px;
    border: 1px solid var(--line);
    border-radius: var(--radius);
    background: linear-gradient(180deg, rgba(26, 42, 63, 0.96), rgba(18, 30, 48, 0.96));
    box-shadow: 0 24px 60px -52px rgba(0, 0, 0, 0.75), 0 1px 0 rgba(190, 225, 250, 0.06) inset;
    scroll-margin-top: 24px;
  }
  .panel::before {
    content: "";
    position: absolute; left: 20px; right: 20px; top: 0; height: 1px;
    background: linear-gradient(90deg, transparent, rgba(34, 211, 238, 0.5), rgba(167, 139, 250, 0.35), transparent);
    opacity: 0.7;
  }
  .panel-head { display: flex; align-items: baseline; gap: 12px; flex-wrap: wrap; margin-bottom: 14px; }
  .panel-head h2 { margin: 0; font-size: 18px; letter-spacing: 0.02em; }
  .panel-sub { color: var(--dim); font-size: 14px; }

  /* Chips ------------------------------------------------------------ */
  .chip {
    display: inline-flex; align-items: center; gap: 6px;
    padding: 3px 9px;
    border: 1px solid var(--line);
    border-radius: 999px;
    font: 12.5px/1.7 var(--mono);
    color: var(--muted);
    white-space: nowrap;
  }
  .chip.ok { color: var(--ok); border-color: rgba(52, 211, 153, 0.45); background: rgba(52, 211, 153, 0.08); }
  .chip.warn { color: var(--warn); border-color: rgba(251, 191, 36, 0.45); background: rgba(251, 191, 36, 0.08); }
  .chip.bad { color: var(--bad); border-color: rgba(251, 113, 133, 0.45); background: rgba(251, 113, 133, 0.08); }
  .chips { display: flex; flex-wrap: wrap; gap: 7px; }

  /* KPIs ------------------------------------------------------------- */
  .kpis { display: grid; grid-template-columns: repeat(auto-fit, minmax(168px, 1fr)); gap: 10px; }
  .kpi {
    padding: 14px 15px;
    border: 1px solid rgba(140, 205, 240, 0.16);
    border-radius: 11px;
    background: linear-gradient(180deg, rgba(30, 48, 70, 0.92), rgba(21, 34, 53, 0.92));
  }
  .kpi-label { margin: 0 0 7px; font: 600 12px/1.4 var(--mono); letter-spacing: 0.1em; text-transform: uppercase; color: var(--dim); }
  .kpi-value { margin: 0; font: 600 30px/1.15 var(--mono); color: var(--ink); font-variant-numeric: tabular-nums; display: flex; align-items: baseline; gap: 6px; }
  .kpi-value small { font-size: 13.5px; font-weight: 500; color: var(--dim); }
  .kpi-value .unit { font-size: 12.5px; color: var(--muted); }
  .meter { height: 5px; margin-top: 9px; border-radius: 2px; background: rgba(56, 189, 248, 0.10); overflow: hidden; }
  .meter span { display: block; height: 100%; width: 0; border-radius: 2px; background: linear-gradient(90deg, var(--cyan), var(--blue)); transition: width 400ms ease; }
  .meter span.warn { background: linear-gradient(90deg, var(--warn), var(--bad)); }

  /* Fields ----------------------------------------------------------- */
  .fields { display: grid; gap: 10px; }
  .label { display: block; margin-bottom: 5px; font: 600 12px/1.4 var(--mono); letter-spacing: 0.09em; text-transform: uppercase; color: var(--dim); }
  .copyrow { display: flex; align-items: center; gap: 8px; }
  .copyrow code {
    flex: 1; min-width: 0;
    padding: 8px 11px;
    border: 1px solid var(--line);
    border-radius: 9px;
    background: rgba(11, 19, 32, 0.92);
    color: var(--ink);
    font-size: 14px;
    word-break: break-all;
  }
  input[type="text"], input[type="number"], input[type="search"], input[type="password"], select {
    width: 100%;
    margin: 0;
    padding: 10px 12px;
    border: 1px solid var(--line);
    border-radius: 9px;
    background: rgba(11, 19, 32, 0.92);
    color: var(--ink);
    font: 14px/1.5 var(--mono);
  }
  input::placeholder { color: var(--dim); }
  select { appearance: none; padding-right: 34px; background-image: linear-gradient(45deg, transparent 50%, var(--muted) 50%), linear-gradient(135deg, var(--muted) 50%, transparent 50%); background-position: calc(100% - 17px) 50%, calc(100% - 12px) 50%; background-size: 5px 5px; background-repeat: no-repeat; cursor: pointer; }
  select option { background: #0b1320; color: var(--ink); }
  input:focus-visible, select:focus-visible, button:focus-visible, a:focus-visible {
    outline: none;
    border-color: var(--cyan);
    box-shadow: 0 0 0 3px rgba(34, 211, 238, 0.16);
  }
  .form-grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(190px, 1fr)); gap: 12px; }
  .hint { margin: 12px 0 0; color: var(--muted); font-size: 13.5px; }
  .hint strong { color: var(--muted); font-weight: 600; }

  /* Buttons ---------------------------------------------------------- */
  .btn {
    display: inline-flex; align-items: center; justify-content: center; gap: 6px;
    min-height: 40px;
    padding: 9px 16px;
    border: 1px solid var(--line);
    border-radius: 9px;
    background: rgba(90, 170, 220, 0.10);
    color: var(--ink);
    font: 500 14px/1.3 var(--sans);
    cursor: pointer;
    transition: border-color 160ms ease, background-color 160ms ease, color 160ms ease, opacity 160ms ease;
  }
  .btn:hover { border-color: var(--line-strong); background: rgba(56, 189, 248, 0.10); }
  .btn:disabled { opacity: 0.45; cursor: not-allowed; }
  .btn.primary {
    border-color: transparent;
    background: linear-gradient(135deg, var(--cyan), var(--blue));
    color: #04121a;
    font-weight: 650;
  }
  .btn.primary:hover { filter: brightness(1.08); }
  .btn.danger { color: var(--bad); border-color: rgba(251, 113, 133, 0.35); }
  .btn.danger:hover { background: rgba(251, 113, 133, 0.10); }
  .btn.tiny { min-height: 34px; padding: 5px 12px; font-size: 13px; }
  .actions { display: flex; flex-wrap: wrap; gap: 8px; margin-top: 12px; }
  .toolbar { display: flex; flex-wrap: wrap; gap: 8px; align-items: center; margin: 14px 0 10px; }
  .toolbar .search { flex: 1; min-width: 180px; max-width: 320px; }
  .toolbar .btn { margin-left: auto; }

  /* Providers -------------------------------------------------------- */
  .providers { display: grid; grid-template-columns: repeat(auto-fit, minmax(170px, 1fr)); gap: 10px; }
  .provider {
    display: flex; align-items: center; gap: 10px;
    padding: 13px 15px;
    border: 1px solid var(--line);
    border-radius: 11px;
    background: rgba(22, 36, 56, 0.85);
  }
  .p-name { font: 600 12.5px/1.4 var(--mono); letter-spacing: 0.12em; text-transform: uppercase; color: var(--muted); }
  .p-status { margin-left: auto; font: 14px/1.4 var(--mono); color: var(--muted); }
  .provider.ok { border-color: rgba(52, 211, 153, 0.32); }
  .provider.ok .p-status { color: var(--ok); }
  .provider.warn { border-color: rgba(251, 191, 36, 0.32); }
  .provider.warn .p-status { color: var(--warn); }
  .provider.bad { border-color: rgba(251, 113, 133, 0.32); }
  .provider.bad .p-status { color: var(--bad); }

  /* Tables ----------------------------------------------------------- */
  .table { display: grid; gap: 2px; }
  .trow {
    display: grid;
    gap: 10px;
    align-items: center;
    padding: 11px 12px;
    border: 1px solid transparent;
    border-radius: 9px;
    font-size: 14px;
  }
  .trow.head { padding: 0 12px 8px; border: 0; color: var(--dim); font: 600 12px/1.4 var(--mono); letter-spacing: 0.1em; text-transform: uppercase; }
  .trow.body:hover { background: rgba(56, 189, 248, 0.05); border-color: var(--line); }
  .trow .grow { min-width: 0; }
  .trow .ellip { overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .trow code { font-size: 13.5px; color: var(--muted); word-break: break-all; }
  .trow .actions { margin: 0; justify-content: flex-end; gap: 6px; }
  .empty { padding: 18px 14px; border: 1px dashed var(--line); border-radius: 10px; color: var(--muted); font-size: 14px; text-align: center; }
  .devices .trow { grid-template-columns: minmax(140px, 1.4fr) minmax(120px, 1fr) minmax(180px, 1.6fr) 150px; }
  .books .trow { grid-template-columns: minmax(180px, 2fr) 120px 90px 130px; }

  .status { display: inline-flex; align-items: center; gap: 6px; font: 13.5px/1.4 var(--mono); }
  .status::before { content: ""; width: 7px; height: 7px; border-radius: 50%; background: var(--dim); }
  .status.ok { color: var(--ok); } .status.ok::before { background: var(--ok); box-shadow: 0 0 8px var(--ok); }
  .status.warn { color: var(--warn); } .status.warn::before { background: var(--warn); box-shadow: 0 0 8px var(--warn); }
  .status.bad { color: var(--bad); } .status.bad::before { background: var(--bad); box-shadow: 0 0 8px var(--bad); }

  .list { display: grid; gap: 8px; }
  .card {
    padding: 13px 15px;
    border: 1px solid var(--line);
    border-radius: 10px;
    background: rgba(22, 36, 56, 0.85);
  }
  .card-head { display: flex; align-items: center; gap: 8px; flex-wrap: wrap; }
  .card-title { font-weight: 600; font-size: 15px; word-break: break-word; }
  .card-meta { margin-top: 5px; color: var(--dim); font: 13px/1.6 var(--mono); word-break: break-all; }
  .card .actions { margin-top: 8px; }
  .quote { margin: 6px 0 0; padding-left: 10px; border-left: 2px solid rgba(167, 139, 250, 0.6); color: var(--muted); font-size: 14px; }

  /* Upload ----------------------------------------------------------- */
  .upload-grid { display: grid; grid-template-columns: minmax(240px, 1.6fr) repeat(2, minmax(150px, 1fr)); gap: 12px; align-items: end; }
  .drop {
    display: flex; align-items: center; gap: 12px;
    grid-row: span 2;
    min-height: 92px;
    padding: 16px;
    border: 1px dashed var(--line-strong);
    border-radius: 11px;
    background: rgba(11, 19, 32, 0.8);
    cursor: pointer;
    transition: border-color 160ms ease, background-color 160ms ease;
  }
  .drop:hover, .drop.dragging { border-color: var(--cyan); background: rgba(34, 211, 238, 0.06); }
  .drop-icon {
    width: 34px; height: 34px; flex: none;
    display: grid; place-items: center;
    border-radius: 9px;
    border: 1px solid var(--line-strong);
    color: var(--cyan);
  }
  .drop-icon svg { width: 16px; height: 16px; }
  .drop-text { display: flex; flex-direction: column; gap: 2px; min-width: 0; }
  .drop-text strong { font-size: 15px; font-weight: 600; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .drop-text small { color: var(--dim); font: 12.5px/1.4 var(--mono); }

  /* Cache row -------------------------------------------------------- */
  .cache-row { display: flex; align-items: center; gap: 10px; flex-wrap: wrap; margin-top: 14px; padding-top: 12px; border-top: 1px solid var(--line); }
  .cache-row > span { font: 600 12px/1.4 var(--mono); letter-spacing: 0.09em; text-transform: uppercase; color: var(--dim); }
  .cache-row code { color: var(--muted); font-size: 13.5px; }
  .cache-row .btn { margin-left: auto; }

  /* Toast ------------------------------------------------------------ */
  #toast {
    position: fixed; left: 50%; bottom: 26px; z-index: 20;
    transform: translate(-50%, 8px);
    padding: 9px 16px;
    border: 1px solid var(--line-strong);
    border-radius: 999px;
    background: rgba(8, 13, 22, 0.96);
    color: var(--ink);
    font-size: 14px;
    box-shadow: 0 18px 40px -20px rgba(0, 0, 0, 0.9), 0 0 22px rgba(34, 211, 238, 0.12);
    opacity: 0;
    pointer-events: none;
    transition: opacity 180ms ease, transform 180ms ease;
  }
  #toast.show { opacity: 1; transform: translate(-50%, 0); }

  footer { max-width: 1180px; margin-top: 26px; color: var(--dim); font-size: 13px; display: flex; gap: 16px; flex-wrap: wrap; }
  footer code { color: var(--muted); }

  /* Responsive ------------------------------------------------------- */
  @media (max-width: 980px) {
    .shell { grid-template-columns: 1fr; }
    .side {
      position: static; height: auto;
      flex-direction: row; flex-wrap: wrap; align-items: center;
      gap: 12px; padding: 14px 16px;
      border-right: 0; border-bottom: 1px solid var(--line);
    }
    .brand { margin-right: 6px; }
    .side-meta { margin-left: auto; }
    .nav { flex-direction: row; overflow-x: auto; width: 100%; padding-bottom: 2px; }
    .nav-item { white-space: nowrap; padding: 6px 10px; }
    .nav-item.active::before { left: 8px; right: 8px; top: auto; bottom: 0; width: auto; height: 2px; }
    .side-foot { display: none; }
    .content { padding: 18px 16px 48px; }
    .upload-grid { grid-template-columns: 1fr; }
    .drop { grid-row: auto; }
    .devices .trow { grid-template-columns: 1fr 1fr; }
    .devices .trow .grow:nth-child(3) { display: none; }
    .books .trow { grid-template-columns: 1fr 90px; }
    .books .trow .grow:nth-child(3) { display: none; }
  }
  @media (max-width: 560px) {
    .top-actions { margin-left: 0; width: 100%; }
    .kpi-value { font-size: 26px; }
    .devices .trow { grid-template-columns: 1fr; }
    .devices .trow .grow:nth-child(2) { display: none; }
  }
  @media (prefers-reduced-motion: reduce) {
    html { scroll-behavior: auto; }
    *, *::before, *::after { animation: none !important; transition: none !important; }
  }
</style>
</head>
<body>
<div class="shell">
  <aside class="side" aria-label="控制台导航">
    <div class="brand">
      <span class="mark" aria-hidden="true">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round">
          <path d="M3 12h3l2.5-6 4 12 2.5-6h6"/>
        </svg>
      </span>
      <span class="brand-text">Voice Relay<small>read companion</small></span>
    </div>
    <div class="side-meta">
      <span class="chip" id="envChip">环境 …</span>
      <span class="chip" id="verChip">版本 …</span>
    </div>
    <nav class="nav" id="nav">
      <a class="nav-item active" href="#overview" data-section="overview">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round"><path d="M4 18V9M9.5 18V5M15 18v-6M20.5 18v-9"/></svg>
        总览
      </a>
      <a class="nav-item" href="#relay" data-section="relay">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round"><path d="M9 3v6M15 3v6M7 9h10v3a5 5 0 0 1-5 5 5 5 0 0 1-5-5V9ZM12 17v4"/></svg>
        接入配置
      </a>
      <a class="nav-item" href="#providers" data-section="providers">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round"><rect x="3" y="4" width="18" height="7" rx="2"/><rect x="3" y="13" width="18" height="7" rx="2"/><path d="M7 7.5h.01M7 16.5h.01"/></svg>
        服务商
      </a>
      <a class="nav-item" href="#capacity" data-section="capacity">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round"><path d="M5 20V10M12 20V4M19 20v-7"/><path d="M3 20h18"/></svg>
        并发与容量
      </a>
      <a class="nav-item" href="#voice" data-section="voice">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round"><path d="M12 3a3 3 0 0 1 3 3v6a3 3 0 0 1-6 0V6a3 3 0 0 1 3-3Z"/><path d="M6 11a6 6 0 0 0 12 0M12 17v4M8 21h8"/></svg>
        语音合成
      </a>
      <a class="nav-item" href="#devices" data-section="devices">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round"><rect x="4" y="3" width="16" height="18" rx="3"/><path d="M8 18h8"/></svg>
        设备
      </a>
      <a class="nav-item" href="#library" data-section="library">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round"><path d="M4 5.5A2.5 2.5 0 0 1 6.5 3H20v18H6.5A2.5 2.5 0 0 1 4 18.5ZM4 5.5v13"/></svg>
        书库
      </a>
      <a class="nav-item" href="#notes" data-section="notes">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round"><path d="M5 4h14v12l-4 4H5z"/><path d="M9 9h6M9 13h4"/></svg>
        笔记
      </a>
      <a class="nav-item" href="#telemetry" data-section="telemetry">
        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round"><path d="M3 13h4l2.5-7 4 14 2.5-7h5"/></svg>
        遥测
      </a>
    </nav>
    <div class="side-foot">
      <div><span>监听</span><code id="listen">…</code></div>
      <div><span>PID</span><code id="pid">…</code></div>
      <div><span>Python</span><code id="python">…</code></div>
    </div>
  </aside>

  <div class="content">
    <header class="top">
      <div>
        <p class="eyebrow" id="eyebrow">SERVICE CONSOLE</p>
        <h1 id="sectionTitle">总览</h1>
      </div>
      <div class="top-actions">
        <span class="live" id="live"><i class="dot" aria-hidden="true"></i><span id="liveText">正在连接…</span></span>
        <span class="updated" id="updated">—</span>
        <button class="btn ghost" id="refreshBtn" type="button">刷新</button>
      </div>
    </header>

    <main>
      <section class="panel" id="overview" aria-labelledby="h-overview">
        <div class="panel-head">
          <h2 id="h-overview">运行指标</h2>
          <span class="panel-sub">实时占用与服务就绪</span>
        </div>
        <div class="kpis">
          <article class="kpi">
            <p class="kpi-label">活跃会话</p>
            <p class="kpi-value"><span id="k-sessions">—</span><small>/ <span id="k-sessions-max">—</span></small></p>
            <div class="meter"><span id="m-sessions"></span></div>
          </article>
          <article class="kpi">
            <p class="kpi-label">WS 连接</p>
            <p class="kpi-value"><span id="k-sockets">—</span><small>/ <span id="k-sockets-max">—</span></small></p>
            <div class="meter"><span id="m-sockets"></span></div>
          </article>
          <article class="kpi">
            <p class="kpi-label">TTS 并发</p>
            <p class="kpi-value"><span id="k-tts">—</span><small>/ <span id="k-tts-max">—</span></small></p>
            <div class="meter"><span id="m-tts"></span></div>
          </article>
          <article class="kpi">
            <p class="kpi-label">TTS 缓存</p>
            <p class="kpi-value"><span id="k-cache">—</span><small><span id="k-cache-total">—</span></small></p>
            <div class="meter"><span id="m-cache"></span></div>
          </article>
          <article class="kpi">
            <p class="kpi-label">进程 RSS</p>
            <p class="kpi-value"><span id="k-rss">—</span></p>
          </article>
          <article class="kpi">
            <p class="kpi-label">可用内存</p>
            <p class="kpi-value"><span id="k-mem">—</span></p>
          </article>
          <article class="kpi">
            <p class="kpi-label">CPU 核数</p>
            <p class="kpi-value"><span id="k-cpu">—</span></p>
          </article>
          <article class="kpi">
            <p class="kpi-label">运行时长</p>
            <p class="kpi-value"><span id="k-uptime">—</span></p>
          </article>
        </div>
        <div class="chips" style="margin-top:14px" id="overviewChips"></div>
      </section>

      <section class="panel" id="relay" aria-labelledby="h-relay">
        <div class="panel-head">
          <h2 id="h-relay">接入配置</h2>
          <span class="panel-sub">阅读器 Settings → Voice Relay</span>
        </div>
        <div class="fields">
          <div>
            <span class="label">Relay URL</span>
            <div class="copyrow"><code id="relayUrl">…</code><button class="btn tiny" type="button" data-copy="relayUrl">复制</button></div>
          </div>
          <div>
            <span class="label">Device ID</span>
            <div class="copyrow"><code id="deviceId">…</code><button class="btn tiny" type="button" data-copy="deviceId">复制</button></div>
          </div>
          <div>
            <span class="label">Token</span>
            <div class="copyrow">
              <code id="deviceToken">••••••••••••</code>
              <button class="btn tiny" type="button" id="reveal">显示</button>
              <button class="btn tiny" type="button" data-copy="tokenValue">复制</button>
            </div>
          </div>
        </div>
        <p class="hint">设备用现有 URL / Token / Device ID 认证后，从 <code>/api/v1/device/config</code> 拉取本页配置。
          新增设备后，未登记的 Device ID 将不能访问 relay；Token 变更后旧 Token 有 15 分钟过渡期。</p>
      </section>

      <section class="panel" id="providers" aria-labelledby="h-providers">
        <div class="panel-head">
          <h2 id="h-providers">服务商</h2>
          <span class="panel-sub">ASR / LLM / 词典 / 生图</span>
        </div>
        <div class="providers">
          <article class="provider" id="prov-asr"><span class="p-name">ASR</span><span class="p-status" id="p-asr">…</span></article>
          <article class="provider" id="prov-llm"><span class="p-name">LLM</span><span class="p-status" id="p-llm">…</span></article>
          <article class="provider" id="prov-dict"><span class="p-name">词典</span><span class="p-status" id="p-dict">…</span></article>
          <article class="provider" id="prov-t2i"><span class="p-name">生图</span><span class="p-status" id="p-t2i">…</span></article>
        </div>
      </section>

      <section class="panel" id="capacity" aria-labelledby="h-capacity">
        <div class="panel-head">
          <h2 id="h-capacity">并发与容量</h2>
          <span class="panel-sub">保存后立即生效，无需重启</span>
        </div>
        <div class="chips" id="capacityChips" style="margin-bottom:14px"></div>
        <div class="form-grid">
          <label class="field"><span class="label">全局语音会话上限</span><input id="f-sessions" type="number" min="1" max="256" step="1" inputmode="numeric"></label>
          <label class="field"><span class="label">单设备会话上限</span><input id="f-per-device" type="number" min="1" max="16" step="1" inputmode="numeric"></label>
          <label class="field"><span class="label">WebSocket 连接上限</span><input id="f-sockets" type="number" min="1" max="1024" step="1" inputmode="numeric"></label>
          <label class="field"><span class="label">空闲回收（秒）</span><input id="f-idle" type="number" min="10" max="3600" step="10" inputmode="numeric"></label>
          <label class="field"><span class="label">TTS 并发上限</span><input id="f-tts" type="number" min="1" max="64" step="1" inputmode="numeric"></label>
        </div>
        <div class="actions">
          <button class="btn primary" id="settingsSave" type="button">保存</button>
          <button class="btn" id="settingsAuto" type="button">按服务器自动适配</button>
          <button class="btn" id="settingsReset" type="button">恢复环境变量</button>
        </div>
        <p class="hint" id="settingsHint">加载中…</p>
        <div class="cache-row">
          <span>TTS 缓存</span>
          <code id="cacheInfo">—</code>
          <button class="btn tiny" id="cacheClear" type="button">清空</button>
        </div>
        <p class="hint">覆盖值写入服务器 <code>run/config/runtime.json</code>（0600），重启与升级后仍然生效；上行 HTTP 连接池会按新上限重建。
          “自动适配”只按本机 CPU / 可用内存计算；若 ASR 上游并发更低，请配置 <code>ASR_ACCOUNT_CONCURRENCY</code>，建议值会以它为止。</p>
      </section>

      <section class="panel" id="voice" aria-labelledby="h-voice">
        <div class="panel-head">
          <h2 id="h-voice">语音合成</h2>
          <span class="panel-sub">edge-tts 音色与韵律，保存后对新合成生效</span>
        </div>
        <div class="form-grid">
          <label class="field"><span class="label">中文音色</span><select id="f-voice-zh">
            <option value="zh-CN-XiaoxiaoNeural">晓晓 · 女声（温柔，默认）</option>
            <option value="zh-CN-XiaoyiNeural">晓伊 · 女声（活泼）</option>
            <option value="zh-CN-YunxiNeural">云希 · 男声（年轻）</option>
            <option value="zh-CN-YunjianNeural">云健 · 男声（沉稳）</option>
            <option value="zh-CN-YunyangNeural">云扬 · 男声（播音）</option>
            <option value="zh-CN-YunxiaNeural">云夏 · 男声（少年）</option>
            <option value="zh-CN-liaoning-XiaobeiNeural">晓北 · 女声（东北）</option>
            <option value="zh-CN-shaanxi-XiaoniNeural">晓妮 · 女声（陕西）</option>
            <option value="zh-HK-HiuMaanNeural">晓曼 · 女声（粤语）</option>
            <option value="zh-HK-WanLungNeural">云龙 · 男声（粤语）</option>
            <option value="zh-TW-HsiaoChenNeural">晓臻 · 女声（台湾）</option>
            <option value="zh-TW-YunJheNeural">云哲 · 男声（台湾）</option>
          </select></label>
          <label class="field"><span class="label">英文音色</span><select id="f-voice-en">
            <option value="en-US-AriaNeural">Aria · 女声（默认）</option>
            <option value="en-US-JennyNeural">Jenny · 女声（清晰）</option>
            <option value="en-US-MichelleNeural">Michelle · 女声（柔和）</option>
            <option value="en-US-AnaNeural">Ana · 女童声</option>
            <option value="en-US-GuyNeural">Guy · 男声</option>
            <option value="en-US-ChristopherNeural">Christopher · 男声（低沉）</option>
            <option value="en-US-EricNeural">Eric · 男声（叙事）</option>
            <option value="en-US-RogerNeural">Roger · 男声（沉稳）</option>
            <option value="en-GB-SoniaNeural">Sonia · 女声（英式）</option>
            <option value="en-GB-RyanNeural">Ryan · 男声（英式）</option>
            <option value="en-AU-NatashaNeural">Natasha · 女声（澳式）</option>
            <option value="en-AU-WilliamNeural">William · 男声（澳式）</option>
          </select></label>
          <label class="field"><span class="label">语速</span><input id="f-rate" type="text" placeholder="+0%"></label>
          <label class="field"><span class="label">音量</span><input id="f-volume" type="text" placeholder="+0%"></label>
          <label class="field"><span class="label">音调</span><input id="f-pitch" type="text" placeholder="+0Hz"></label>
        </div>
        <div class="actions">
          <button class="btn primary" id="ttsSave" type="button">保存音色</button>
          <button class="btn" id="ttsPreviewZh" type="button">试听中文</button>
          <button class="btn" id="ttsPreviewEn" type="button">试听英文</button>
          <span class="hint" id="ttsPreviewHint" style="margin:0;align-self:center"></span>
        </div>
        <p class="hint" id="ttsHint">加载中…</p>
        <p class="hint">音色从下拉选择；语速 / 音量形如 <code>+10%</code>、<code>-20%</code>（±100%），音调形如 <code>+5Hz</code>、<code>-10Hz</code>。
          试听使用页面上尚未保存的值，只合成一段样音，不写入 <code>runtime.json</code>；保存后音色与三个参数一起写入缓存键，改参数后旧缓存不会被复用，改回原参数则直接命中。</p>
      </section>

      <section class="panel" id="devices" aria-labelledby="h-devices">
        <div class="panel-head">
          <h2 id="h-devices">设备管理</h2>
          <span class="panel-sub">服务端注册表，优先于环境变量</span>
        </div>
        <div class="toolbar">
          <input class="search" id="deviceSearch" type="search" placeholder="搜索 Device ID / 名称" autocomplete="off">
          <button class="btn" id="deviceNew" type="button">新增设备</button>
        </div>
        <div id="deviceTable" class="table devices"></div>
        <form id="deviceForm" class="form-grid" style="margin-top:14px" autocomplete="off">
          <label class="field"><span class="label">Device ID</span><input id="device-id" type="text" placeholder="reading-companion-001" spellcheck="false"></label>
          <label class="field"><span class="label">名称（可选）</span><input id="device-name" type="text" placeholder="客厅阅读器" spellcheck="false"></label>
          <label class="field"><span class="label">Relay URL</span><input id="device-url" type="text" placeholder="ws://host:8080/api/v1/voice/stream" spellcheck="false"></label>
          <label class="field"><span class="label">Token（新增留空自动生成）</span><input id="device-token" type="text" spellcheck="false"></label>
          <div class="actions" style="grid-column:1/-1">
            <button class="btn primary" type="submit">保存设备</button>
            <button class="btn" id="deviceCancel" type="button">取消编辑</button>
            <span class="hint" id="deviceFormHint" style="margin:0;align-self:center"></span>
          </div>
        </form>
      </section>

      <section class="panel" id="library" aria-labelledby="h-library">
        <div class="panel-head">
          <h2 id="h-library">阅读书库</h2>
          <span class="panel-sub">EPUB / TXT 上传、解析与引用索引</span>
        </div>
        <form id="bookForm" class="upload-grid" autocomplete="off">
          <label class="drop" id="drop">
            <input type="file" id="book-file" accept=".epub,.txt" hidden>
            <span class="drop-icon" aria-hidden="true">
              <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round"><path d="M12 16V4M7 9l5-5 5 5"/><path d="M4 16v2a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2v-2"/></svg>
            </span>
            <span class="drop-text"><strong id="dropText">拖拽文件或点击选择</strong><small>EPUB / TXT · 最大 64 MiB</small></span>
          </label>
          <label class="field"><span class="label">标题（可选）</span><input id="book-title" type="text" spellcheck="false"></label>
          <label class="field"><span class="label">作者（可选）</span><input id="book-author" type="text" spellcheck="false"></label>
          <div class="actions" style="grid-column:1/-1">
            <button class="btn primary" id="bookUpload" type="submit">上传并索引</button>
            <span class="hint" id="bookHint" style="margin:0;align-self:center"></span>
          </div>
        </form>
        <div class="toolbar">
          <input class="search" id="bookSearch" type="search" placeholder="搜索书名 / 作者" autocomplete="off">
          <button class="btn" id="bookRefresh" type="button">刷新列表</button>
        </div>
        <div id="bookList" class="list books"></div>
        <p class="hint">上传后服务端解析 <code>&lt;p&gt;</code> / <code>&lt;li&gt;</code> 段落并建立 FTS5 索引；同一文件（SHA-256 相同）不会重复解析。
          隐私：服务端不保存原始语音；引用、批注与 AI 摘要只保存文本。</p>
      </section>

      <section class="panel" id="notes" aria-labelledby="h-notes">
        <div class="panel-head">
          <h2 id="h-notes">笔记与引用</h2>
          <span class="panel-sub">由设备同步写入，只读</span>
        </div>
        <div class="toolbar">
          <input class="search" id="noteSearch" type="search" placeholder="搜索引用 / 笔记 / 书名" autocomplete="off">
        </div>
        <div id="annotationList" class="list"></div>
      </section>

      <section class="panel" id="telemetry" aria-labelledby="h-telemetry">
        <div class="panel-head">
          <h2 id="h-telemetry">遥测</h2>
          <span class="panel-sub">进程内计数器与延迟快照（/admin/metrics）</span>
        </div>
        <div class="kpis" id="metricCounters"></div>
        <div id="latencyTable" class="table" style="margin-top:14px"></div>
        <p class="hint">计数自本次进程启动累计（重启归零）；延迟为各直方图的平均值。上行重连、拒绝与断连出现增长时先看容量与服务商状态。</p>
      </section>
    </main>

    <footer>
      <span>服务 <code id="footService">voice-relay</code></span>
      <span>发布 <code id="footVersion">—</code></span>
      <span>平台 <code id="footPlatform">—</code></span>
      <span>仅限从 relay 主机访问；远程请走 SSH 隧道或 <code>RELAY_ADMIN_TOKEN</code>。</span>
    </footer>
  </div>
</div>
<div id="toast" role="status" aria-live="polite"></div>
<script>
const $ = (id) => document.getElementById(id);
const adminToken = new URLSearchParams(location.search).get("token") || "";
const adminHeaders = adminToken ? { "X-Admin-Token": adminToken } : {};
// Drop the token from the address bar before anyone copies this page: the URL
// also lands in browser history and in the referrer.
if (adminToken) history.replaceState({}, "", "/admin");

let tokenValue = "";
let tokenShown = false;
let settingsDirty = false;
let ttsDirty = false;
let devices = [];
let books = [];
let annotations = [];
let metricSamples = [];
let timers = [];
let connected = false;

const LIMITS = [
  ["maxConcurrentSessions", "f-sessions"],
  ["maxSessionsPerDevice", "f-per-device"],
  ["maxWsConnections", "f-sockets"],
  ["idleTimeoutSeconds", "f-idle"],
  ["ttsMaxConcurrent", "f-tts"]
];
const TTS_FIELDS = [
  ["voiceZh", "f-voice-zh"],
  ["voiceEn", "f-voice-en"],
  ["rate", "f-rate"],
  ["volume", "f-volume"],
  ["pitch", "f-pitch"]
];
const SECTIONS = {
  overview: ["SERVICE CONSOLE", "总览"],
  relay: ["ACCESS", "接入配置"],
  providers: ["PROVIDERS", "服务商"],
  capacity: ["CAPACITY", "并发与容量"],
  voice: ["VOICE", "语音合成"],
  devices: ["REGISTRY", "设备管理"],
  library: ["LIBRARY", "阅读书库"],
  notes: ["NOTES", "笔记与引用"],
  telemetry: ["TELEMETRY", "遥测"]
};
const COUNTERS = [
  ["语音会话", "voice_sessions_total"],
  ["ASR 请求", "asr_requests_total"],
  ["LLM 请求", "llm_requests_total"],
  ["TTS 请求", "tts_requests_total"],
  ["生图请求", "t2i_requests_total"],
  ["阅读问答", "reader_queries_total"],
  ["摘要请求", "summary_requests_total"],
  ["天气请求", "weather_requests_total"],
  ["上行重连", "upstream_reconnects_total"],
  ["拒绝连接", "ws_rejected_total"],
  ["设备断连", "websocket_disconnects_total"],
  ["认证失败", "admin_auth_failures_total"],
  ["并发变更", "runtime_limit_changes_total"],
  ["音频帧", "audio_frames_received_total"],
  ["丢弃帧", "audio_frames_dropped_total"]
];
const LATENCIES = [
  ["语音分段", "voice_latency_ms"],
  ["TTS 首帧", "tts_first_audio_ms"],
  ["阅读问答", "reader_query_ms"],
  ["摘要生成", "summary_latency_ms"]
];

function escapeHtml(value) {
  return String(value == null ? "" : value).replace(/[&<>"']/g, (ch) => ({
    "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;"
  }[ch]));
}
function fmt(number) {
  const value = Number(number);
  return Number.isFinite(value) ? new Intl.NumberFormat("zh-CN").format(Math.round(value)) : "—";
}
function mb(bytes) {
  const value = Number(bytes) / (1024 * 1024);
  return value >= 100 ? Math.round(value) + " MB" : (Math.round(value * 10) / 10) + " MB";
}
function humanMs(ms) {
  const value = Number(ms);
  if (!Number.isFinite(value) || value <= 0) return "—";
  return value >= 1000 ? (Math.round(value / 100) / 10) + " s" : Math.round(value) + " ms";
}
function duration(seconds) {
  const total = Math.max(0, Math.round(Number(seconds) || 0));
  const d = Math.floor(total / 86400);
  const h = Math.floor((total % 86400) / 3600);
  const m = Math.floor((total % 3600) / 60);
  if (d) return d + "d " + h + "h";
  if (h) return h + "h " + m + "m";
  return m + "m " + (total % 60) + "s";
}
function toast(text) {
  const el = $("toast");
  el.textContent = text;
  el.classList.add("show");
  clearTimeout(el._timer);
  el._timer = setTimeout(() => el.classList.remove("show"), 1800);
}
async function copyText(text, label) {
  try {
    await navigator.clipboard.writeText(text);
    toast(label + " 已复制");
  } catch (e) {
    const area = document.createElement("textarea");
    area.value = text;
    document.body.appendChild(area);
    area.select();
    document.execCommand("copy");
    area.remove();
    toast(label + " 已复制");
  }
}
async function api(path, options) {
  const response = await fetch(path, { cache: "no-store", ...options, headers: { ...adminHeaders, ...(options && options.headers) } });
  const body = await response.json().catch(() => ({}));
  if (!response.ok || body.ok === false) {
    const message = body.message || body.error || ("HTTP " + response.status);
    throw new Error(message);
  }
  return body;
}
function providerTone(value) {
  if (value === "configured" || value === "mock" || value === "local") return "ok";
  if (value === "missing_config" || value === "local_missing_data" || value === "disabled") return "bad";
  return "warn";
}
function setMeter(id, value, max) {
  const el = $(id);
  if (!el) return;
  const percent = max ? Math.min(100, (Number(value) || 0) / Number(max) * 100) : 0;
  el.style.width = percent + "%";
  el.classList.toggle("warn", percent >= 85);
}

function renderStatus(status) {
  connected = true;
  $("live").className = "live " + (status.ready ? "ok" : "warn");
  $("liveText").textContent = status.ready ? "运行中 · 已就绪" : "运行中 · 配置不完整";
  $("envChip").textContent = status.env || "未知环境";
  $("verChip").textContent = "v" + (status.version || "?");
  $("relayUrl").textContent = status.relayUrl || "未配置";
  $("deviceId").textContent = status.deviceId || "未配置";
  tokenValue = status.deviceToken || "";
  paintToken();
  $("listen").textContent = (status.bind || "?") + ":" + (status.port || "?");
  $("pid").textContent = status.pid || "—";
  $("python").textContent = status.python || "—";
  $("footService").textContent = status.service || "voice-relay";
  $("footVersion").textContent = (status.relayVersion || "?") + " · " + (status.version || "?");
  $("footPlatform").textContent = status.platform || "—";
  $("k-uptime").textContent = status.uptimeSeconds == null ? "—" : duration(status.uptimeSeconds);
  const chips = [];
  if (status.lanIps && status.lanIps.length) chips.push(["局域网 " + status.lanIps.join(" · "), ""]);
  if (status.bind && status.bind !== "127.0.0.1") chips.push(["对外监听 " + status.bind, "warn"]);
  if ((status.relayUrl || "").startsWith("ws://")) chips.push(["明文 ws:// 传输", "warn"]);
  const root = $("overviewChips");
  root.replaceChildren(...chips.map(([text, tone]) => {
    const span = document.createElement("span");
    span.className = "chip " + tone;
    span.textContent = text;
    return span;
  }));
  renderProviders(status.status || {});
}

function paintToken() {
  const el = $("deviceToken");
  if (!tokenValue) {
    el.textContent = "未配置";
    $("reveal").disabled = true;
    return;
  }
  $("reveal").disabled = false;
  el.textContent = tokenShown ? tokenValue : "••••••••••••";
  $("reveal").textContent = tokenShown ? "隐藏" : "显示";
}

function renderProviders(status) {
  for (const [key, value] of Object.entries({ asr: status.asr, llm: status.llm, dict: status.dict, t2i: status.t2i })) {
    const card = $("prov-" + key);
    const label = $("p-" + key);
    const tone = providerTone(value);
    card.className = "provider " + tone;
    label.textContent = value || "unknown";
  }
}

function setSelectValue(id, value) {
  const el = $(id);
  if (!value) return;
  // A saved short name that is not in the built-in list (an operator may
  // paste any Neural voice): keep it as an option so saving does not silently
  // replace it with the first entry.
  if (!Array.from(el.options).some((option) => option.value === value)) {
    const option = document.createElement("option");
    option.value = value;
    option.textContent = value + " · 自定义";
    el.appendChild(option);
  }
  el.value = value;
}

function renderSettings(settings) {
  const limits = settings.limits || {};
  const usage = settings.usage || {};
  const capacity = settings.capacity || {};
  const cache = settings.cache || {};
  for (const [name, id] of LIMITS) {
    const input = $(id);
    // Never overwrite the field the operator is typing in: the poll runs every
    // five seconds and would otherwise fight the input.
    if (limits[name] != null && document.activeElement !== input && !settingsDirty) input.value = limits[name];
  }
  const sessions = Number(usage.activeSessions) || 0;
  const sockets = Number(usage.wsConnections) || 0;
  const tts = Number(usage.ttsActive) || 0;
  $("k-sessions").textContent = fmt(sessions);
  $("k-sessions-max").textContent = fmt(limits.maxConcurrentSessions || 0);
  $("k-sockets").textContent = fmt(sockets);
  $("k-sockets-max").textContent = fmt(limits.maxWsConnections || 0);
  $("k-tts").textContent = fmt(tts);
  $("k-tts-max").textContent = fmt(limits.ttsMaxConcurrent || 0);
  setMeter("m-sessions", sessions, limits.maxConcurrentSessions);
  setMeter("m-sockets", sockets, limits.maxWsConnections);
  setMeter("m-tts", tts, limits.ttsMaxConcurrent);
  const cacheBytes = Number(cache.bytes) || 0;
  $("k-cache").textContent = cacheBytes ? mb(cacheBytes) : "0 MB";
  $("k-cache-total").textContent = cache.capacityBytes ? "/ " + mb(cache.capacityBytes) : "";
  setMeter("m-cache", cacheBytes, cache.capacityBytes);
  $("k-mem").textContent = capacity.memoryMb ? fmt(capacity.memoryMb) + " MB" : "—";
  $("k-cpu").textContent = capacity.cpu ? fmt(capacity.cpu) : "—";
  $("cacheInfo").textContent = (cache.entries || 0) + " 段 · " + mb(cacheBytes) + " / " + (cache.capacityBytes ? mb(cache.capacityBytes) : "未启用");
  $("cacheClear").disabled = !Number(cache.entries);
  const recommended = settings.recommended || {};
  const source = settings.source || {};
  const overridden = LIMITS.filter(([name]) => source[name] === "runtime").length;
  const chips = [
    ["CPU " + (capacity.cpu || "?") + " 核", ""],
    ["可用内存 " + (capacity.memoryMb ? capacity.memoryMb + " MB" : "未知"), ""],
    ["ASR 配额 " + (capacity.upstreamConcurrency || "未设置"), capacity.upstreamConcurrency ? "" : "warn"]
  ];
  const root = $("capacityChips");
  root.replaceChildren(...chips.map(([text, tone]) => {
    const span = document.createElement("span");
    span.className = "chip " + tone;
    span.textContent = text;
    return span;
  }));
  $("settingsHint").innerHTML = (overridden
    ? "<strong>" + overridden + "</strong> 项来自本页覆盖，其余来自环境变量。"
    : "全部来自环境变量。") +
    " 按本机 " + escapeHtml(capacity.cpu || "?") + " 核计算，建议值：" +
    escapeHtml(LIMITS.map(([name]) => name + "=" + (recommended[name] == null ? "—" : recommended[name])).join("、")) + "。";
  const voice = settings.tts || {};
  const ttsSource = settings.ttsSource || {};
  if (!ttsDirty) {
    for (const [label, id] of TTS_FIELDS) {
      if (voice[label] == null || document.activeElement === $(id)) continue;
      if ($(id).tagName === "SELECT") setSelectValue(id, voice[label]);
      else $(id).value = voice[label];
    }
  }
  const ttsOverridden = TTS_FIELDS.filter(([label]) => ttsSource[label] === "runtime").length;
  $("ttsHint").textContent = (ttsOverridden
    ? ttsOverridden + " 项来自本页覆盖，其余来自环境变量。"
    : "全部来自环境变量。") +
    " 当前中文 " + (voice.voiceZh || "—") + " · 英文 " + (voice.voiceEn || "—");
}

function renderMetrics(payload) {
  metricSamples = payload.samples || [];
  const cache = payload.cache || {};
  if (cache.bytes != null) {
    $("k-cache").textContent = mb(cache.bytes);
    $("cacheInfo").textContent = (cache.entries || 0) + " 段 · " + mb(cache.bytes) + " / " + (cache.capacityBytes ? mb(cache.capacityBytes) : "未启用");
    $("cacheClear").disabled = !Number(cache.entries);
    const settingsCache = { bytes: cache.bytes, capacityBytes: cache.capacityBytes };
    setMeter("m-cache", settingsCache.bytes, settingsCache.capacityBytes);
  }
  const sum = (name) => metricSamples.filter((s) => s.name === name).reduce((total, s) => total + Number(s.value || 0), 0);
  $("k-rss").textContent = mb(sum("relay_process_rss_bytes"));
  const root = $("metricCounters");
  root.replaceChildren(...COUNTERS.map(([label, name]) => {
    const card = document.createElement("article");
    card.className = "kpi";
    card.innerHTML = '<p class="kpi-label">' + escapeHtml(label) + '</p><p class="kpi-value">' + fmt(sum(name)) + "</p>";
    return card;
  }));
  const rows = [];
  for (const [label, name] of LATENCIES) {
    const count = sum(name + "_count");
    const total = sum(name + "_sum");
    const average = count ? total / count : 0;
    rows.push(
      '<div class="trow body" style="grid-template-columns:minmax(120px,1fr) 90px 90px">' +
      '<span class="grow">' + escapeHtml(label) + "</span>" +
      '<code class="grow">' + humanMs(average) + "</code>" +
      '<code class="grow">' + fmt(count) + " 次</code></div>"
    );
  }
  rows.unshift('<div class="trow head" style="grid-template-columns:minmax(120px,1fr) 90px 90px"><span>阶段</span><span>平均</span><span>样本</span></div>');
  $("latencyTable").innerHTML = rows.join("");
}

function renderDevices() {
  const query = $("deviceSearch").value.trim().toLowerCase();
  const rows = devices.filter((device) => !query ||
    String(device.deviceId || "").toLowerCase().includes(query) ||
    String(device.name || "").toLowerCase().includes(query));
  const root = $("deviceTable");
  if (!rows.length) {
    root.innerHTML = '<div class="empty">' + (devices.length
      ? "没有匹配的设备。"
      : "还没有服务端设备：当前使用环境变量中的默认 Token。新增设备后以本页为准。") + "</div>";
    return;
  }
  root.innerHTML = '<div class="trow head"><span>Device ID</span><span>名称</span><span>Relay URL</span><span>操作</span></div>' +
    rows.map((device, index) =>
      '<div class="trow body">' +
      '<code class="grow ellip">' + escapeHtml(device.deviceId) + "</code>" +
      '<span class="grow ellip">' + escapeHtml(device.name || "未命名") + "</span>" +
      '<code class="grow ellip">' + escapeHtml(device.relayUrl || "环境默认") + "</code>" +
      '<span class="actions">' +
      '<button class="btn tiny" type="button" data-device-edit="' + escapeHtml(device.deviceId) + '">编辑</button>' +
      '<button class="btn tiny danger" type="button" data-device-delete="' + escapeHtml(device.deviceId) + '">删除</button>' +
      "</span></div>"
    ).join("");
}

function deviceEdit(deviceId) {
  const device = devices.find((item) => item.deviceId === deviceId);
  if (!device) return;
  $("device-id").value = device.deviceId || "";
  $("device-id").readOnly = true;
  $("device-name").value = device.name || "";
  $("device-url").value = device.relayUrl || "";
  $("device-token").value = device.deviceToken || "";
  $("deviceFormHint").textContent = "正在编辑 " + (device.deviceId || "");
  $("deviceForm").scrollIntoView({ behavior: "smooth", block: "nearest" });
}

function deviceReset() {
  for (const id of ["device-id", "device-name", "device-url", "device-token"]) $(id).value = "";
  $("device-id").readOnly = false;
  $("deviceFormHint").textContent = "";
}

async function refreshDevices() {
  const body = await api("/admin/devices");
  devices = body.devices || [];
  renderDevices();
}

async function saveDevice(event) {
  event.preventDefault();
  const deviceId = $("device-id").value.trim();
  if (!/^[A-Za-z0-9._-]{1,64}$/.test(deviceId)) { toast("Device ID 只能包含字母、数字、. _ -"); return; }
  const payload = {
    deviceId,
    name: $("device-name").value.trim(),
    relayUrl: $("device-url").value.trim(),
    deviceToken: $("device-token").value.trim()
  };
  $("deviceSave").disabled = true;
  try {
    await api("/admin/devices", { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(payload) });
    toast("设备已保存");
    deviceReset();
    await refreshDevices();
    await refreshStatus();
  } catch (e) {
    toast(e.message || "保存失败");
  } finally {
    $("deviceSave").disabled = false;
  }
}

async function deleteDevice(deviceId) {
  if (!confirm("删除设备 " + deviceId + "？删除后该设备不能再访问 relay。")) return;
  try {
    await api("/admin/devices?deviceId=" + encodeURIComponent(deviceId), { method: "DELETE" });
    toast("设备已删除");
    deviceReset();
    await refreshDevices();
  } catch (e) {
    toast(e.message || "删除失败");
  }
}

function renderBooks() {
  const query = $("bookSearch").value.trim().toLowerCase();
  const rows = books.filter((book) => !query ||
    String(book.title || "").toLowerCase().includes(query) ||
    String(book.author || "").toLowerCase().includes(query));
  const root = $("bookList");
  if (!rows.length) {
    root.innerHTML = '<div class="empty">' + (books.length
      ? "没有匹配的书。"
      : "书库为空。上传一本 EPUB/TXT 后，设备即可进行有引用的问答。") + "</div>";
    return;
  }
  root.innerHTML = rows.map((book) => {
    const percent = Math.round((Number(book.progress) || 0) * 100);
    const tone = book.status === "ready" ? "ok" : (book.status === "failed" ? "bad" : "warn");
    const error = book.error ? " · " + escapeHtml(book.error.code + ": " + book.error.message) : "";
    return '<article class="card">' +
      '<div class="card-head"><span class="card-title">' + escapeHtml(book.title || book.book_id) + "</span>" +
      '<span class="status ' + tone + '">' + escapeHtml(book.status) + " " + percent + "%</span>" +
      '<span class="actions" style="margin-left:auto"><button class="btn tiny danger" type="button" data-book-delete="' + escapeHtml(book.book_id) + '" data-book-title="' + escapeHtml(book.title || "") + '">删除</button></span></div>' +
      '<div class="meter"><span style="width:' + percent + '%"></span></div>' +
      '<div class="card-meta">' + escapeHtml(book.author || "未知作者") + " · " + escapeHtml(book.book_id) +
      " · " + fmt(book.chapters) + " 章 / " + fmt(book.passages) + " 段" + error + "</div>" +
      "</article>";
  }).join("");
}

function renderAnnotations() {
  const query = $("noteSearch").value.trim().toLowerCase();
  const rows = annotations.filter((item) => !query ||
    String(item.quote || "").toLowerCase().includes(query) ||
    String(item.note || "").toLowerCase().includes(query) ||
    String(item.book_id || "").toLowerCase().includes(query));
  const root = $("annotationList");
  if (!rows.length) {
    root.innerHTML = '<div class="empty">' + (annotations.length
      ? "没有匹配的笔记。"
      : "还没有同步上来的笔记或引用。") + "</div>";
    return;
  }
  root.innerHTML = rows.map((item) =>
    '<article class="card">' +
    (item.quote ? '<p class="quote">' + escapeHtml(item.quote) + "</p>" : "") +
    (item.note ? '<p class="quote" style="border-color:rgba(251,191,36,.45)">' + escapeHtml(item.note) + "</p>" : "") +
    '<div class="card-meta">' + escapeHtml(item.kind) + " · " + escapeHtml(item.book_id) +
    " · " + escapeHtml(item.passage_id || "无段落") + " · " + escapeHtml(item.updated_at) + "</div>" +
    "</article>"
  ).join("");
}

async function refreshLibrary() {
  const body = await api("/admin/library");
  books = body.books || [];
  annotations = body.annotations || [];
  renderBooks();
  renderAnnotations();
}

async function deleteBook(bookId, title) {
  if (!confirm("删除《" + (title || bookId) + "》？服务端会隐藏这本书，设备和历史笔记不会被立即清除。")) return;
  try {
    await api("/admin/library/books?bookId=" + encodeURIComponent(bookId), { method: "DELETE" });
    toast("书籍已删除");
    await refreshLibrary();
  } catch (e) {
    toast(e.message || "删除失败");
  }
}

function updateDrop() {
  const file = $("book-file").files[0];
  $("dropText").textContent = file ? file.name : "拖拽文件或点击选择";
}

async function uploadBook(event) {
  event.preventDefault();
  const file = $("book-file").files[0];
  if (!file) { toast("请选择 EPUB 或 TXT 文件"); return; }
  const form = new FormData();
  form.append("file", file);
  form.append("title", $("book-title").value.trim());
  form.append("author", $("book-author").value.trim());
  const button = $("bookUpload");
  button.disabled = true;
  button.textContent = "上传中…";
  $("bookHint").textContent = "正在上传 " + file.name + "（" + mb(file.size) + "）";
  try {
    const body = await api("/admin/library/upload", { method: "POST", body: form });
    $("bookHint").textContent = body.duplicate ? "该书已存在，未重复解析。" : "上传成功，正在索引。";
    toast(body.duplicate ? "该书已存在" : "上传成功，正在索引");
    $("bookForm").reset();
    updateDrop();
    await refreshLibrary();
  } catch (e) {
    $("bookHint").textContent = "";
    toast(e.message || "上传失败");
  } finally {
    button.disabled = false;
    button.textContent = "上传并索引";
  }
}

async function saveSettings(payload) {
  const buttons = ["settingsSave", "settingsAuto", "settingsReset", "ttsSave"];
  buttons.forEach((id) => { $(id).disabled = true; });
  try {
    const body = await api("/admin/settings", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(payload)
    });
    settingsDirty = false;
    ttsDirty = false;
    for (const [name, id] of LIMITS) if (body.limits && body.limits[name] != null) $(id).value = body.limits[name];
    renderSettings(body);
    if (body.cache) {
      $("cacheInfo").textContent = (body.cache.entries || 0) + " 段 · " + mb(body.cache.bytes) + " / " + mb(body.cache.capacityBytes);
    }
    toast(payload.cacheClear ? "TTS 缓存已清空" : payload.tts ? "音色已保存" : "并发配置已生效");
  } catch (e) {
    toast(e.message || "保存失败");
  } finally {
    buttons.forEach((id) => { $(id).disabled = false; });
  }
}

async function refreshStatus() {
  try {
    renderStatus(await api("/admin/status"));
  } catch (e) {
    connected = false;
    $("live").className = "live bad";
    $("liveText").textContent = "无法连接";
  }
}

async function refreshSettings() {
  try {
    renderSettings(await api("/admin/settings"));
  } catch (e) {
    $("settingsHint").textContent = "并发配置读取失败：" + e.message;
  }
}

async function refreshMetrics() {
  try {
    renderMetrics(await api("/admin/metrics"));
  } catch (e) {
    $("latencyTable").innerHTML = '<div class="empty">遥测读取失败：' + escapeHtml(e.message) + "</div>";
  }
}

let tick = 0;
async function poll() {
  tick += 1;
  $("refreshBtn").disabled = true;
  const jobs = [refreshStatus(), refreshSettings(), refreshMetrics()];
  if (tick === 1 || tick % 6 === 0) jobs.push(refreshDevices());
  if (tick === 1 || tick % 3 === 0) jobs.push(refreshLibrary());
  await Promise.allSettled(jobs);
  $("refreshBtn").disabled = false;
  $("updated").textContent = "更新于 " + new Date().toLocaleTimeString("zh-CN", { hour12: false });
}

function startTimers() {
  stopTimers();
  poll();
  // A cycle is five seconds; the page only runs while it is visible, so an
  // open tab in the background does not keep querying the relay.
  timers = [setInterval(poll, 5000)];
}
function stopTimers() {
  timers.forEach((timer) => clearInterval(timer));
  timers = [];
}

function setupNavigation() {
  const links = Array.from(document.querySelectorAll(".nav-item"));
  const observer = new IntersectionObserver((entries) => {
    for (const entry of entries) {
      if (!entry.isIntersecting) continue;
      const id = entry.target.id;
      const meta = SECTIONS[id];
      if (!meta) continue;
      $("eyebrow").textContent = meta[0];
      $("sectionTitle").textContent = meta[1];
      links.forEach((link) => link.classList.toggle("active", link.dataset.section === id));
    }
  }, { rootMargin: "-30% 0px -60% 0px", threshold: 0 });
  for (const id of Object.keys(SECTIONS)) {
    const section = $(id);
    if (section) observer.observe(section);
  }
}

document.addEventListener("click", (event) => {
  const copy = event.target.closest("[data-copy]");
  if (copy) {
    const what = copy.getAttribute("data-copy");
    if (what === "tokenValue") {
      if (tokenValue) copyText(tokenValue, "Token"); else toast("Token 未配置");
      return;
    }
    const el = $(what);
    if (el) copyText(el.textContent, what === "relayUrl" ? "Relay URL" : "Device ID");
    return;
  }
  const edit = event.target.closest("[data-device-edit]");
  if (edit) { deviceEdit(edit.getAttribute("data-device-edit")); return; }
  const removeDevice = event.target.closest("[data-device-delete]");
  if (removeDevice) { deleteDevice(removeDevice.getAttribute("data-device-delete")); return; }
  const removeBook = event.target.closest("[data-book-delete]");
  if (removeBook) {
    deleteBook(removeBook.getAttribute("data-book-delete"), removeBook.getAttribute("data-book-title") || "");
  }
});

$("reveal").addEventListener("click", () => { tokenShown = !tokenShown; paintToken(); });
$("refreshBtn").addEventListener("click", () => { tick = 0; poll(); });
$("settingsSave").addEventListener("click", () => {
  const limits = {};
  for (const [name, id] of LIMITS) limits[name] = Number($(id).value);
  saveSettings({ limits });
});
$("settingsAuto").addEventListener("click", () => saveSettings({ auto: true }));
$("settingsReset").addEventListener("click", () => saveSettings({ reset: true }));
$("cacheClear").addEventListener("click", () => saveSettings({ cacheClear: true }));
for (const [, id] of LIMITS) $(id).addEventListener("input", () => { settingsDirty = true; });
for (const [, id] of TTS_FIELDS) $(id).addEventListener("input", () => { ttsDirty = true; });
$("ttsSave").addEventListener("click", () => {
  const tts = {};
  for (const [label, id] of TTS_FIELDS) tts[label] = $(id).value.trim();
  saveSettings({ tts });
});
for (const [id, lang] of [["ttsPreviewZh", "zh"], ["ttsPreviewEn", "en"]]) {
  $(id).addEventListener("click", () => previewVoice(lang));
}
let previewAudio = null;
async function previewVoice(lang) {
  const button = $(lang === "en" ? "ttsPreviewEn" : "ttsPreviewZh");
  const params = new URLSearchParams({
    voice: $(lang === "en" ? "f-voice-en" : "f-voice-zh").value,
    rate: $("f-rate").value.trim() || "+0%",
    volume: $("f-volume").value.trim() || "+0%",
    pitch: $("f-pitch").value.trim() || "+0Hz",
    lang
  });
  button.disabled = true;
  $("ttsPreviewHint").textContent = "合成中…";
  try {
    const response = await fetch("/admin/tts/preview?" + params.toString(), { cache: "no-store", headers: adminHeaders });
    if (!response.ok) {
      const body = await response.json().catch(() => ({}));
      throw new Error(body.message || body.error || ("HTTP " + response.status));
    }
    const url = URL.createObjectURL(await response.blob());
    if (previewAudio) {
      previewAudio.pause();
      URL.revokeObjectURL(previewAudio.src);
    }
    previewAudio = new Audio(url);
    previewAudio.addEventListener("ended", () => { $("ttsPreviewHint").textContent = "播放完毕"; });
    await previewAudio.play();
    $("ttsPreviewHint").textContent = "正在播放（含未保存的修改）";
  } catch (e) {
    $("ttsPreviewHint").textContent = "";
    toast(e.message || "试听失败");
  } finally {
    button.disabled = false;
  }
}
$("deviceForm").addEventListener("submit", saveDevice);
$("deviceNew").addEventListener("click", deviceReset);
$("deviceCancel").addEventListener("click", deviceReset);
$("deviceSearch").addEventListener("input", renderDevices);
$("bookForm").addEventListener("submit", uploadBook);
$("bookRefresh").addEventListener("click", refreshLibrary);
$("bookSearch").addEventListener("input", renderBooks);
$("noteSearch").addEventListener("input", renderAnnotations);
$("book-file").addEventListener("change", updateDrop);
const drop = $("drop");
["dragenter", "dragover"].forEach((name) => drop.addEventListener(name, (event) => {
  event.preventDefault();
  drop.classList.add("dragging");
}));
["dragleave", "drop"].forEach((name) => drop.addEventListener(name, (event) => {
  event.preventDefault();
  drop.classList.remove("dragging");
}));
drop.addEventListener("drop", (event) => {
  const file = event.dataTransfer && event.dataTransfer.files && event.dataTransfer.files[0];
  if (!file) return;
  const transfer = new DataTransfer();
  transfer.items.add(file);
  $("book-file").files = transfer.files;
  updateDrop();
});
drop.addEventListener("click", () => $("book-file").click());
document.addEventListener("visibilitychange", () => {
  if (document.hidden) stopTimers(); else startTimers();
});

setupNavigation();
paintToken();
startTimers();
</script>
</body>
</html>
"""
