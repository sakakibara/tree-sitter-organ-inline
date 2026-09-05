#!/usr/bin/env node
//
// large-input-stress-test.js -- bounded parse-time regression tier for
// long SINGLE LINES.
//
// scripts/no-error-harness.js caps every generated input at 4096 bytes
// and says nothing about time, so it cannot see a super-linear parse
// that only shows up on a long line.  That is exactly the class this
// grammar shipped by accident: `lexer->get_column` re-walks the input
// from the start of the current row on every call, so asking it once per
// token made one 64 KB line take ~9 s, and each unclosed `[[`, `\(`,
// `_{`, `src_` or `call_` re-walked the rest of its line per candidate
// position on top of that.  A long line is the dangerous shape because
// the inline grammar is injected per paragraph / headline / table row,
// and a consumer exporting a document parses it on the main thread.
//
// Each shape repeats one unit to fill a single line, parses it under a
// wall-clock spawnSync bound with SIGKILL, and FAILS on the bound
// instead of hanging.  Linear parsing lands in tens of milliseconds, so
// the bound is loose enough not to flake on a loaded machine and still
// an order of magnitude under any return to quadratic.
//
// The bound must land on the native parser itself, not a wrapper around
// it: node_modules/.bin/tree-sitter is a Node script that spawns the
// native binary as a grandchild with inherited stdio, so signalling the
// direct child leaves that grandchild running and orphaned on a kill.
// Invoking the native tree-sitter-cli binary through `sh -c 'exec "$0"
// "$@"'` replaces the shell with the parser in place, so the killed
// process IS the one doing the work.
//
// The warm-up spawn passes -r (force rebuild): the tree-sitter CLI keeps
// its own compiled-grammar cache at ~/.cache/tree-sitter/lib/, separate
// from this repo's Makefile build, and its staleness check can be fooled
// (e.g. by checkout-order mtimes), silently timing old scanner code.
// The timed spawns then reuse that freshly built copy so the bound
// measures parsing, not compilation.

'use strict';

const fs = require('fs');
const path = require('path');
const cp = require('child_process');
const os = require('os');

const ROOT = path.resolve(__dirname, '..');
const TS_BIN = path.join(ROOT, 'node_modules', 'tree-sitter-cli',
  process.platform === 'win32' ? 'tree-sitter.exe' : 'tree-sitter');

const KB = 1024;
const LINE_BYTES = 128 * KB;
const TIMEOUT_MS = 3000;

// A long line of ordinary prose markup -- the shape a real document
// hits -- gets its own larger size, since that is where the reported
// freeze came from.
const PROSE_BYTES = 400 * KB;
const PROSE_TIMEOUT_MS = 5000;

if (!fs.existsSync(TS_BIN)) {
  process.stderr.write('error: tree-sitter CLI missing (run pnpm install)\n');
  process.exit(2);
}

// Repeat `unit` to fill exactly one long line, with a short first line
// so the long one is never also the first thing the scanner sees.
function line(unit, bytes) {
  const reps = Math.ceil(bytes / unit.length);
  return 'head\n' + unit.repeat(reps).slice(0, bytes) + '\n';
}

// Many long lines rather than one.  This is the shape that bounds how
// large the scanner's per-line COLUMN_BUDGET can be: that budget is
// spent once per line, so its cost scales with the line count, and a
// document of long paragraphs pays it thousands of times over.
function manyLines(unit, bytes, count) {
  const one = unit.repeat(Math.ceil(bytes / unit.length)).slice(0, bytes);
  return 'head\n' + (one + '\n').repeat(count);
}

const SHAPES = [
  // Unclosed construct openers: each one used to re-walk the rest of
  // the line per candidate position.
  { name: 'link opener run',        unit: '[[' },
  { name: 'link opener with text',  unit: '[[a' },
  { name: 'inline math opener run', unit: '\\(' },
  { name: 'display math opener run', unit: '\\[' },
  { name: 'braced subscript run',   unit: '_{' },
  { name: 'braced superscript run', unit: '^{' },
  { name: 'inline src opener run',  unit: 'src_' },
  { name: 'babel call opener run',  unit: 'call_' },
  { name: 'export snippet run',     unit: '@@' },
  { name: 'citation opener run',    unit: '[cite:' },
  { name: 'macro opener run',       unit: '{{{' },
  { name: 'target opener run',      unit: '<<' },
  { name: 'footnote opener run',    unit: '[fn:' },
  { name: 'dollar math run',        unit: '$' },
  // Emphasis / verbatim openers that never close: each one used to
  // search the rest of the line for a plausible close.
  { name: 'unclosed verbatim run',  unit: '=a ' },
  { name: 'unclosed code run',      unit: '~a ' },
  { name: 'unclosed bold run',      unit: '*a ' },
  { name: 'unclosed italic run',    unit: '/a ' },
  { name: 'unclosed underline run', unit: '_a ' },
  { name: 'unclosed strike run',    unit: '+a ' },
  // Closed constructs: many small tokens on one line, which is what the
  // per-token get_column walk made quadratic regardless of look-ahead.
  { name: 'bold spans',             unit: '*a* ' },
  { name: 'verbatim spans',         unit: '=a= ' },
  { name: 'code spans',             unit: '~a~ ' },
  { name: 'entities',               unit: '\\alpha ' },
  { name: 'macros',                 unit: '{{{m}}} ' },
  { name: 'targets',                unit: '<<t>> ' },
  { name: 'subscripts',             unit: 'a_b ' },
  { name: 'plain links',            unit: 'https://x.example ' },
  { name: 'timestamps',             unit: '<2024-01-01 Mon> ' },
  { name: 'citations',              unit: '[cite:@k] ' },
  { name: 'footnote refs',          unit: '[fn:l] ' },
  { name: 'regular links',          unit: '[[t][d]] ' },
  {
    name: 'mixed prose markup',
    unit: '*b* /i/ =v= ~c~ [[t][d]] \\alpha a_b [cite:@k] {{{m}}} <<t>> word ',
    bytes: PROSE_BYTES,
    timeout: PROSE_TIMEOUT_MS,
  },
  {
    // Same markup as above, spread over many long lines.  Guards the
    // per-line cost of COLUMN_BUDGET, which one long line barely shows.
    name: 'many long lines',
    unit: '*b* /i/ =v= ~c~ [[t][d]] \\alpha a_b [cite:@k] {{{m}}} <<t>> word ',
    bytes: 4 * KB,
    lineCount: 200,
    timeout: PROSE_TIMEOUT_MS,
  },
];

// Warm the CLI's grammar cache from the current src/ before timing.
const warm = path.join(os.tmpdir(), `org-inline-stress-warm-${process.pid}.orgi`);
fs.writeFileSync(warm, '*b*\n');
const w = cp.spawnSync('sh', ['-c', 'exec "$0" "$@"', TS_BIN, 'parse', '-q', '-r', warm], {
  cwd: ROOT, encoding: 'utf8', timeout: 300000,
});
fs.unlinkSync(warm);
if (w.error || w.status === null) {
  process.stderr.write(`error: grammar build failed: ${w.error ? w.error.message : w.signal}\n`);
  process.exit(2);
}

let failed = false;
for (const shape of SHAPES) {
  const bytes = shape.bytes || LINE_BYTES;
  const timeout = shape.timeout || TIMEOUT_MS;
  const tmp = path.join(os.tmpdir(),
    `org-inline-stress-${process.pid}-${shape.name.replace(/\W+/g, '_')}.orgi`);
  fs.writeFileSync(tmp, shape.lineCount
    ? manyLines(shape.unit, bytes, shape.lineCount)
    : line(shape.unit, bytes));

  const start = Date.now();
  const r = cp.spawnSync('sh', ['-c', 'exec "$0" "$@"', TS_BIN, 'parse', '-q', tmp], {
    cwd: ROOT, encoding: 'utf8', timeout, killSignal: 'SIGKILL',
  });
  const elapsed = Date.now() - start;
  fs.unlinkSync(tmp);

  const kb = bytes / KB;
  const what = shape.lineCount ? `${shape.lineCount} x ${kb} KB lines` : `${kb} KB line`;
  if (r.error && r.error.code === 'ETIMEDOUT') {
    console.log(`FAIL  ${shape.name}: ${what} did not parse within ${timeout}ms (quadratic regression?)`);
    failed = true;
    continue;
  }
  if (r.signal || r.status === null) {
    console.log(`FAIL  ${shape.name}: ${what} aborted (signal=${r.signal})`);
    failed = true;
    continue;
  }
  console.log(`PASS  ${shape.name}: ${what} parsed in ${elapsed}ms (bound ${timeout}ms)`);
}

process.exit(failed ? 1 : 0);
