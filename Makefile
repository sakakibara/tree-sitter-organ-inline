# tree-sitter-organ-inline build
#
# Per-platform output to avoid clobbering across hosts on a shared checkout:
#   build/<os>-<arch>/org_inline.so

# The default build needs only a C compiler: parser.c and the tree_sitter
# headers are committed.  `make generate` (maintainers, after a grammar.js
# edit) is the only target that needs Node + pnpm/npm for tree-sitter-cli.

.PHONY: build generate check-generated clean test spec-check test-spec test-no-error test-stress _freshness

UNAME_S := $(shell uname -s | tr '[:upper:]' '[:lower:]')
UNAME_M := $(shell uname -m)
PLATFORM := $(UNAME_S)-$(UNAME_M)
BUILD_DIR := build/$(PLATFORM)
INLINE_SO := $(BUILD_DIR)/org_inline.so

INLINE_SOURCES = src/parser.c src/scanner.c
INLINE_HEADERS =
INLINE_CFLAGS  = -std=c99 -O2 -Wall -Wextra -Wpedantic -fPIC -I src

build: _freshness $(INLINE_SO)

# Warn (never fail) when grammar.js has uncommitted edits that the
# committed parser.c hasn't caught up to.  Gated on an actual uncommitted
# grammar.js change so a fresh clone or tarball stays silent; CI's
# check-generated is the hard guard.
_freshness:
	@if git rev-parse --git-dir >/dev/null 2>&1 \
	   && ! git diff --quiet -- grammar.js 2>/dev/null \
	   && [ src/parser.c -ot grammar.js ]; then \
		printf 'WARNING: grammar.js edited since src/parser.c was generated; run `make generate`.\n' >&2; \
	fi

$(BUILD_DIR):
	@mkdir -p $@

$(INLINE_SO): $(INLINE_SOURCES) $(INLINE_HEADERS) | $(BUILD_DIR)
	$(CC) $(INLINE_CFLAGS) -shared -o $@ $(INLINE_SOURCES)

# src/parser.c, src/grammar.json, src/node-types.json and src/tree_sitter/*.h
# are generated from grammar.js and committed so the default build needs no
# tree-sitter-cli.  Maintainer-only; deliberately NOT a build prerequisite,
# so a missing node_modules/ (every fresh clone) can't drag the npm toolchain
# into a build that only needs a C compiler.
generate: node_modules/.bin/tree-sitter
	./node_modules/.bin/tree-sitter generate

# CI guard: regenerating from grammar.js must reproduce the committed
# sources byte-for-byte.
check-generated: generate
	git diff --exit-code -- src/parser.c src/grammar.json src/node-types.json src/tree_sitter

node_modules/.bin/tree-sitter:
	@if command -v pnpm >/dev/null 2>&1; then \
		pnpm install --silent; \
	else \
		npm install --silent; \
	fi

test: build node_modules/.bin/tree-sitter
	./node_modules/.bin/tree-sitter test
	./scripts/test-crlf.sh
	@node scripts/no-error-harness.js
	@node scripts/large-input-stress-test.js

# Adversarial gate: parses the whole generated input space (every
# corpus input + deterministic mutations + hostile generators) and
# fails on ANY ERROR node or parser error-recovery (which is how
# hidden MISSING tokens surface).  Deterministic and bounded; see
# scripts/no-error-harness.js.
test-no-error: build node_modules/.bin/tree-sitter
	@node scripts/no-error-harness.js

# Parse-time gate for long single lines: the no-ERROR harness caps its
# inputs at 4096 bytes, so only this tier can see a construct that
# re-walks the rest of its line per candidate position.  Bounded and
# killed on the bound; see scripts/large-input-stress-test.js.
test-stress: build node_modules/.bin/tree-sitter
	@node scripts/large-input-stress-test.js

# Verify spec/org-inline.abnf and grammar.js list the same set of named
# rules.  Reads spec/.spec-check-ignores for shape-only ABNF rules
# (primitives, character classes, body shapes) that have no 1:1
# grammar.js counterpart by design.
spec-check:
	@node scripts/check-abnf-sync.js grammar.js spec/org-inline.abnf

# Per-rule positive/negative example tests under spec/examples/.
# Behavior matching: feeds each `+ input` line through the parser and
# asserts the named node appears; feeds each `- input` and asserts it
# does not.  Stronger than rule-name sync alone.
test-spec: build node_modules/.bin/tree-sitter
	@node scripts/test-rule-examples.js

clean:
	rm -rf build/
	rm -f org_inline.so   # legacy artefact
	rm -rf node_modules
