// Builds the documentation site: docs/*.md -> build/site/*.html, in the markup and with the
// stylesheet of sqlite.org (docs/vendor/sqlite.css, public domain; local additions in style.css).
// Usage: node docs/build.mjs [outdir]
//
// A page with a <!-- toc --> line is a "fancy" document: its ## ### #### headings are numbered
// and a table of contents goes at the marker. Other markers: <!-- latest-release -->,
// <!-- downloads -->, <!-- license -->.
//
// Release data comes from build/releases/, if present (pages.yml writes it): releases.json, as
// returned by GitHub's list-releases API, and <tag>.SHA3-256SUMS for each release.
//
// Exits non-zero if a link between pages or to an #anchor does not resolve, or if LEDGER_VERSION
// in src/ledger.c differs from the newest entry in changes.md. With RELEASE_TAG set (release.yml),
// also if the tag does not name that version, or (unless a pre-release) the entry has no date.
import { readFileSync, writeFileSync, mkdirSync, readdirSync, copyFileSync, existsSync } from 'node:fs';
import { execFileSync } from 'node:child_process';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { marked } from './vendor/marked.esm.js';

const src = dirname(fileURLToPath(import.meta.url));
const root = join(src, '..');
const out = process.argv[2] || join(root, 'build', 'site');
const REPO = 'https://github.com/LastByteLLC/sqlite-ledger';
const problems = [];

const esc = (s) => s.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
const strip = (h) => h.replace(/<[^>]+>/g, '').replace(/&amp;/g, '&').replace(/&#39;/g, "'").replace(/&quot;/g, '"');
const slug = (t) => strip(t).toLowerCase().replace(/[^a-z0-9]+/g, '_').replace(/^_|_$/g, '');
const vid = (v) => 'version_' + v.replace(/[^0-9A-Za-z]/g, '_');
marked.use({ renderer: { code: ({ text }) => `<blockquote><pre>\n${esc(text)}\n</pre></blockquote>\n` } });

// ---- Version and releases
const ledgerVersion = readFileSync(join(root, 'src', 'ledger.c'), 'utf8').match(/#define LEDGER_VERSION "([^"]+)"/)[1];
const top = readFileSync(join(src, 'changes.md'), 'utf8').match(/^### (\S+) \(([^)]+)\)$/m);
if (!top || top[2] !== ledgerVersion)
  problems.push(`changes.md: newest entry is ${top ? top[2] : 'missing'}, but src/ledger.c has LEDGER_VERSION ${ledgerVersion}`);
const tag = process.env.RELEASE_TAG;
if (tag && !new RegExp(`^v${ledgerVersion.replace(/\./g, '\\.')}(-[0-9A-Za-z.]+)?$`).test(tag))
  problems.push(`RELEASE_TAG ${tag} does not name version ${ledgerVersion}`);
if (tag && !tag.includes('-') && top && !/^\d{4}-\d\d-\d\d$/.test(top[1])) // pre-releases may be undated
  problems.push(`changes.md: give the ${ledgerVersion} entry a date (YYYY-MM-DD) before tagging`);

const relDir = join(root, 'build', 'releases');
const sums = (t) => {
  const f = join(relDir, t + '.SHA3-256SUMS');
  return existsSync(f) ? Object.fromEntries(readFileSync(f, 'utf8').trim().split('\n').map((l) => l.split(/\s+/).reverse())) : {};
};
const releases = existsSync(join(relDir, 'releases.json'))
  ? JSON.parse(readFileSync(join(relDir, 'releases.json'), 'utf8')).filter((r) => !r.draft && !r.prerelease).map((r) => ({
      version: r.tag_name.replace(/^v/, ''), date: r.published_at.slice(0, 10), sums: sums(r.tag_name),
      assets: r.assets.filter((a) => a.name !== 'SHA3-256SUMS') }))
  : [];
const latest = releases[0];

// ---- Generated blocks
const latestRelease = latest
  ? `<h3>Latest Release</h3>
<a href="changes.html#${vid(latest.version)}">Version ${latest.version}</a> (${latest.date}).
<a class="button" href="download.html">Download</a>
<a class="button" href="changes.html">Prior Releases</a>`
  : `<h3>Latest Release</h3>
No release has been published yet. Version ${ledgerVersion} is in development.
<a class="button" href="download.html">Build From Source</a>
<a class="button" href="changes.html">Release History</a>`;

const arch = (n) => (/arm64/.test(n) ? 'ARM64' : 'x86-64');
const PRODUCTS = [
  [/-src-/, 'Source Code', (v) => `Complete source tree for SQLite Ledger version ${v}, including the tests and the vendored libraries. This is a snapshot of the repository at the release tag.`],
  [/-doc-/, 'Documentation', () => 'Documentation as a bundle of static HTML files.'],
  [/-linux-/, 'Precompiled Binaries for Linux', (v, n) => `The loadable extension <code>ledger.so</code> for Linux on ${arch(n)}, version ${v}.`],
  [/-macos-/, 'Precompiled Binaries for macOS', (v, n) => `The loadable extension <code>ledger.dylib</code> for macOS on ${arch(n)}, version ${v}.`],
  [/-wasm32-/, 'WebAssembly', (v) => `The static archive <code>ledger-wasm32.a</code>, version ${v}, to be linked into a WebAssembly build of SQLite. See <a href="ledger.html#compiling_and_loading">Compiling and Loading</a>.`]];
const size = (b) => (b < 1048576 ? `${(b / 1024).toFixed(1)} KiB` : `${(b / 1048576).toFixed(2)} MiB`);
function downloads() {
  if (!latest)
    return `<p>No release has been published yet. To use version ${ledgerVersion}, build it from source as described <a href="#building_from_source">below</a>.</p>`;
  const rows = [], csv = [];
  for (const [re, head, desc] of PRODUCTS) {
    const files = latest.assets.filter((a) => re.test(a.name));
    if (!files.length) continue;
    rows.push(`<tr><td colspan="4"><b>${head}</b></td></tr>`);
    for (const a of files) {
      const h = latest.sums[a.name];
      rows.push(`<tr><td width="10"></td><td valign="top" align="right"><nobr><a href="${a.browser_download_url}">${a.name}</a></nobr><br>(${size(a.size)})</td>
<td width="5"></td>
<td valign="top">${desc(latest.version, a.name)}${h ? `<br><small style='color: #999;'>(SHA3-256: ${h})</small>` : ''}</td></tr>`);
      csv.push(`${head},${latest.version},${a.browser_download_url},${a.size},${h || ''}`);
    }
  }
  return `<table width="100%" cellpadding="5" cellspacing="0">
${rows.join('\n')}
</table>
<!-- Download product data for scripts to read
PRODUCT,VERSION,URL,SIZE-IN-BYTES,SHA3-HASH
${csv.join('\n')}
-->`;
}

// Appends the SHA3-256 hashes of each published release to its entry in changes.md.
const withHashes = (md) => md.replace(/^### \S+ \(([^)]+)\)$[\s\S]*?(?=^### |(?![\s\S]))/gm, (sec, v) => {
  const r = releases.find((x) => x.version === v);
  if (!r || !Object.keys(r.sums).length) return sec;
  return `${sec.trimEnd()}\n\n**Hashes:**\n\n${Object.entries(r.sums).map(([n, h]) => `1. SHA3-256 for ${n}: ${h}`).join('\n')}\n\n`;
});

const commonLinks = (cls, h) => `<div class="${cls}">
<h3${h}>Common Links</h3>
<ul class=nounderline>
<li> <a href="about.html">About SQLite Ledger</a> </li>
<li> <a href="quickstart.html">Getting Started</a> </li>
<li> <a href="ledger.html">The Ledger Extension</a>
<ul>
<li> <a href="ledger.html#interface_overview">Interface Overview</a>
<li> <a href="ledger.html#function_details">Function Details</a>
<li> <a href="ledger.html#erasable_ledgers">Erasable Ledgers</a>
<li> <a href="ledger.html#checkpoints">Checkpoints</a>
</ul>
</li>
<li> <a href="fileformat.html">The Ledger Format</a> </li>
<li> <a href="docs.html">All Documentation</a> </li>
<li> <a href="changes.html">Release History</a> </li>
<li> <a href="${REPO}/commits/main">Commit History</a> </li>
<li> <a href="${REPO}/issues">Bugs</a> </li>
</ul>
</div>`;

// ---- Pages
function updated(file) {
  let t = '';
  try { t = execFileSync('git', ['log', '-1', '--format=%ct', '--', file], { cwd: root, encoding: 'utf8' }).trim(); } catch {}
  return new Date(t ? t * 1000 : Date.now()).toISOString().slice(0, 19).replace('T', ' ') + 'Z';
}

function render(name) {
  const file = join(src, name + '.md');
  let md = readFileSync(file, 'utf8');
  if (name === 'changes') md = withHashes(md);
  md = md.replace('<!-- latest-release -->', latestRelease).replace('<!-- downloads -->', downloads())
    .replace('<!-- license -->', `<pre>\n${esc(readFileSync(join(root, 'LICENSE'), 'utf8'))}</pre>`);
  const fancy = /^<!-- toc -->$/m.test(md);
  let html = marked.parse(md.replace(/^<!-- toc -->$/m, '<div id="toc-here"></div>'));
  const ids = new Set(), toc = [], n = [0, 0, 0];
  let title = name === 'index' ? 'SQLite Ledger Home Page' : name;
  html = html.replace(/<h([1-4])>(.*?)<\/h\1>/g, (_, d, text) => {
    d = +d;
    if (d === 1) {
      title = strip(text);
      return fancy ? '' : `<h1 align="center">${text}</h1>`;
    }
    let num = '';
    if (fancy) {
      n[d - 2]++;
      n.fill(0, d - 1);
      num = n.slice(0, d - 1).join('.') + '. ';
    }
    const rel = name === 'changes' && strip(text).match(/^\S+ \((.+)\)$/);
    let id = rel ? vid(rel[1]) : slug(text), k = 1;
    while (ids.has(id)) id = `${slug(text)}_${++k}`;
    ids.add(id);
    if (fancy) toc.push(`<div class="fancy-toc${d - 1}"><a href="#${id}">${num}${strip(text)}</a></div>`);
    const h = fancy ? d - 1 : d; // sqlite.org numbers its sections from <h1>
    return `<h${h} id="${id}">${num ? `<span>${num}</span>` : ''}${text}</h${h}>`;
  });
  html = html.replace(/href="([^":#]+)\.md(#[^"]*)?"/g, (_, f, h) => `href="${f}.html${h || ''}"`);
  if (fancy) {
    html = html.replace('<div id="toc-here"></div>', `<details class="fancy_toc">
<summary>Table Of Contents</summary>
<div id="toc_sub">${toc.join('\n')}</div>
</details>`);
    html = `<div class=fancy>\n<div class="fancy_title">\n${title}\n</div>\n${html}</div>`;
  }
  if (name === 'index') html = commonLinks('rightsidebar desktoponly border2px', ' align="center"') + '\n' + html + '\n' + commonLinks('mobileonly', '');
  return { name, title, html, ids, file };
}

const MENU = [['about.html', 'About', 'wideonly'], ['docs.html', 'Documentation', 'desktoponly'],
  ['download.html', 'Download', 'desktoponly'], ['license.html', 'License', 'wideonly'], ['support.html', 'Support', 'desktoponly']];
const page = (p) => `<!DOCTYPE html>
<html lang="en"><head>
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<meta http-equiv="content-type" content="text/html; charset=UTF-8">
<link href="sqlite.css" rel="stylesheet">
<link href="style.css" rel="stylesheet">
<title>${p.title}</title>
</head>
<body>
<div class=nosearch>
<a class="wordmark" href="index.html">SQLite&nbsp;Ledger</a>
<div class="tagline desktoponly">
A verifiable change log<br>for SQLite tables.
</div>
<div class="menu mainmenu">
<ul>
<li><a href="index.html">Home</a>
<li class='mobileonly'><a href="javascript:void(0)" onclick='toggle_div("submenu")'>Menu</a>
${MENU.map(([h, t, c]) => `<li class='${c}'><a href="${h}">${t}</a>`).join('\n')}
<li class='search'><a href="${REPO}">GitHub</a>
</ul>
</div>
<div class="menu submenu" id="submenu">
<ul>
${MENU.map(([h, t]) => `<li><a href="${h}">${t}</a>`).join('\n')}
</ul>
</div>
</div>
<script>
function toggle_div(nm) {
  var w = document.getElementById(nm);
  w.style.display = w.style.display == "block" ? "none" : "block";
}
window.onbeforeunload = function(e){ document.getElementById("submenu").style.display = "none"; }
</script>
${p.html}
<p align="center"><small><i>This page was last updated on ${updated(p.file)}</i></small></p>
</body></html>
`;

const pages = readdirSync(src).filter((f) => f.endsWith('.md')).map((f) => render(f.slice(0, -3)));
const byName = new Map(pages.map((p) => [p.name + '.html', p]));
for (const p of pages)
  for (const [, href] of p.html.matchAll(/href="([^"]+)"/g)) {
    if (/^[a-z]+:/.test(href)) continue; // external, or the menu's javascript: link
    const [f, anchor] = href.split('#');
    const target = f ? byName.get(f) : p;
    if (!target || (anchor && !target.ids.has(anchor))) problems.push(`${p.name}.md: broken link ${href}`);
  }
if (problems.length) {
  console.error(problems.join('\n'));
  process.exit(1);
}
mkdirSync(out, { recursive: true });
for (const p of pages) writeFileSync(join(out, p.name + '.html'), page(p));
copyFileSync(join(src, 'vendor', 'sqlite.css'), join(out, 'sqlite.css'));
copyFileSync(join(src, 'style.css'), join(out, 'style.css'));
console.log(`${pages.length} pages -> ${out}${latest ? ` (latest release ${latest.version})` : ''}`);
