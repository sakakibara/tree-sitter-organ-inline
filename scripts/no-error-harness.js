#!/usr/bin/env node
//
// no-error-harness.js -- adversarial no-ERROR/no-MISSING gate.
//
// Generates a deterministic input space (every corpus input plus
// mutations plus hostile generators), parses all of it in one
// `tree-sitter parse -q -d --paths` spawn, and fails on any input
// whose parse produced an ERROR node or entered error recovery.
//
// Detection: `parse -q` alone cannot see hidden MISSING tokens
// (recover_with_missing on a hidden symbol leaves exit code 0 and an
// ERROR-free printout), so the -d debug stream is segmented per file
// on `new_parse` lines and any segment containing `detect_error`
// marks its input as failed.
//
// Deterministic by construction: fixed SEED, mulberry32 PRNG, no
// wall-clock inputs. Bounded: the parse spawn carries a hard timeout.
//
// The parse spawn passes -r (force rebuild): the tree-sitter CLI
// keeps its own compiled-grammar cache at ~/.cache/tree-sitter/lib/,
// separate from this repo's Makefile build, and its staleness check
// can be fooled (e.g. by checkout-order mtimes), silently parsing
// against old scanner/grammar code -- undetectable from inside this
// script. -r always recompiles from the current src/, so the gate
// can never be skewed by a stale cache.
//
// Usage: node scripts/no-error-harness.js [--report] [--trees]
// Exit codes: 0 clean, 1 failures found, 2 setup/tooling error.

'use strict';

const fs = require('fs');
const path = require('path');
const cp = require('child_process');

const ROOT = path.resolve(__dirname, '..');
const OUT = path.join(ROOT, 'build', 'no-error-harness');
const TS = path.join(ROOT, 'node_modules', '.bin', 'tree-sitter');
const SEED = 0x5eed0261;
const PARSE_TIMEOUT_MS = 120000;
const MAX_INPUT_LEN = 4096;

const REPORT = process.argv.includes('--report');
const TREES = process.argv.includes('--trees');

function die(msg) { process.stderr.write(`error: ${msg}\n`); process.exit(2); }
if (!fs.existsSync(TS)) die('tree-sitter CLI missing (run pnpm install)');

function mulberry32(seed) {
  let a = seed >>> 0;
  return function () {
    a |= 0; a = (a + 0x6D2B79F5) | 0;
    let t = Math.imul(a ^ (a >>> 15), 1 | a);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}
const rand = mulberry32(SEED);
const randInt = (n) => Math.floor(rand() * n);

// Corpus extraction: sections are `===` fence, name, `===` fence,
// input lines, `---` fence, expected tree.
function corpusInputs() {
  const dir = path.join(ROOT, 'test', 'corpus');
  const inputs = [];
  for (const f of fs.readdirSync(dir).sort()) {
    const lines = fs.readFileSync(path.join(dir, f), 'utf8').split('\n');
    let i = 0;
    while (i < lines.length) {
      if (/^=+$/.test(lines[i])) {
        i++;
        while (i < lines.length && !/^=+$/.test(lines[i])) i++;
        i++;
        const buf = [];
        while (i < lines.length && !/^-+$/.test(lines[i])) { buf.push(lines[i]); i++; }
        while (buf.length && buf[buf.length - 1] === '') buf.pop();
        if (buf.length) inputs.push(buf.join('\n'));
        while (i < lines.length && !/^=+$/.test(lines[i])) i++;
      } else i++;
    }
  }
  return inputs;
}

const INSERT_SET = ['<', '>', '[', ']', '{', '}', '(', ')', '*', '/', '_', '+',
  '~', '=', '@', '\\', '$', '^', ':', ';', '-', ' ', 'x', '1', '月'];
const DELIMS = new Set('<>[]{}()*/_+~=@\\$^:;-'.split(''));

function* mutations(input) {
  const cs = Array.from(input);              // codepoints: stays valid UTF-8
  const n = cs.length;
  for (let i = 1; i < n; i++) yield cs.slice(0, i).join('');
  for (let i = 0; i < n; i++) yield cs.slice(0, i).concat(cs.slice(i + 1)).join('');
  for (let i = 0; i + 1 < n; i++) {
    const c2 = cs.slice(); [c2[i], c2[i + 1]] = [c2[i + 1], c2[i]];
    yield c2.join('');
  }
  for (let i = 0; i < n; i++) {
    const c = cs[i];
    const f = /[a-z]/.test(c) ? c.toUpperCase() : /[A-Z]/.test(c) ? c.toLowerCase() : null;
    if (f) { const c2 = cs.slice(); c2[i] = f; yield c2.join(''); }
  }
  for (let i = 0; i < n; i++) {
    if (DELIMS.has(cs[i])) {
      const c2 = cs.slice(); c2.splice(i, 0, cs[i]); yield c2.join('');
    }
  }
  for (const ins of INSERT_SET) {
    for (let k = 0; k < 6; k++) {
      const pos = randInt(n + 1);
      const c2 = cs.slice(); c2.splice(pos, 0, ins); yield c2.join('');
    }
  }
}

function hostile() {
  const out = [];
  const reps = [
    '*b*', '/i/', '_u_', '+s+', '=v=', '~c~',
    '[[t][d]]', '[[t]]', 'https://x.y', '<https://x.y>', '<<<r>>>', '<<t>>',
    '<2024-01-01>', '[2024-01-01]', '<2024-01-01 Mon 10:00 +1w -1d>',
    '<%%(diary)>', '<2026-04-28>--<2026-04-30>',
    '[cite:@k]', '[cite/s:@k]', '{{{m(a,b)}}}', 'src_c{x}', 'call_f(x)',
    '@@html:v@@', '[fn:l]', '[fn::b]', '<<anchor>>', '[50%]', '[1/2]',
    '\\\\', '\\alpha', '\\(x\\)', '$x$', '$$xy$$', 'a_b', 'a^b', 'a_{b}', 'text',
  ];
  for (const a of reps) for (const b of reps) out.push(a + b);
  out.push('<', '[', '[[', '[[a', '[[a]', '[[a][', '[[a][b', '[[a][b]',
    '{{{', '{{{m', '{{{m(', '{{{m(a', '{{{m(a)', '{{{m(a)}}', 'src_', 'src_c',
    'src_c[', 'src_c[h', 'src_c[h]', 'src_c{', 'src_c{x', 'call_', 'call_f',
    'call_f[', 'call_f[h]', 'call_f(', 'call_f(x', 'call_f(x)[', '@@', '@@html',
    '@@html:', '@@html:v', '@@html:v@', '\\(', '\\(x', '\\[', '\\[x', '$', '$$',
    '$$x', '$x', '[fn', '[fn:', '[fn:l', '[fn:l:', '[fn:l:b', '[cite', '[cite:',
    '[cite:@', '[cite:@k', '[cite:@k;', '[cite/', '[cite/s', '[cite/s:', '<<',
    '<<a', '<<a>', '<<<', '<<<r', '<<<r>', '<<<r>>', '<%%', '<%%(', '<%%(d',
    '<%%(d)', '<2024', '<2024-', '<2024-01', '<2024-01-01', '<2024-01-01 ',
    '[2024-01-01', '[2024-01-01 ', '<2024-01-01 Mon', '<2024-01-01 10:00',
    '<2026-04-28>--', '<2026-04-28>--<', '[50', '[50%', '[1/', '*a', '=a', '~a',
    '/a', '_a', '+a', 'a_', 'a^', 'a_{', 'a^{', 'a_{b', '\\', '\\a{', '\\a{}');
  out.push('[cite:]', '[cite:;]', '[cite: ]', '[cite:x]', '[cite/s:]',
    '[cite:@]', '[cite:;@k]', '[cite:@k;]', '[cite:a;b]', '[cite:@k[x]',
    '[cite:@k1 @k2]', '[/cite:@k]', '[/cite:]',
    '{{{}}}', 'src_{x}', 'call_(x)', '@@:v@@', '[fn:]', '<>', '[]', '<<>>',
    '<<<>>>', '{}', '$$$$', '@@@@', '\\{}', '[%]', '[/]', '[cite]');
  out.push('*a /b _c +d e+ c_ b/ a*', '*/_+x+_/*', '[[a][*b*]]',
    '{{{m(*a*,[[l]])}}}', '*a *b* c*', '=a =b= c=', '*_*_*_*_',
    '<<a<<b>>c>>', '[[[[a]]]]', '[[a][b][c]]',
    '*/*/', '*a =b* c= d', '*a ~b* c~ d', '/[/]', '_+a_ +b+',
    '/[[https://example.com]]', '/<https://x.y>', '*outer /i*nner/ end*');
  out.push('****', '//////', '____', '++++', '====', '~~~~', '<<<<<<', '>>>>>>',
    '[[[[', ']]]]', '{{{{', '}}}}', '((((', '))))', '@@@@@', '$$$$$', '\\\\\\\\',
    '^^^^', '____x', '****x');
  for (let c = 0x20; c < 0x7f; c++) {
    const ch = String.fromCharCode(c);
    out.push(ch, ch + ch, ch + ch + ch);
  }
  out.push('a\\\\\r\n', 'a\rb', '\t*a*\t', '*a\tb*', '<2024-01-01\t>', 'a \r\n b');
  return out;
}

fs.rmSync(OUT, { recursive: true, force: true });
fs.mkdirSync(path.join(OUT, 'in'), { recursive: true });

const seen = new Set();
const cases = [];
function add(s) {
  if (s.length === 0 || s.length > MAX_INPUT_LEN || seen.has(s)) return;
  seen.add(s);
  cases.push(s);
}
const corpus = corpusInputs();
for (const inp of corpus) add(inp);
for (const inp of corpus) for (const m of mutations(inp)) add(m);
for (const h of hostile()) add(h);

const paths = [];
for (let i = 0; i < cases.length; i++) {
  const p = path.join(OUT, 'in', `${String(i).padStart(6, '0')}.txt`);
  fs.writeFileSync(p, cases[i]);
  paths.push(p);
}
const listPath = path.join(OUT, 'list.txt');
fs.writeFileSync(listPath, paths.join('\n') + '\n');

const r = cp.spawnSync(TS, ['parse', '-q', '-d', '-r', '--paths', listPath], {
  cwd: ROOT, encoding: 'utf8', maxBuffer: 1024 * 1024 * 1024,
  timeout: PARSE_TIMEOUT_MS,
});
if (r.error && r.error.code === 'ETIMEDOUT') die('parse pass exceeded time bound');
if (r.error) die(`spawn failed: ${r.error.message}`);

// stdout: one summary line per file that has a visible ERROR range.
const errFlagged = new Set();
for (const line of (r.stdout || '').split('\n')) {
  const m = line.match(/^(\S+\.txt)\t/);
  if (m) errFlagged.add(m[1]);
}
// stderr: -d debug stream; `new_parse` opens file N's segment (list order).
// `detect_error` fires on every recovery, including hidden-MISSING ones.
const recFlagged = new Set();
{
  let idx = -1;
  for (const line of (r.stderr || '').split('\n')) {
    if (line.startsWith('new_parse')) { idx++; continue; }
    if (line.startsWith('detect_error') && idx >= 0 && idx < paths.length)
      recFlagged.add(paths[idx]);
  }
  if (idx + 1 !== paths.length)
    die(`debug segmentation mismatch: ${idx + 1} segments, ${paths.length} files`);
}

const failed = [...new Set([...errFlagged, ...recFlagged])].sort();
process.stdout.write(`checked ${cases.length} inputs, ${failed.length} failed\n`);

if (failed.length > 0 && (REPORT || TREES)) {
  for (const p of failed) {
    const input = fs.readFileSync(p, 'utf8');
    const how = errFlagged.has(p) ? 'ERROR' : 'MISSING-recovery';
    process.stdout.write(`FAIL ${how} ${JSON.stringify(input)}\n`);
  }
  if (TREES) {
    for (const p of failed.slice(0, 200)) {
      const rr = cp.spawnSync(TS, ['parse', p], {
        cwd: ROOT, encoding: 'utf8', timeout: 10000,
      });
      process.stdout.write(`--- ${JSON.stringify(fs.readFileSync(p, 'utf8'))}\n`);
      process.stdout.write((rr.stdout || '').trim() + '\n');
    }
  }
}
process.exit(failed.length === 0 ? 0 : 1);
