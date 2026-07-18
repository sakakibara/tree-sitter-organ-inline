#!/bin/sh
# `\\` before CRLF must parse as line_break (corpus files cannot carry CR).
set -e
cd "$(dirname "$0")/.."
tmp=$(mktemp)
printf 'end\\\\\r\n' > "$tmp"
out=$(./node_modules/.bin/tree-sitter parse "$tmp") || true
rm -f "$tmp"
case "$out" in
  *line_break*) echo "PASS: CRLF line break" ;;
  *) echo "FAIL: expected line_break in parse tree"; echo "$out"; exit 1 ;;
esac

# A bare CR right before `_` must not count as a valid pre-close char,
# same as space/tab/LF (corpus files cannot carry CR).
tmp=$(mktemp)
printf '_foo\r_ bar' > "$tmp"
out=$(./node_modules/.bin/tree-sitter parse "$tmp") || true
rm -f "$tmp"
case "$out" in
  *underline*) echo "FAIL: underline should not close across a bare CR"; echo "$out"; exit 1 ;;
  *) echo "PASS: CR excluded from underline close" ;;
esac
