#include "tree_sitter/parser.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

enum InlineExternal {
    EXT_BOLD_OPEN = 0,    EXT_BOLD_CLOSE,
    EXT_ITALIC_OPEN,      EXT_ITALIC_CLOSE,
    EXT_UNDERLINE_OPEN,   EXT_UNDERLINE_CLOSE,
    EXT_STRIKE_OPEN,      EXT_STRIKE_CLOSE,
    EXT_VERBATIM_TOKEN,
    EXT_CODE_TOKEN,
    EXT_PLAIN_TEXT_TOKEN,
    EXT_LINK_REGULAR_TOKEN,
    EXT_LINK_PLAIN_TOKEN,
    EXT_LINK_ANGLE_TOKEN,
    EXT_LINK_RADIO_TOKEN,
    EXT_TS_OPEN_ACTIVE,
    EXT_TS_CLOSE_ACTIVE,
    EXT_TS_OPEN_INACTIVE,
    EXT_TS_CLOSE_INACTIVE,
    EXT_TS_DATE_TOKEN,
    EXT_TS_DAYNAME_TOKEN,
    EXT_TS_TIME_TOKEN,
    EXT_TS_TIME_RANGE_TOKEN,
    EXT_TS_REPEATER_TOKEN,
    EXT_TS_REPEATER_ALARM_TOKEN,
    EXT_TS_REPEATER_FILTER_TOKEN,
    EXT_TS_WARNING_TOKEN,
    EXT_TS_DIARY_TOKEN,
    EXT_TS_RANGE_SEPARATOR,
    EXT_CITATION_TOKEN,
    EXT_CITATION_OPEN,
    EXT_CITATION_STYLE,
    EXT_CITATION_COLON,
    EXT_CITATION_TEXT,
    EXT_CITATION_KEY,
    EXT_CITATION_SEPARATOR,
    EXT_CITATION_CLOSE,
    EXT_MACRO_TOKEN,
    EXT_INLINE_SRC_BLOCK_TOKEN,
    EXT_EXPORT_SNIPPET_TOKEN,
    EXT_FOOTNOTE_REF_TOKEN,
    EXT_TARGET_TOKEN,
    EXT_STATISTICS_COOKIE_TOKEN,
    EXT_LINE_BREAK_TOKEN,
    EXT_SUBSCRIPT_TOKEN,
    EXT_SUPERSCRIPT_TOKEN,
    EXT_ENTITY_TOKEN,
    EXT_LATEX_FRAGMENT_TOKEN,
    EXT_INLINE_BABEL_CALL_TOKEN,
    EXT_COUNT,
};

#define SPAN_STACK_MAX 16

/* ts_substate values */
#define TS_OUTSIDE        0
#define TS_EXPECT_DATE    1
#define TS_EXPECT_FIELDS  2

typedef struct {
    uint8_t span_stack[SPAN_STACK_MAX];
    uint8_t span_depth;
    uint8_t ts_substate;
    uint8_t ts_active;
    /* Citation sub-token state machine.  0 = outside; 1 = just opened
     * (`[cite` consumed; expect /style or :); 2 = in body (expect text /
     * @key / ; / ]). */
    uint8_t citation_state;
    /* The byte immediately before the next token to be matched.  Tracked
     * by `try_plain_text` (last char consumed before the break) and
     * reset to 0 (treat as BOL) at the start of each injection range.
     * Used by emphasis_open dispatch (try_emphasis_open) to enforce
     * Emacs's `org-emphasis-regexp-components` pre-character rule —
     * italic / bold / underline / strike open only when prev_char is
     * BOL (0), whitespace, or one of `('"{[`.  Without this guard,
     * `archive/2024-completed.org_archive::` opens an italic span on
     * `/2024…`.
     *
     * Stored as a uint8_t so any non-ASCII multi-byte char collapses to
     * its leading byte — that's enough for the ASCII-only set we
     * actually check against. */
    uint8_t prev_char;
} InlineState;

void *tree_sitter_org_inline_external_scanner_create(void) {
    return calloc(1, sizeof(InlineState));
}

void tree_sitter_org_inline_external_scanner_destroy(void *p) { free(p); }

unsigned tree_sitter_org_inline_external_scanner_serialize(void *p, char *b) {
    InlineState *s = (InlineState *)p;
    if (s->span_depth > SPAN_STACK_MAX) return 0;
    b[0] = (char)s->span_depth;
    for (uint8_t i = 0; i < s->span_depth; i++) b[1 + i] = (char)s->span_stack[i];
    b[1 + s->span_depth]     = (char)s->ts_substate;
    b[1 + s->span_depth + 1] = (char)s->ts_active;
    b[1 + s->span_depth + 2] = (char)s->citation_state;
    b[1 + s->span_depth + 3] = (char)s->prev_char;
    return (unsigned)(1 + s->span_depth + 4);
}

void tree_sitter_org_inline_external_scanner_deserialize(void *p, const char *b, unsigned l) {
    InlineState *s = (InlineState *)p;
    s->span_depth     = 0;
    s->ts_substate    = 0;
    s->ts_active      = 0;
    s->citation_state = 0;
    s->prev_char      = 0;
    if (l == 0) return;
    s->span_depth = (uint8_t)b[0];
    if (s->span_depth > SPAN_STACK_MAX) { s->span_depth = 0; return; }
    for (uint8_t i = 0; i < s->span_depth && (1u + i) < l; i++)
        s->span_stack[i] = (uint8_t)b[1 + i];
    unsigned base = 1 + s->span_depth;
    if (base     < l) s->ts_substate    = (uint8_t)b[base];
    if (base + 1 < l) s->ts_active      = (uint8_t)b[base + 1];
    if (base + 2 < l) s->citation_state = (uint8_t)b[base + 2];
    if (base + 3 < l) s->prev_char      = (uint8_t)b[base + 3];
}

static void span_push(InlineState *s, uint8_t marker) {
    if (s->span_depth < SPAN_STACK_MAX) s->span_stack[s->span_depth++] = marker;
}

static void span_pop(InlineState *s) {
    if (s->span_depth > 0) s->span_depth--;
}

static bool is_inline_opener(int32_t c) {
    return c == '*' || c == '/' || c == '_' || c == '+';
}

static bool is_digit(int32_t c) { return c >= '0' && c <= '9'; }
static bool is_alpha(int32_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

/* Emacs `\<` word-boundary rule for constructs that begin with an alpha
 * run (plain links, inline src, babel calls): the run only starts a
 * construct when the byte before it is not a word constituent.  BOL
 * (prev == 0) qualifies; alnum and `_` do not (so `xhttps://y` is one
 * word, not text + `https://y`). */
static bool word_boundary_pre(uint8_t prev) {
    return prev == 0 || !(is_alpha(prev) || is_digit(prev) || prev == '_');
}

typedef enum { PT_RUN_NONE, PT_RUN_YIELD } PtRunResult;

/* Called from a plain_text loop when lookahead is the first char of a
 * lowercase-alpha run at a word boundary (caller has verified the
 * pre-char with word_boundary_pre and called mark_end at this position).
 * Scans the contiguous alpha run and inspects the terminator to decide
 * whether it begins a construct that must dispatch on its own:
 *   - `proto://`  -> plain link (only when allow_link; matches the
 *                    span_depth==0 gate on try_link_plain dispatch)
 *   - `src_`      -> inline src block (when its symbol is valid)
 *   - `call_`     -> inline babel call (when its symbol is valid)
 * On PT_RUN_YIELD the caller emits the accumulated plain_text (ending at
 * the mark_end set before the run) so the next scan re-lexes the run as
 * the construct.  On PT_RUN_NONE the run is ordinary text: the lexer has
 * advanced across it (committed to the current plain_text token) and
 * prev_char has been updated; the caller continues scanning. */
/* Registered Org link types that form a plain link WITHOUT `://`
 * (Emacs `org-link-plain-re` matches `<type>:<path>` for these).  Any
 * other protocol must use the `://` form.  None begin with `s`/`c`, so
 * they never collide with the inline-src / babel-call dispatch. */
static const char *const kNonSlashProtocols[] = {
    "mailto", "doi", "id", "news", "file", "info", "help", "elisp",
};

static bool proto_known_nonslash(const char *p, int n) {
    for (size_t i = 0; i < sizeof(kNonSlashProtocols) / sizeof(*kNonSlashProtocols); i++) {
        const char *t = kNonSlashProtocols[i];
        int j = 0;
        while (j < n && t[j] && t[j] == p[j]) j++;
        if (j == n && t[j] == '\0') return true;
    }
    return false;
}

static PtRunResult scan_boundary_alpha_run(InlineState *s, TSLexer *lexer,
                                           const bool *valid_symbols,
                                           bool allow_link) {
    char buf[8];
    int n = 0;
    uint8_t last = 0;
    while (is_alpha(lexer->lookahead)) {
        if (n < (int)sizeof(buf)) buf[n] = (char)lexer->lookahead;
        n++;
        last = (uint8_t)(lexer->lookahead & 0xFF);
        lexer->advance(lexer, false);
    }
    int32_t term = lexer->lookahead;
    if (term == ':' && allow_link) {
        lexer->advance(lexer, false);
        last = ':';
        if (lexer->lookahead == '/') {
            lexer->advance(lexer, false);
            last = '/';
            if (lexer->lookahead == '/') return PT_RUN_YIELD;   /* proto:// */
            if (proto_known_nonslash(buf, n)) return PT_RUN_YIELD; /* file:/p */
        } else if (proto_known_nonslash(buf, n)) {
            return PT_RUN_YIELD;                                 /* mailto:x */
        }
    } else if (term == '_') {
        if (valid_symbols[EXT_INLINE_SRC_BLOCK_TOKEN]
            && n == 3 && buf[0] == 's' && buf[1] == 'r' && buf[2] == 'c')
            return PT_RUN_YIELD;
        if (valid_symbols[EXT_INLINE_BABEL_CALL_TOKEN]
            && n == 4 && buf[0] == 'c' && buf[1] == 'a' && buf[2] == 'l' && buf[3] == 'l')
            return PT_RUN_YIELD;
    }
    s->prev_char = last;
    return PT_RUN_NONE;
}

/* A marker (`=`, `~`, `$`, `_`, `^`, ...) has been consumed while probing
 * for a construct that turned out not to match, and input has now ended.
 * The consumed chars would be orphaned — the plain_text fallback has
 * nothing left to consume — so emit them as literal text rather than
 * failing the scan, which would otherwise ERROR on common text like a
 * trailing `=`/`$` (`price $5`) or `snake_case_`.  Only fires at EOF; off
 * EOF it returns false so the normal plain_text fallback still runs. */
static bool orphan_as_text(TSLexer *lexer, const bool *valid_symbols) {
    if (lexer->eof(lexer) && valid_symbols[EXT_PLAIN_TEXT_TOKEN]) {
        lexer->mark_end(lexer);
        lexer->result_symbol = (TSSymbol)EXT_PLAIN_TEXT_TOKEN;
        return true;
    }
    return false;
}

static bool try_verbatim(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    (void)s;
    if (!valid_symbols[EXT_VERBATIM_TOKEN]) return false;
    if (lexer->lookahead != '=') return false;
    lexer->advance(lexer, false);
    bool consumed = false;
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (c == '=') {
            lexer->advance(lexer, false);
            if (!consumed) return orphan_as_text(lexer, valid_symbols);
            lexer->result_symbol = (TSSymbol)EXT_VERBATIM_TOKEN;
            return true;
        }
        if (c == '\n') return false;
        lexer->advance(lexer, false);
        consumed = true;
    }
    return orphan_as_text(lexer, valid_symbols);
}

static bool try_code(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    (void)s;
    if (!valid_symbols[EXT_CODE_TOKEN]) return false;
    if (lexer->lookahead != '~') return false;
    lexer->advance(lexer, false);
    bool consumed = false;
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (c == '~') {
            lexer->advance(lexer, false);
            if (!consumed) return orphan_as_text(lexer, valid_symbols);
            lexer->result_symbol = (TSSymbol)EXT_CODE_TOKEN;
            return true;
        }
        if (c == '\n') return false;
        lexer->advance(lexer, false);
        consumed = true;
    }
    return orphan_as_text(lexer, valid_symbols);
}

/* Consume a plain-link path, per Emacs `org-link-plain-re`: stop at
 * whitespace / `<` / `>` / `[` / `]`; allow balanced parens; and require
 * the path to END in a non-punctuation char (mark_end trails the last
 * such char so trailing `.`/`,`/`)` etc. are excluded).  Returns true
 * iff at least one valid final char was consumed. */
static bool scan_plain_url_path(TSLexer *lexer) {
    int paren = 0;
    bool valid_final = false;
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r'
            || c == '<' || c == '>' || c == '[' || c == ']') break;
        if (c == '(') {
            lexer->advance(lexer, false);
            paren++;
            continue;
        }
        if (c == ')') {
            if (paren == 0) break;       /* unbalanced close ends the path */
            lexer->advance(lexer, false);
            paren--;
            lexer->mark_end(lexer);      /* a balanced group is a valid final */
            valid_final = true;
            continue;
        }
        if (c == '.' || c == ',' || c == ';' || c == ':' || c == '!'
            || c == '?' || c == '\'' || c == '"') {
            lexer->advance(lexer, false);  /* punctuation: not a valid final */
            continue;
        }
        lexer->advance(lexer, false);
        lexer->mark_end(lexer);
        valid_final = true;
    }
    return valid_final;
}

static bool try_link_plain(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (!valid_symbols[EXT_LINK_PLAIN_TOKEN]) return false;
    lexer->mark_end(lexer);
    bool got_proto = false;
    char proto[16];
    int  plen = 0;
    while (!lexer->eof(lexer) &&
           ((lexer->lookahead >= 'a' && lexer->lookahead <= 'z') ||
            (lexer->lookahead >= 'A' && lexer->lookahead <= 'Z'))) {
        /* If we've consumed at least one alpha and the next char starts
         * `src_LANG{...}` or `call_BABEL(...)`, stop here so the outer
         * scan can dispatch to inline_src_block / inline_babel_call.
         * Mirror of the same checks in the outer plain_text loop
         * (`try_plain_text` body) so we don't shadow those constructs
         * when they appear after alpha-only plain text. */
        if (got_proto && lexer->lookahead == 's'
            && valid_symbols[EXT_INLINE_SRC_BLOCK_TOKEN]) {
            lexer->mark_end(lexer);
            lexer->advance(lexer, false);
            bool is_src = false;
            if (lexer->lookahead == 'r') {
                lexer->advance(lexer, false);
                if (lexer->lookahead == 'c') {
                    lexer->advance(lexer, false);
                    if (lexer->lookahead == '_') is_src = true;
                }
            }
            if (is_src) {
                lexer->result_symbol = (TSSymbol)EXT_PLAIN_TEXT_TOKEN;
                return true;
            }
            if (plen < (int)sizeof(proto)) proto[plen++] = 's';
            got_proto = true;
            continue;
        }
        if (got_proto && lexer->lookahead == 'c'
            && valid_symbols[EXT_INLINE_BABEL_CALL_TOKEN]) {
            lexer->mark_end(lexer);
            lexer->advance(lexer, false);
            bool is_call = false;
            if (lexer->lookahead == 'a') {
                lexer->advance(lexer, false);
                if (lexer->lookahead == 'l') {
                    lexer->advance(lexer, false);
                    if (lexer->lookahead == 'l') {
                        lexer->advance(lexer, false);
                        if (lexer->lookahead == '_') is_call = true;
                    }
                }
            }
            if (is_call) {
                lexer->result_symbol = (TSSymbol)EXT_PLAIN_TEXT_TOKEN;
                return true;
            }
            if (plen < (int)sizeof(proto)) proto[plen++] = 'c';
            got_proto = true;
            continue;
        }
        if (plen < (int)sizeof(proto)) proto[plen++] = (char)lexer->lookahead;
        s->prev_char = (uint8_t)(lexer->lookahead & 0xFF);
        lexer->advance(lexer, false);
        got_proto = true;
    }
    if (!got_proto) return false;
    if (lexer->lookahead == ':') {
        lexer->advance(lexer, false);
        s->prev_char = ':';
        /* A plain link is either `<proto>://<path>` (any protocol) or a
         * registered `<proto>:<path>` type that omits the `//`. */
        bool is_link = proto_known_nonslash(proto, plen);
        if (!is_link && lexer->lookahead == '/') {
            lexer->advance(lexer, false);
            s->prev_char = '/';
            if (lexer->lookahead == '/') {
                lexer->advance(lexer, false);
                is_link = true;
            }
        }
        if (is_link && scan_plain_url_path(lexer)) {
            lexer->result_symbol = (TSSymbol)EXT_LINK_PLAIN_TOKEN;
            return true;
        }
    }
    if (!valid_symbols[EXT_PLAIN_TEXT_TOKEN]) return false;
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        /* Yield before a `proto://` / `src_` / `call_` that begins at a
         * word boundary, so the next scan dispatches the construct
         * instead of swallowing it as plain text.  try_link_plain is
         * only dispatched at span_depth==0, so link detection here is
         * always allowed. */
        if (c >= 'a' && c <= 'z' && word_boundary_pre(s->prev_char)) {
            lexer->mark_end(lexer);
            if (scan_boundary_alpha_run(s, lexer, valid_symbols, true) == PT_RUN_YIELD) {
                lexer->result_symbol = (TSSymbol)EXT_PLAIN_TEXT_TOKEN;
                return true;
            }
            continue;
        }
        if (c == '[' && (valid_symbols[EXT_LINK_REGULAR_TOKEN] || valid_symbols[EXT_TS_OPEN_INACTIVE] || valid_symbols[EXT_CITATION_TOKEN] || valid_symbols[EXT_FOOTNOTE_REF_TOKEN] || valid_symbols[EXT_STATISTICS_COOKIE_TOKEN])) break;
        if (c == '{' && valid_symbols[EXT_MACRO_TOKEN]) break;
        if (c == '@' && valid_symbols[EXT_EXPORT_SNIPPET_TOKEN]) break;
        if (c == '\\' && (valid_symbols[EXT_LINE_BREAK_TOKEN] || valid_symbols[EXT_ENTITY_TOKEN] || valid_symbols[EXT_LATEX_FRAGMENT_TOKEN])) break;
        if (c == '$' && valid_symbols[EXT_LATEX_FRAGMENT_TOKEN]) break;
        if (c == '^' && valid_symbols[EXT_SUPERSCRIPT_TOKEN]) break;
        if (c == '_' && valid_symbols[EXT_SUBSCRIPT_TOKEN]) break;
        if (c == '=' && valid_symbols[EXT_VERBATIM_TOKEN]) break;
        if (c == '~' && valid_symbols[EXT_CODE_TOKEN]) break;
        if (c == '<' && (valid_symbols[EXT_LINK_ANGLE_TOKEN] || valid_symbols[EXT_LINK_RADIO_TOKEN] || valid_symbols[EXT_TS_OPEN_ACTIVE])) break;
        if (c == 's' && valid_symbols[EXT_INLINE_SRC_BLOCK_TOKEN]) {
            lexer->mark_end(lexer);
            lexer->advance(lexer, false);
            bool is_src = false;
            if (lexer->lookahead == 'r') {
                lexer->advance(lexer, false);
                if (lexer->lookahead == 'c') {
                    lexer->advance(lexer, false);
                    if (lexer->lookahead == '_') is_src = true;
                }
            }
            if (is_src) {
                lexer->result_symbol = (TSSymbol)EXT_PLAIN_TEXT_TOKEN;
                return true;
            }
            continue;
        }
        if (c == 'c' && valid_symbols[EXT_INLINE_BABEL_CALL_TOKEN]) {
            lexer->mark_end(lexer);
            lexer->advance(lexer, false);
            bool is_call = false;
            if (lexer->lookahead == 'a') {
                lexer->advance(lexer, false);
                if (lexer->lookahead == 'l') {
                    lexer->advance(lexer, false);
                    if (lexer->lookahead == 'l') {
                        lexer->advance(lexer, false);
                        if (lexer->lookahead == '_') is_call = true;
                    }
                }
            }
            if (is_call) {
                lexer->result_symbol = (TSSymbol)EXT_PLAIN_TEXT_TOKEN;
                return true;
            }
            continue;
        }
        if (is_inline_opener(c)) break;
        /* Record the byte we're about to consume so the next scanner
         * call can read it as `prev_char`.  Multi-byte chars collapse
         * to their first byte (sufficient for the ASCII-only set the
         * emphasis pre-char check uses). */
        s->prev_char = (uint8_t)(c & 0xFF);
        lexer->advance(lexer, false);
    }
    lexer->mark_end(lexer);
    lexer->result_symbol = (TSSymbol)EXT_PLAIN_TEXT_TOKEN;
    return true;
}

/* --- Combined bracket handlers -----------------------------------------
 * These functions are called AFTER the opening bracket has been consumed
 * and mark_end has been called. The bracket is the scan start; mark_end
 * is already set to after the bracket.
 *
 * By calling mark_end before dispatching, we guarantee that even if the
 * sub-matchers fail, the caller can still emit the bracket as part of
 * plain_text (by returning false and letting the plain_text handler
 * consume what's left). Since mark_end is already called after the
 * bracket, returning false is safe — the outer scan will not be confused
 * because we handle the bracket entirely within one entry point.
 *
 * Wait — that doesn't work either. The functions are called from the scan
 * function after we've advanced past the bracket. If they return false,
 * the outer scan function's subsequent try_* calls will see a post-bracket
 * position.
 *
 * CORRECT architecture: a combined function that advances the bracket and
 * then dispatches WITHOUT returning false mid-way. It must emit SOME token
 * (even plain_text) when it returns true, or emit nothing and return false
 * only if the bracket itself doesn't match any known pattern.
 *
 * For '<':
 *   - '<' + '<' + '<' = radio link (if valid)
 *   - '<' + alpha    = angle link (if valid)
 *   - '<' + digit    = timestamp active (if valid)
 *   - otherwise      = not handled (return false; bracket consumed as plain_text)
 *
 * For '[':
 *   - '[' + '['     = regular link
 *   - '[' + digit   = timestamp inactive
 *   - otherwise     = not handled
 * ----------------------------------------------------------------------- */

/* Called when lookahead is '<'. Advances past '<', then dispatches. */
static bool try_angle_or_ts_active(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    (void)s;
    if (lexer->lookahead != '<') return false;

    bool want_link_angle = valid_symbols[EXT_LINK_ANGLE_TOKEN];
    bool want_link_radio = valid_symbols[EXT_LINK_RADIO_TOKEN];
    bool want_ts_active  = valid_symbols[EXT_TS_OPEN_ACTIVE];
    bool want_target     = valid_symbols[EXT_TARGET_TOKEN];

    if (!want_link_angle && !want_link_radio && !want_ts_active && !want_target) return false;

    lexer->advance(lexer, false);  /* consume first '<' */

    /* Radio link: '<<<' */
    if (lexer->lookahead == '<' && (want_link_radio || want_target)) {
        lexer->advance(lexer, false);  /* second '<' */

        /* Target: '<<' + non-bracket content + '>>' (exactly 2 angle brackets, not 3).
         * Per ABNF `target = "<<" 1*non-bracket ">>"`, the body must
         * contain at least one non-bracket char; bare '<<>>' is not
         * a valid target. */
        if (lexer->lookahead != '<') {
            if (!want_target) return orphan_as_text(lexer, valid_symbols);
            /* Consume until '>>' */
            bool body_nonempty = false;
            while (!lexer->eof(lexer)) {
                int32_t c = lexer->lookahead;
                if (c == '\n' || c == '[' || c == ']') return orphan_as_text(lexer, valid_symbols);
                if (c == '>') {
                    lexer->advance(lexer, false);
                    if (lexer->lookahead == '>') {
                        if (!body_nonempty) return orphan_as_text(lexer, valid_symbols);
                        lexer->advance(lexer, false);
                        lexer->result_symbol = (TSSymbol)EXT_TARGET_TOKEN;
                        return true;
                    }
                    return orphan_as_text(lexer, valid_symbols);
                }
                body_nonempty = true;
                lexer->advance(lexer, false);
            }
            return orphan_as_text(lexer, valid_symbols);
        }

        /* If we're here, lookahead is '<' (third '<' of radio link) */
        if (!want_link_radio) return orphan_as_text(lexer, valid_symbols);
        lexer->advance(lexer, false);  /* third '<' */
        int gt_count = 0;
        while (!lexer->eof(lexer)) {
            int32_t c = lexer->lookahead;
            if (c == '\n') return orphan_as_text(lexer, valid_symbols);
            if (c == '>') {
                gt_count++;
                lexer->advance(lexer, false);
                if (gt_count == 3) {
                    lexer->result_symbol = (TSSymbol)EXT_LINK_RADIO_TOKEN;
                    return true;
                }
            } else {
                gt_count = 0;
                lexer->advance(lexer, false);
            }
        }
        return orphan_as_text(lexer, valid_symbols);
    }

    /* Diary timestamp: `<%%(SEXP)>` — sexp form per Emacs `org-element`.
     * Captured as a single opaque token; sub-decomposition is deferred. */
    if (lexer->lookahead == '%' && valid_symbols[EXT_TS_DIARY_TOKEN]) {
        lexer->advance(lexer, false);
        if (lexer->lookahead != '%') return orphan_as_text(lexer, valid_symbols);
        lexer->advance(lexer, false);
        if (lexer->lookahead != '(') return orphan_as_text(lexer, valid_symbols);
        lexer->advance(lexer, false);
        int paren_depth = 1;
        while (!lexer->eof(lexer) && paren_depth > 0) {
            int32_t cc = lexer->lookahead;
            if (cc == '\n') return orphan_as_text(lexer, valid_symbols);
            if (cc == '(') paren_depth++;
            else if (cc == ')') paren_depth--;
            lexer->advance(lexer, false);
        }
        if (paren_depth != 0) return orphan_as_text(lexer, valid_symbols);
        if (lexer->lookahead != '>') return orphan_as_text(lexer, valid_symbols);
        lexer->advance(lexer, false);
        lexer->mark_end(lexer);
        lexer->result_symbol = (TSSymbol)EXT_TS_DIARY_TOKEN;
        return true;
    }

    /* Timestamp active: '<' + digit */
    if (is_digit(lexer->lookahead) && want_ts_active) {
        /* Already advanced past '<'. Mark token end = after '<'. */
        lexer->mark_end(lexer);
        /* Peek/verify YYYY-MM-DD pattern; bytes after mark_end will be re-lexed. */
        for (int i = 0; i < 4; i++) {
            if (!is_digit(lexer->lookahead)) return orphan_as_text(lexer, valid_symbols);
            lexer->advance(lexer, false);
        }
        if (lexer->lookahead != '-') return orphan_as_text(lexer, valid_symbols);
        lexer->advance(lexer, false);
        for (int i = 0; i < 2; i++) {
            if (!is_digit(lexer->lookahead)) return orphan_as_text(lexer, valid_symbols);
            lexer->advance(lexer, false);
        }
        if (lexer->lookahead != '-') return orphan_as_text(lexer, valid_symbols);
        lexer->advance(lexer, false);
        for (int i = 0; i < 2; i++) {
            if (!is_digit(lexer->lookahead)) return orphan_as_text(lexer, valid_symbols);
            lexer->advance(lexer, false);
        }
        int32_t after = lexer->lookahead;
        if (after != '>' && after != ' ') return orphan_as_text(lexer, valid_symbols);
        /* Pattern confirmed: token = just '<' (mark_end was called after '<'). */
        s->ts_substate = TS_EXPECT_DATE;
        s->ts_active   = 1;
        lexer->result_symbol = (TSSymbol)EXT_TS_OPEN_ACTIVE;
        return true;
    }

    /* Angle link: '<' + alpha + ':' + '//' */
    if (is_alpha(lexer->lookahead) && want_link_angle) {
        bool got_proto = false;
        while (!lexer->eof(lexer) && is_alpha(lexer->lookahead)) {
            lexer->advance(lexer, false);
            got_proto = true;
        }
        if (!got_proto || lexer->lookahead != ':') return orphan_as_text(lexer, valid_symbols);
        lexer->advance(lexer, false);
        if (lexer->lookahead != '/') return orphan_as_text(lexer, valid_symbols);
        lexer->advance(lexer, false);
        if (lexer->lookahead != '/') return orphan_as_text(lexer, valid_symbols);
        lexer->advance(lexer, false);
        while (!lexer->eof(lexer)) {
            int32_t c = lexer->lookahead;
            if (c == '\n') return orphan_as_text(lexer, valid_symbols);
            if (c == '>') {
                lexer->advance(lexer, false);
                lexer->result_symbol = (TSSymbol)EXT_LINK_ANGLE_TOKEN;
                return true;
            }
            lexer->advance(lexer, false);
        }
        return orphan_as_text(lexer, valid_symbols);
    }

    /* No `<` construct matched.  A lone trailing `<` at end of input would
     * be orphaned (the bracket was consumed) — emit it as literal text. */
    return orphan_as_text(lexer, valid_symbols);
}

/* Called when lookahead is '['. Advances past '[', then dispatches. */
static bool try_bracket_open(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    (void)s;
    if (lexer->lookahead != '[') return false;

    bool want_link_regular    = valid_symbols[EXT_LINK_REGULAR_TOKEN];
    bool want_ts_inactive     = valid_symbols[EXT_TS_OPEN_INACTIVE];
    bool want_citation        = valid_symbols[EXT_CITATION_TOKEN];
    bool want_footnote_ref    = valid_symbols[EXT_FOOTNOTE_REF_TOKEN];
    bool want_stats_cookie    = valid_symbols[EXT_STATISTICS_COOKIE_TOKEN];

    if (!want_link_regular && !want_ts_inactive && !want_citation && !want_footnote_ref && !want_stats_cookie) return false;

    lexer->advance(lexer, false);  /* consume first '[' */

    /* Regular link: '[[...]]'. We emit a ZERO-WIDTH validator token —
     * the JS rule consumes the literal `[[`, target text, optional
     * `][description]`, and `]]` so each component is a named node.
     * The validation here advances through the candidate to verify
     * `]]` exists before end-of-line; on failure tree-sitter restores
     * the lexer position. */
    if (lexer->lookahead == '[' && want_link_regular) {
        /* mark_end was at the very start of try_bracket_open's caller
         * scan(), but the unconditional `lexer->advance` above for the
         * first `[` advanced one char. We need mark_end to be at the
         * pre-`[` position so the OPEN token is zero-width and the JS
         * rule sees `[[` fresh. We can't go back, so instead: rely on
         * tree-sitter restoring the snapshot when we return false-then-
         * true via a state mechanism. Pragmatic alternative: encode
         * "we saw `[[`" in the result by emitting a 1-char-wide token
         * (the first `[`); JS rule consumes the second `[` and the
         * link content. This is simpler. */
        /* Actually cleanest: don't mark_end here. Just verify validity
         * by advancing through; on success, return true with mark_end
         * back at the pre-`[` position via... but we already advanced.
         *
         * Tree-sitter API: mark_end set THEN advance THEN return true
         * → token spans original_start..mark_end_pos, lexer continues
         * from mark_end_pos (not advance pos). So if we set mark_end
         * NOW (after advancing past `[`), then advance through link to
         * validate, then return true: token covers the first `[`,
         * lexer rewinds to after the first `[`. JS rule then sees `[`
         * and link content. We'd need JS to handle ONE `[` at start
         * (not `[[`) — possible but quirky.
         *
         * Cleanest: have the OPEN token cover `[[`. Advance past second
         * `[`, mark_end, then validate by advancing through. */
        lexer->advance(lexer, false);  /* second '[' */
        lexer->mark_end(lexer);  /* OPEN token covers `[[` */
        int rbracket_count = 0;
        while (!lexer->eof(lexer)) {
            int32_t c = lexer->lookahead;
            if (c == '\n') return orphan_as_text(lexer, valid_symbols);
            if (c == ']') {
                rbracket_count++;
                lexer->advance(lexer, false);
                if (rbracket_count == 2) {
                    /* Validation succeeded. mark_end is at end of `[[`,
                     * so the OPEN token covers `[[` and the lexer
                     * rewinds to after `[[`. JS rule consumes the rest. */
                    lexer->result_symbol = (TSSymbol)EXT_LINK_REGULAR_TOKEN;
                    return true;
                }
            } else {
                rbracket_count = 0;
                lexer->advance(lexer, false);
            }
        }
        return orphan_as_text(lexer, valid_symbols);
    }

    /* Statistics cookie with no leading digits: '[%]' or '[/digits]' */
    if (want_stats_cookie) {
        if (lexer->lookahead == '%') {
            lexer->advance(lexer, false);
            if (lexer->lookahead == ']') {
                lexer->advance(lexer, false);
                lexer->result_symbol = (TSSymbol)EXT_STATISTICS_COOKIE_TOKEN;
                return true;
            }
        } else if (lexer->lookahead == '/') {
            lexer->advance(lexer, false);
            while (!lexer->eof(lexer) && is_digit(lexer->lookahead))
                lexer->advance(lexer, false);
            if (lexer->lookahead == ']') {
                lexer->advance(lexer, false);
                lexer->result_symbol = (TSSymbol)EXT_STATISTICS_COOKIE_TOKEN;
                return true;
            }
        }
    }

    /* Statistics cookie OR timestamp inactive: '[' + digit */
    if (is_digit(lexer->lookahead) && (want_stats_cookie || want_ts_inactive)) {
        /* mark_end records position after '[', needed for timestamp (token = just '[') */
        lexer->mark_end(lexer);
        /* Consume all leading digits */
        int digit_count = 0;
        while (!lexer->eof(lexer) && is_digit(lexer->lookahead)) {
            lexer->advance(lexer, false);
            digit_count++;
        }
        int32_t after_digits = lexer->lookahead;
        if (want_stats_cookie) {
            if (after_digits == '%') {
                lexer->advance(lexer, false);
                if (lexer->lookahead == ']') {
                    lexer->advance(lexer, false);
                    lexer->mark_end(lexer);  /* update token end to after ']' */
                    lexer->result_symbol = (TSSymbol)EXT_STATISTICS_COOKIE_TOKEN;
                    return true;
                }
            } else if (after_digits == '/') {
                lexer->advance(lexer, false);
                while (!lexer->eof(lexer) && is_digit(lexer->lookahead))
                    lexer->advance(lexer, false);
                if (lexer->lookahead == ']') {
                    lexer->advance(lexer, false);
                    lexer->mark_end(lexer);  /* update token end to after ']' */
                    lexer->result_symbol = (TSSymbol)EXT_STATISTICS_COOKIE_TOKEN;
                    return true;
                }
            }
        }
        /* Timestamp inactive: YYYY-MM-DD
         * mark_end was already set to after '[', so token will be just '['. */
        if (want_ts_inactive && digit_count == 4 && after_digits == '-') {
            lexer->advance(lexer, false);  /* '-' after YYYY */
            for (int i = 0; i < 2; i++) {
                if (!is_digit(lexer->lookahead)) return orphan_as_text(lexer, valid_symbols);
                lexer->advance(lexer, false);
            }
            if (lexer->lookahead != '-') return orphan_as_text(lexer, valid_symbols);
            lexer->advance(lexer, false);
            for (int i = 0; i < 2; i++) {
                if (!is_digit(lexer->lookahead)) return orphan_as_text(lexer, valid_symbols);
                lexer->advance(lexer, false);
            }
            int32_t after = lexer->lookahead;
            if (after != ']' && after != ' ') return orphan_as_text(lexer, valid_symbols);
            s->ts_substate = TS_EXPECT_DATE;
            s->ts_active   = 0;
            lexer->result_symbol = (TSSymbol)EXT_TS_OPEN_INACTIVE;
            return true;
        }
        return orphan_as_text(lexer, valid_symbols);
    }

    /* Citation: emit `_citation_open` for "[cite" and switch the scanner
     * into citation sub-token mode (handled before this dispatcher on
     * subsequent calls). */
    if (lexer->lookahead == 'c' && valid_symbols[EXT_CITATION_OPEN]) {
        static const char kCite[] = "cite";
        for (int i = 0; i < 4; i++) {
            if (lexer->lookahead != (int32_t)kCite[i]) return orphan_as_text(lexer, valid_symbols);
            lexer->advance(lexer, false);
        }
        lexer->mark_end(lexer);  /* _citation_open covers `[cite` */
        /* Validate a closing `]` exists before end-of-line before
         * committing; otherwise `[cite…` is literal text, not a citation
         * (the advances here are re-lexed by the citation sub-tokenizer). */
        while (!lexer->eof(lexer) && lexer->lookahead != '\n') {
            if (lexer->lookahead == ']') {
                s->citation_state = 1;
                lexer->result_symbol = (TSSymbol)EXT_CITATION_OPEN;
                return true;
            }
            lexer->advance(lexer, false);
        }
        return orphan_as_text(lexer, valid_symbols);
    }
    /* Backwards-compat: still detect a complete `[cite…]` as a single
     * opaque token if EXT_CITATION_OPEN isn't valid (no decomposition
     * grammar arm).  This path should be unreachable once the grammar
     * is updated, but keep it for safety. */
    if (lexer->lookahead == 'c' && want_citation) {
        static const char kCite[] = "cite";
        for (int i = 0; i < 4; i++) {
            if (lexer->lookahead != (int32_t)kCite[i]) return orphan_as_text(lexer, valid_symbols);
            lexer->advance(lexer, false);
        }
        if (lexer->lookahead == '/') {
            while (!lexer->eof(lexer) && lexer->lookahead != ':' && lexer->lookahead != '\n')
                lexer->advance(lexer, false);
        }
        if (lexer->lookahead != ':') return orphan_as_text(lexer, valid_symbols);
        lexer->advance(lexer, false);
        while (!lexer->eof(lexer)) {
            int32_t c = lexer->lookahead;
            if (c == '\n') return orphan_as_text(lexer, valid_symbols);
            if (c == ']') {
                lexer->advance(lexer, false);
                lexer->result_symbol = (TSSymbol)EXT_CITATION_TOKEN;
                return true;
            }
            lexer->advance(lexer, false);
        }
        return orphan_as_text(lexer, valid_symbols);
    }

    /* Footnote ref: '[fn:' */
    if (lexer->lookahead == 'f' && want_footnote_ref) {
        static const char kFn[] = "fn:";
        for (int i = 0; i < 3; i++) {
            if (lexer->lookahead != (int32_t)kFn[i]) return orphan_as_text(lexer, valid_symbols);
            lexer->advance(lexer, false);
        }
        /* Cover only `[fn:` so the JS rule can consume the label and
         * optional `:body`. mark_end is set at the colon. */
        lexer->mark_end(lexer);
        /* consume until ']' to validate */
        while (!lexer->eof(lexer)) {
            int32_t c = lexer->lookahead;
            if (c == '\n') return orphan_as_text(lexer, valid_symbols);
            if (c == ']') {
                lexer->advance(lexer, false);
                lexer->result_symbol = (TSSymbol)EXT_FOOTNOTE_REF_TOKEN;
                return true;
            }
            lexer->advance(lexer, false);
        }
        return orphan_as_text(lexer, valid_symbols);
    }

    /* No `[` construct matched.  A lone trailing `[` at end of input would
     * be orphaned (the bracket was consumed) — emit it as literal text. */
    return orphan_as_text(lexer, valid_symbols);
}

static bool try_export_snippet(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    (void)s;
    if (!valid_symbols[EXT_EXPORT_SNIPPET_TOKEN]) return false;
    if (lexer->lookahead != '@') return false;
    lexer->advance(lexer, false);
    if (lexer->lookahead != '@') return false;
    lexer->advance(lexer, false);
    /* backend: 1*(ALPHA / '-') */
    if (!is_alpha(lexer->lookahead) && lexer->lookahead != '-') return false;
    while (!lexer->eof(lexer) && (is_alpha(lexer->lookahead) || lexer->lookahead == '-'))
        lexer->advance(lexer, false);
    if (lexer->lookahead != ':') return false;
    lexer->advance(lexer, false);
    /* value: *(any except @@) */
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (c == '\n') return false;
        if (c == '@') {
            lexer->advance(lexer, false);
            if (lexer->lookahead == '@') {
                lexer->advance(lexer, false);
                lexer->result_symbol = (TSSymbol)EXT_EXPORT_SNIPPET_TOKEN;
                return true;
            }
            continue;
        }
        lexer->advance(lexer, false);
    }
    return false;
}

static bool try_inline_src_block(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    (void)s;
    if (!valid_symbols[EXT_INLINE_SRC_BLOCK_TOKEN]) return false;
    if (lexer->lookahead != 's') return false;
    static const char kSrc[] = "src_";
    for (int i = 0; i < 4; i++) {
        if (lexer->lookahead != (int32_t)kSrc[i]) return false;
        lexer->advance(lexer, false);
    }
    /* Cover only `src_` so JS rules can consume language + args + body. */
    lexer->mark_end(lexer);
    /* consume language name: 1+ (ALPHA / DIGIT / '_' / '-') */
    if (!is_alpha(lexer->lookahead) && !is_digit(lexer->lookahead)) return false;
    while (!lexer->eof(lexer) &&
           (is_alpha(lexer->lookahead) || is_digit(lexer->lookahead) ||
            lexer->lookahead == '_' || lexer->lookahead == '-')) {
        lexer->advance(lexer, false);
    }
    /* optional args: '[' ... ']' */
    if (lexer->lookahead == '[') {
        lexer->advance(lexer, false);
        while (!lexer->eof(lexer) && lexer->lookahead != ']' && lexer->lookahead != '\n')
            lexer->advance(lexer, false);
        if (lexer->lookahead != ']') return false;
        lexer->advance(lexer, false);
    }
    /* body: '{' ... '}' */
    if (lexer->lookahead != '{') return false;
    lexer->advance(lexer, false);
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (c == '\n') return false;
        if (c == '\\') {
            lexer->advance(lexer, false);
            if (lexer->lookahead == '}') lexer->advance(lexer, false);
            continue;
        }
        if (c == '}') {
            lexer->advance(lexer, false);
            lexer->result_symbol = (TSSymbol)EXT_INLINE_SRC_BLOCK_TOKEN;
            return true;
        }
        lexer->advance(lexer, false);
    }
    return false;
}

/* Combined '\' dispatcher: entity, latex \(...\), latex \[...\], line_break \\ */
static bool try_backslash(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    (void)s;
    if (lexer->lookahead != '\\') return false;

    bool want_entity  = valid_symbols[EXT_ENTITY_TOKEN];
    bool want_latex   = valid_symbols[EXT_LATEX_FRAGMENT_TOKEN];
    bool want_lbreak  = valid_symbols[EXT_LINE_BREAK_TOKEN];

    if (!want_entity && !want_latex && !want_lbreak) return false;

    lexer->advance(lexer, false);  /* consume first '\' */

    /* Line break: '\\' then optional WS then EOL */
    if (lexer->lookahead == '\\' && want_lbreak) {
        lexer->advance(lexer, false);
        while (!lexer->eof(lexer) && (lexer->lookahead == ' ' || lexer->lookahead == '\t'))
            lexer->advance(lexer, false);
        if (lexer->lookahead == '\n' || lexer->eof(lexer)) {
            lexer->result_symbol = (TSSymbol)EXT_LINE_BREAK_TOKEN;
            return true;
        }
        return false;
    }

    /* LaTeX \(...\) */
    if (lexer->lookahead == '(' && want_latex) {
        lexer->advance(lexer, false);
        while (!lexer->eof(lexer)) {
            int32_t c = lexer->lookahead;
            if (c == '\n') return false;
            if (c == '\\') {
                lexer->advance(lexer, false);
                if (lexer->lookahead == ')') {
                    lexer->advance(lexer, false);
                    lexer->result_symbol = (TSSymbol)EXT_LATEX_FRAGMENT_TOKEN;
                    return true;
                }
                continue;
            }
            lexer->advance(lexer, false);
        }
        return false;
    }

    /* LaTeX \[...\] */
    if (lexer->lookahead == '[' && want_latex) {
        lexer->advance(lexer, false);
        while (!lexer->eof(lexer)) {
            int32_t c = lexer->lookahead;
            if (c == '\n') return false;
            if (c == '\\') {
                lexer->advance(lexer, false);
                if (lexer->lookahead == ']') {
                    lexer->advance(lexer, false);
                    lexer->result_symbol = (TSSymbol)EXT_LATEX_FRAGMENT_TOKEN;
                    return true;
                }
                continue;
            }
            lexer->advance(lexer, false);
        }
        return false;
    }

    /* Entity: '\' + 1*ALPHA + optional '{}' */
    if (is_alpha(lexer->lookahead) && want_entity) {
        while (!lexer->eof(lexer) && is_alpha(lexer->lookahead))
            lexer->advance(lexer, false);
        if (lexer->lookahead == '{') {
            lexer->advance(lexer, false);
            if (lexer->lookahead == '}') lexer->advance(lexer, false);
        }
        lexer->result_symbol = (TSSymbol)EXT_ENTITY_TOKEN;
        return true;
    }

    return false;
}

/* LaTeX dollar: $...$  or $$...$$ */
static bool try_latex_dollar(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    (void)s;
    if (!valid_symbols[EXT_LATEX_FRAGMENT_TOKEN]) return false;
    if (lexer->lookahead != '$') return false;
    lexer->advance(lexer, false);
    if (lexer->lookahead == '$') {
        /* $$...$$ display */
        lexer->advance(lexer, false);
        while (!lexer->eof(lexer)) {
            int32_t c = lexer->lookahead;
            if (c == '\n') return false;
            if (c == '$') {
                lexer->advance(lexer, false);
                if (lexer->lookahead == '$') {
                    lexer->advance(lexer, false);
                    lexer->result_symbol = (TSSymbol)EXT_LATEX_FRAGMENT_TOKEN;
                    return true;
                }
            } else {
                lexer->advance(lexer, false);
            }
        }
        return orphan_as_text(lexer, valid_symbols);
    }
    /* $x$ inline: consume until '$' (no newline) */
    bool consumed = false;
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (c == '\n') return false;
        if (c == '$') {
            if (!consumed) return orphan_as_text(lexer, valid_symbols);
            lexer->advance(lexer, false);
            lexer->result_symbol = (TSSymbol)EXT_LATEX_FRAGMENT_TOKEN;
            return true;
        }
        lexer->advance(lexer, false);
        consumed = true;
    }
    return orphan_as_text(lexer, valid_symbols);
}

/* Inline babel call: call_name[(header)](args)[results] */
static bool try_inline_babel_call(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    (void)s;
    if (!valid_symbols[EXT_INLINE_BABEL_CALL_TOKEN]) return false;
    /* 'call_' prefix */
    static const char kCall[] = "call_";
    for (int i = 0; i < 5; i++) {
        if (lexer->lookahead != (int32_t)kCall[i]) return false;
        lexer->advance(lexer, false);
    }
    /* Cover only `call_` so JS rules consume name + args + result. */
    lexer->mark_end(lexer);
    /* name: 1+(ALPHA/DIGIT/'_'/'-') */
    if (!is_alpha(lexer->lookahead) && !is_digit(lexer->lookahead)) return false;
    while (!lexer->eof(lexer) &&
           (is_alpha(lexer->lookahead) || is_digit(lexer->lookahead) ||
            lexer->lookahead == '_' || lexer->lookahead == '-'))
        lexer->advance(lexer, false);
    /* optional [header] */
    if (lexer->lookahead == '[') {
        lexer->advance(lexer, false);
        while (!lexer->eof(lexer) && lexer->lookahead != ']' && lexer->lookahead != '\n')
            lexer->advance(lexer, false);
        if (lexer->lookahead != ']') return false;
        lexer->advance(lexer, false);
    }
    /* required (args) */
    if (lexer->lookahead != '(') return false;
    lexer->advance(lexer, false);
    while (!lexer->eof(lexer) && lexer->lookahead != ')' && lexer->lookahead != '\n')
        lexer->advance(lexer, false);
    if (lexer->lookahead != ')') return false;
    lexer->advance(lexer, false);
    /* optional [results] */
    if (lexer->lookahead == '[') {
        lexer->advance(lexer, false);
        while (!lexer->eof(lexer) && lexer->lookahead != ']' && lexer->lookahead != '\n')
            lexer->advance(lexer, false);
        if (lexer->lookahead != ']') return false;
        lexer->advance(lexer, false);
    }
    lexer->result_symbol = (TSSymbol)EXT_INLINE_BABEL_CALL_TOKEN;
    return true;
}


/* Non-braced sub/superscript body, per Emacs `org-match-substring-regexp`:
 * `[-+]?[[:alnum:].,\]*[[:alnum:]]` — an optional leading sign, then a run
 * of alphanumerics / `.` / `,` / `\`, and the body must END in an
 * alphanumeric.  mark_end trails the last alphanumeric so trailing
 * punctuation (`x_2.`) is excluded.  Returns true iff a body was matched
 * (the lexer is positioned at the script-body start, after `_`/`^`). */
static bool scan_script_body(TSLexer *lexer) {
    if (lexer->lookahead == '+' || lexer->lookahead == '-')
        lexer->advance(lexer, false);
    if (!is_alpha(lexer->lookahead) && !is_digit(lexer->lookahead)) return false;
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (is_alpha(c) || is_digit(c)) {
            lexer->advance(lexer, false);
            lexer->mark_end(lexer);
        } else if (c == '.' || c == ',' || c == '\\') {
            lexer->advance(lexer, false);
        } else {
            break;
        }
    }
    return true;
}

static bool try_subscript(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    (void)s;
    if (!valid_symbols[EXT_SUBSCRIPT_TOKEN]) return false;
    if (lexer->lookahead != '_') return false;
    lexer->advance(lexer, false);
    if (lexer->lookahead == '{') {
        lexer->advance(lexer, false);
        while (!lexer->eof(lexer) && lexer->lookahead != '}' && lexer->lookahead != '\n')
            lexer->advance(lexer, false);
        if (lexer->lookahead != '}') return orphan_as_text(lexer, valid_symbols);
        lexer->advance(lexer, false);
        lexer->result_symbol = (TSSymbol)EXT_SUBSCRIPT_TOKEN;
        return true;
    }
    if (scan_script_body(lexer)) {
        lexer->result_symbol = (TSSymbol)EXT_SUBSCRIPT_TOKEN;
        return true;
    }
    return orphan_as_text(lexer, valid_symbols);
}

static bool try_superscript(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    (void)s;
    if (!valid_symbols[EXT_SUPERSCRIPT_TOKEN]) return false;
    if (lexer->lookahead != '^') return false;
    lexer->advance(lexer, false);
    if (lexer->lookahead == '{') {
        lexer->advance(lexer, false);
        while (!lexer->eof(lexer) && lexer->lookahead != '}' && lexer->lookahead != '\n')
            lexer->advance(lexer, false);
        if (lexer->lookahead != '}') return orphan_as_text(lexer, valid_symbols);
        lexer->advance(lexer, false);
        lexer->result_symbol = (TSSymbol)EXT_SUPERSCRIPT_TOKEN;
        return true;
    }
    if (scan_script_body(lexer)) {
        lexer->result_symbol = (TSSymbol)EXT_SUPERSCRIPT_TOKEN;
        return true;
    }
    return orphan_as_text(lexer, valid_symbols);
}

static bool try_macro(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    (void)s;
    if (!valid_symbols[EXT_MACRO_TOKEN]) return false;
    if (lexer->lookahead != '{') return false;
    lexer->advance(lexer, false);
    if (lexer->lookahead != '{') return orphan_as_text(lexer, valid_symbols);
    lexer->advance(lexer, false);
    if (lexer->lookahead != '{') return orphan_as_text(lexer, valid_symbols);
    lexer->advance(lexer, false);
    /* Cover only `{{{` so JS rules can decompose name + args + `}}}`. */
    lexer->mark_end(lexer);
    int brace_count = 0;
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (c == '\n') return false;
        if (c == '}') {
            brace_count++;
            lexer->advance(lexer, false);
            if (brace_count == 3) {
                lexer->result_symbol = (TSSymbol)EXT_MACRO_TOKEN;
                return true;
            }
        } else {
            brace_count = 0;
            lexer->advance(lexer, false);
        }
    }
    return orphan_as_text(lexer, valid_symbols);
}

/* --- Timestamp field handlers ------------------------------------------- */

static bool advance_digits(TSLexer *lexer, int n) {
    for (int i = 0; i < n; i++) {
        if (!is_digit(lexer->lookahead)) return false;
        lexer->advance(lexer, false);
    }
    return true;
}

static bool try_ts_date(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (s->ts_substate != TS_EXPECT_DATE) return false;
    if (!valid_symbols[EXT_TS_DATE_TOKEN]) return false;

    if (!advance_digits(lexer, 4)) return false;
    if (lexer->lookahead != '-') return false;
    lexer->advance(lexer, false);
    if (!advance_digits(lexer, 2)) return false;
    if (lexer->lookahead != '-') return false;
    lexer->advance(lexer, false);
    if (!advance_digits(lexer, 2)) return false;

    s->ts_substate = TS_EXPECT_FIELDS;
    lexer->result_symbol = (TSSymbol)EXT_TS_DATE_TOKEN;
    return true;
}

static bool try_ts_close(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (s->ts_substate != TS_EXPECT_FIELDS) return false;
    int32_t c = lexer->lookahead;
    bool active   = (c == '>');
    bool inactive = (c == ']');
    if (!active && !inactive) return false;
    if (active   && !valid_symbols[EXT_TS_CLOSE_ACTIVE])   return false;
    if (inactive && !valid_symbols[EXT_TS_CLOSE_INACTIVE]) return false;

    lexer->advance(lexer, false);
    s->ts_substate = TS_OUTSIDE;
    s->ts_active   = 0;
    lexer->result_symbol = (TSSymbol)(active ? EXT_TS_CLOSE_ACTIVE : EXT_TS_CLOSE_INACTIVE);
    return true;
}

/* In TS_EXPECT_FIELDS, the scanner is called when lookahead is ' ' (before a field)
 * or '>' / ']' (before close). We handle space-skipping here: advance the space with
 * mark_end (so the space is excluded from the token), then dispatch to the field.
 *
 * The key invariant: this function is ONLY called in TS_EXPECT_FIELDS, and it always
 * either returns true (emitting one field or close token) or returns false (malformed
 * input). It never returns false having consumed only the space.
 */
static bool try_ts_fields(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (s->ts_substate != TS_EXPECT_FIELDS) return false;

    /* Close bracket: no space before it */
    if (lexer->lookahead == '>' || lexer->lookahead == ']') {
        return try_ts_close(s, lexer, valid_symbols);
    }

    /* Optional space separator: skip it so the token starts after the space */
    if (lexer->lookahead == ' ') {
        lexer->advance(lexer, true);   /* skip=true: space excluded from token start */
    }

    /* Now dispatch on the first char of the field */
    int32_t c = lexer->lookahead;

    /* Close after space (unusual but handle it) */
    if (c == '>' || c == ']') {
        /* We already consumed the space and called mark_end; the close token
         * should NOT include the space. Reset: the space was a separator.
         * Emit the close token. */
        return try_ts_close(s, lexer, valid_symbols);
    }

    /* Dayname: alpha chars */
    if (is_alpha(c) && valid_symbols[EXT_TS_DAYNAME_TOKEN]) {
        int count = 0;
        while (is_alpha(lexer->lookahead) && count < 5) {
            lexer->advance(lexer, false);
            count++;
        }
        if (count >= 3) {
            lexer->result_symbol = (TSSymbol)EXT_TS_DAYNAME_TOKEN;
            return true;
        }
        return false;
    }

    /* Time or time range: digit digit ':' digit digit */
    if (is_digit(c) && (valid_symbols[EXT_TS_TIME_TOKEN] || valid_symbols[EXT_TS_TIME_RANGE_TOKEN])) {
        if (!advance_digits(lexer, 2)) return false;
        if (lexer->lookahead != ':') return false;
        lexer->advance(lexer, false);
        if (!advance_digits(lexer, 2)) return false;
        /* Check for time range: '-' followed by HH:MM */
        if (lexer->lookahead == '-' && valid_symbols[EXT_TS_TIME_RANGE_TOKEN]) {
            lexer->advance(lexer, false);
            if (!advance_digits(lexer, 2)) return false;
            if (lexer->lookahead != ':') return false;
            lexer->advance(lexer, false);
            if (!advance_digits(lexer, 2)) return false;
            lexer->result_symbol = (TSSymbol)EXT_TS_TIME_RANGE_TOKEN;
            return true;
        }
        if (!valid_symbols[EXT_TS_TIME_TOKEN]) return false;
        lexer->result_symbol = (TSSymbol)EXT_TS_TIME_TOKEN;
        return true;
    }

    /* Repeater: (.+|++|+) digit+ unit
     * Just the basic period; the optional `/Nu` alarm half (org-habit
     * `.+P/Q` syntax) and the optional `[filter]` skip-filter are
     * separate tokens so they highlight independently. */
    if ((c == '+' || c == '.') && valid_symbols[EXT_TS_REPEATER_TOKEN]) {
        if (c == '.') {
            lexer->advance(lexer, false);
            if (lexer->lookahead != '+') return false;
            lexer->advance(lexer, false);
        } else {
            lexer->advance(lexer, false);  /* consume '+' */
            if (lexer->lookahead == '+') lexer->advance(lexer, false);
        }
        if (!is_digit(lexer->lookahead)) return false;
        while (is_digit(lexer->lookahead)) lexer->advance(lexer, false);
        int32_t u = lexer->lookahead;
        if (u != 'h' && u != 'd' && u != 'w' && u != 'm' && u != 'y') return false;
        lexer->advance(lexer, false);
        lexer->result_symbol = (TSSymbol)EXT_TS_REPEATER_TOKEN;
        return true;
    }

    /* Repeater alarm: `/Nu` (where u ∈ h/d/w/m/y). Per Emacs `org-habit`,
     * this lives between the repeater and the closing bracket. */
    if (c == '/' && valid_symbols[EXT_TS_REPEATER_ALARM_TOKEN]) {
        lexer->advance(lexer, false);
        if (!is_digit(lexer->lookahead)) return false;
        while (is_digit(lexer->lookahead)) lexer->advance(lexer, false);
        int32_t u = lexer->lookahead;
        if (u != 'h' && u != 'd' && u != 'w' && u != 'm' && u != 'y') return false;
        lexer->advance(lexer, false);
        lexer->result_symbol = (TSSymbol)EXT_TS_REPEATER_ALARM_TOKEN;
        return true;
    }

    /* Repeater filter: `[...]` immediately after the repeater (or alarm).
     * Captures everything up to the closing `]`.  Highlighted as a single
     * scope; the inner tokens can be further captured by an injection or
     * a directive in highlights.scm if a richer view is needed. */
    if (c == '[' && valid_symbols[EXT_TS_REPEATER_FILTER_TOKEN]) {
        lexer->advance(lexer, false);
        while (lexer->lookahead != ']' && lexer->lookahead != '>'
               && lexer->lookahead != '\n' && !lexer->eof(lexer)) {
            lexer->advance(lexer, false);
        }
        if (lexer->lookahead != ']') return false;
        lexer->advance(lexer, false);
        lexer->result_symbol = (TSSymbol)EXT_TS_REPEATER_FILTER_TOKEN;
        return true;
    }

    /* Warning: (--|-)  digit+ unit */
    if (c == '-' && valid_symbols[EXT_TS_WARNING_TOKEN]) {
        lexer->advance(lexer, false);
        if (lexer->lookahead == '-') lexer->advance(lexer, false);
        if (!is_digit(lexer->lookahead)) return false;
        while (is_digit(lexer->lookahead)) lexer->advance(lexer, false);
        int32_t u = lexer->lookahead;
        if (u != 'h' && u != 'd' && u != 'w' && u != 'm' && u != 'y') return false;
        lexer->advance(lexer, false);
        lexer->result_symbol = (TSSymbol)EXT_TS_WARNING_TOKEN;
        return true;
    }

    return false;
}

bool tree_sitter_org_inline_external_scanner_scan(void *payload, TSLexer *lexer,
                                                    const bool *valid_symbols) {
    InlineState *s = (InlineState *)payload;

    if (lexer->eof(lexer)) return false;

    /* Reset prev_char at the BOL of each range (column 0).  The
     * inline parser is injected per-paragraph / per-headline; each
     * injection starts at column 0, where the next emphasis open
     * has BOL semantics regardless of whatever prev_char the
     * previous injection happened to leave behind.  Without this
     * reset, the FIRST emphasis attempt of each new injection
     * inherits the LAST char of the previous one. */
    if (lexer->get_column(lexer) == 0) s->prev_char = 0;

    /* --- Inside-timestamp sub-state machine -------------------------------- */
    if (s->ts_substate == TS_EXPECT_DATE) {
        return try_ts_date(s, lexer, valid_symbols);
    }

    if (s->ts_substate == TS_EXPECT_FIELDS) {
        return try_ts_fields(s, lexer, valid_symbols);
    }

    /* --- Inside-citation sub-token dispatch -------------------------------- */
    if (s->citation_state == 1) {
        /* Just opened: expect `/style` or `:` */
        if (lexer->lookahead == '/' && valid_symbols[EXT_CITATION_STYLE]) {
            lexer->advance(lexer, false);
            while (!lexer->eof(lexer)
                   && (is_alpha(lexer->lookahead) || lexer->lookahead == '/'
                       || lexer->lookahead == '_' || lexer->lookahead == '-')) {
                lexer->advance(lexer, false);
            }
            lexer->mark_end(lexer);
            lexer->result_symbol = (TSSymbol)EXT_CITATION_STYLE;
            return true;
        }
        if (lexer->lookahead == ':' && valid_symbols[EXT_CITATION_COLON]) {
            lexer->advance(lexer, false);
            /* Eat optional trailing whitespace into the colon token. */
            while (lexer->lookahead == ' ' || lexer->lookahead == '\t') {
                lexer->advance(lexer, false);
            }
            lexer->mark_end(lexer);
            s->citation_state = 2;
            lexer->result_symbol = (TSSymbol)EXT_CITATION_COLON;
            return true;
        }
        /* Malformed citation — fall through to plain scanning, reset state. */
        s->citation_state = 0;
    }
    if (s->citation_state == 2) {
        if (lexer->lookahead == ']' && valid_symbols[EXT_CITATION_CLOSE]) {
            lexer->advance(lexer, false);
            lexer->mark_end(lexer);
            s->citation_state = 0;
            lexer->result_symbol = (TSSymbol)EXT_CITATION_CLOSE;
            return true;
        }
        if (lexer->lookahead == ';' && valid_symbols[EXT_CITATION_SEPARATOR]) {
            lexer->advance(lexer, false);
            while (lexer->lookahead == ' ' || lexer->lookahead == '\t') {
                lexer->advance(lexer, false);
            }
            lexer->mark_end(lexer);
            lexer->result_symbol = (TSSymbol)EXT_CITATION_SEPARATOR;
            return true;
        }
        if (lexer->lookahead == '@' && valid_symbols[EXT_CITATION_KEY]) {
            lexer->advance(lexer, false);  /* `@` */
            while (!lexer->eof(lexer)
                   && (is_alpha(lexer->lookahead) || is_digit(lexer->lookahead)
                       || lexer->lookahead == '_' || lexer->lookahead == '-'
                       || lexer->lookahead == ':')) {
                lexer->advance(lexer, false);
            }
            lexer->mark_end(lexer);
            lexer->result_symbol = (TSSymbol)EXT_CITATION_KEY;
            return true;
        }
        /* Free-text prefix or suffix: anything until ] / ; / @ / newline. */
        if (valid_symbols[EXT_CITATION_TEXT]) {
            bool any = false;
            while (!lexer->eof(lexer)) {
                int32_t cc = lexer->lookahead;
                if (cc == '\n' || cc == ']' || cc == ';' || cc == '@') break;
                lexer->advance(lexer, false);
                any = true;
            }
            if (!any) return false;
            lexer->mark_end(lexer);
            lexer->result_symbol = (TSSymbol)EXT_CITATION_TEXT;
            return true;
        }
        return false;
    }

    /* --- Normal inline scanning ------------------------------------------- */
    int32_t c = lexer->lookahead;

    if (s->span_depth > 0) {
        uint8_t top = s->span_stack[s->span_depth - 1];
        bool match = false;
        int close_sym = -1;
        if      (top == '*' && c == '*' && valid_symbols[EXT_BOLD_CLOSE])      { match = true; close_sym = EXT_BOLD_CLOSE; }
        else if (top == '/' && c == '/' && valid_symbols[EXT_ITALIC_CLOSE])    { match = true; close_sym = EXT_ITALIC_CLOSE; }
        else if (top == '_' && c == '_' && valid_symbols[EXT_UNDERLINE_CLOSE]) { match = true; close_sym = EXT_UNDERLINE_CLOSE; }
        else if (top == '+' && c == '+' && valid_symbols[EXT_STRIKE_CLOSE])    { match = true; close_sym = EXT_STRIKE_CLOSE; }
        if (match) {
            lexer->advance(lexer, false);
            span_pop(s);
            lexer->result_symbol = (TSSymbol)close_sym;
            return true;
        }
    }

    if (lexer->lookahead == '=' && try_verbatim(s, lexer, valid_symbols)) return true;
    if (lexer->lookahead == '~' && try_code(s, lexer, valid_symbols))     return true;

    /* Combined handlers for '<' and '[' that never fail after consuming the bracket */
    if (lexer->lookahead == '<') {
        if (try_angle_or_ts_active(s, lexer, valid_symbols)) return true;
    }
    if (lexer->lookahead == '[') {
        if (try_bracket_open(s, lexer, valid_symbols)) return true;
    }

    if (lexer->lookahead == '{') {
        if (try_macro(s, lexer, valid_symbols)) return true;
    }

    if (lexer->lookahead == '@' && try_export_snippet(s, lexer, valid_symbols)) return true;

    if (lexer->lookahead == '\\' && try_backslash(s, lexer, valid_symbols)) return true;

    if (lexer->lookahead == '$' && try_latex_dollar(s, lexer, valid_symbols)) return true;

    /* Timestamp range separator: `--<` or `--[`.  Only valid in the GLR
     * arm that produces a range node; valid_symbols guards us. */
    if (lexer->lookahead == '-' && valid_symbols[EXT_TS_RANGE_SEPARATOR]) {
        lexer->advance(lexer, false);
        if (lexer->lookahead != '-') return false;
        lexer->advance(lexer, false);
        if (lexer->lookahead != '<' && lexer->lookahead != '[') return false;
        lexer->mark_end(lexer);
        lexer->result_symbol = (TSSymbol)EXT_TS_RANGE_SEPARATOR;
        return true;
    }

    if (lexer->lookahead == '^' && try_superscript(s, lexer, valid_symbols)) return true;

    if (s->span_depth == 0 && lexer->lookahead == 's' && try_inline_src_block(s, lexer, valid_symbols)) return true;

    if (s->span_depth == 0 && lexer->lookahead == 'c' && try_inline_babel_call(s, lexer, valid_symbols)) return true;

    if (s->span_depth == 0 &&
        (lexer->lookahead >= 'a' && lexer->lookahead <= 'z') &&
        try_link_plain(s, lexer, valid_symbols)) return true;

    int open_sym = -1;
    uint8_t marker = 0;
    /* Emphasis pre-char rule (Emacs `org-emphasis-regexp-components`).
     * The opening `*`/`/`/`_`/`+` only opens emphasis when it sits
     * after BOL (prev_char == 0), whitespace, or one of `('"{[`,
     * OR inside an existing emphasis span (nested emphasis allowed).
     * Without this, paths like `archive/2024-completed.org_archive::`
     * open spurious italic spans on the embedded `/`.
     *
     * Note: `prev_char` collapses to the leading byte of any multi-
     * byte input character.  All relevant pre-chars (whitespace +
     * ASCII punctuation) are single-byte, so the bytewise check below
     * is sufficient and intentionally does not whitelist UTF-8 leading
     * bytes (those would mean the previous char was a CJK letter or
     * similar, which Emacs treats as a non-pre-emph context). */
    bool emph_pre_ok =
        s->span_depth > 0
        || s->prev_char == 0
        || s->prev_char == ' '  || s->prev_char == '\t' || s->prev_char == '\n'
        || s->prev_char == '('  || s->prev_char == '['  || s->prev_char == '{'
        || s->prev_char == '\'' || s->prev_char == '"';
    if (c == '*' && valid_symbols[EXT_BOLD_OPEN]      && emph_pre_ok) { open_sym = EXT_BOLD_OPEN;      marker = '*'; }
    else if (c == '/' && valid_symbols[EXT_ITALIC_OPEN]    && emph_pre_ok) { open_sym = EXT_ITALIC_OPEN;    marker = '/'; }
    else if (c == '_' && valid_symbols[EXT_UNDERLINE_OPEN] && emph_pre_ok) {
        /* `_` could be: underline open (`_text_`), braced subscript
         * (`_{…}`), or no-brace subscript (`_X` where X is alpha/digit).
         * Subscript still works after non-pre-emph chars (`H_2O`); we
         * fall through to `try_subscript` further down for that case
         * when emph_pre_ok is false. */
        if (valid_symbols[EXT_SUBSCRIPT_TOKEN]) {
            lexer->advance(lexer, false);  /* past `_` */
            lexer->mark_end(lexer);        /* fallback: token = just `_` */
            if (lexer->lookahead == '{') {
                /* Match `_{…}` as subscript */
                lexer->advance(lexer, false);
                while (!lexer->eof(lexer) && lexer->lookahead != '}' && lexer->lookahead != '\n')
                    lexer->advance(lexer, false);
                if (lexer->lookahead == '}') {
                    lexer->advance(lexer, false);
                    lexer->mark_end(lexer);
                    lexer->result_symbol = (TSSymbol)EXT_SUBSCRIPT_TOKEN;
                    return true;
                }
                /* Malformed `_{…` — fall back to underline open of `_`. */
                span_push(s, '_');
                lexer->result_symbol = (TSSymbol)EXT_UNDERLINE_OPEN;
                return true;
            }
            if (lexer->lookahead == '+' || lexer->lookahead == '-') {
                /* A leading sign means subscript: underline bodies never
                 * begin with `+`/`-`, so there is no `_text_` ambiguity. */
                if (scan_script_body(lexer)) {
                    lexer->result_symbol = (TSSymbol)EXT_SUBSCRIPT_TOKEN;
                    return true;
                }
                /* `_+`/`_-` with no body — fall through to the post-char
                 * rule below (underline open or reject). */
            }
            else if (is_alpha(lexer->lookahead) || is_digit(lexer->lookahead)) {
                /* Could be no-brace subscript `_X` OR underline `_text_`.
                 * Walk through the alpha/digit run; if a closing `_`
                 * follows it, treat the leading `_` as underline open
                 * instead.  Otherwise commit subscript. */
                while (!lexer->eof(lexer)
                       && (is_alpha(lexer->lookahead) || is_digit(lexer->lookahead))) {
                    lexer->advance(lexer, false);
                }
                if (lexer->lookahead == '_') {
                    /* `_text_` shape — underline open; mark_end stays at 1. */
                    span_push(s, '_');
                    lexer->result_symbol = (TSSymbol)EXT_UNDERLINE_OPEN;
                    return true;
                }
                /* No closing `_` — commit subscript across the alpha/digit run. */
                lexer->mark_end(lexer);
                lexer->result_symbol = (TSSymbol)EXT_SUBSCRIPT_TOKEN;
                return true;
            }
            /* `_` followed by something else (not `{`, not alpha,
             * not digit, not closing `_`).  Apply the same post-char
             * rule used by the open_sym shared dispatch below: reject
             * underline open when the next char is whitespace / EOF
             * / newline (`org-emphasis-regexp-components`).  Without
             * this, `_ word_` would erroneously open underline.  The
             * other early-return paths above are reachable only when
             * lookahead is `{`, alpha, or digit, so they implicitly
             * pass the post-char check; only this final fall-through
             * needs the explicit guard. */
            int32_t after = lexer->lookahead;
            if (after == ' ' || after == '\t' || after == '\n' || after == '\r'
                || after == 0 || lexer->eof(lexer)) {
                s->prev_char = '_';
                goto fallthrough_emph_open;
            }
            span_push(s, '_');
            lexer->result_symbol = (TSSymbol)EXT_UNDERLINE_OPEN;
            return true;
        } else {
            open_sym = EXT_UNDERLINE_OPEN; marker = '_';
        }
    }
    else if (c == '+' && valid_symbols[EXT_STRIKE_OPEN]    && emph_pre_ok) { open_sym = EXT_STRIKE_OPEN;    marker = '+'; }
    if (open_sym >= 0) {
        /* Post-char rule (Emacs `org-emphasis-regexp-components`):
         * the opening marker must NOT be immediately followed by
         * whitespace (or EOF / newline).  `* foo*` is not bold;
         * `+ foo +` is not strike.  This catches math expressions
         * like `\alpha + \beta = \gamma` where `+` sits between
         * spaces — pre-char rule lets it through, post-char rule
         * rejects.  Advance past the marker, peek, and rewind via
         * mark_end if invalid. */
        lexer->advance(lexer, false);
        int32_t after = lexer->lookahead;
        if (after == ' ' || after == '\t' || after == '\n' || after == '\r'
            || after == 0 || lexer->eof(lexer)) {
            /* Reject: fall through to plain_text emission so the
             * marker char becomes literal text.  Note: we already
             * advanced past it, so the plain_text loop below sees
             * the char AFTER the marker.  Update prev_char to the
             * marker so the NEXT scanner call's pre-char check
             * still works. */
            s->prev_char = (uint8_t)marker;
            /* mark_end is at original position; fall through. */
            goto fallthrough_emph_open;
        }
        span_push(s, marker);
        lexer->result_symbol = (TSSymbol)open_sym;
        return true;
    }
    fallthrough_emph_open:;

    /* Subscript: placed AFTER span openers so it doesn't interfere with underline */
    if (lexer->lookahead == '_' && try_subscript(s, lexer, valid_symbols)) return true;

    if (!valid_symbols[EXT_PLAIN_TEXT_TOKEN]) return false;
    bool consumed = false;
    while (!lexer->eof(lexer)) {
        int32_t cur = lexer->lookahead;
        /* Yield before a `proto://` / `src_` / `call_` at a word boundary
         * so the next scan dispatches the construct.  Plain links are
         * only dispatched at span_depth==0; inside a span we let the run
         * stay as plain text (consistent with try_link_plain's gate). */
        if (consumed && cur >= 'a' && cur <= 'z' && word_boundary_pre(s->prev_char)) {
            lexer->mark_end(lexer);
            if (scan_boundary_alpha_run(s, lexer, valid_symbols,
                                        s->span_depth == 0) == PT_RUN_YIELD) {
                lexer->result_symbol = (TSSymbol)EXT_PLAIN_TEXT_TOKEN;
                return true;
            }
            continue;
        }
        if (cur == '[' && (valid_symbols[EXT_LINK_REGULAR_TOKEN] || valid_symbols[EXT_TS_OPEN_INACTIVE] || valid_symbols[EXT_CITATION_TOKEN] || valid_symbols[EXT_FOOTNOTE_REF_TOKEN] || valid_symbols[EXT_STATISTICS_COOKIE_TOKEN]) && consumed) break;
        if (cur == '{' && valid_symbols[EXT_MACRO_TOKEN] && consumed) break;
        if (cur == '@' && valid_symbols[EXT_EXPORT_SNIPPET_TOKEN] && consumed) break;
        if (cur == '\\' && (valid_symbols[EXT_LINE_BREAK_TOKEN] || valid_symbols[EXT_ENTITY_TOKEN] || valid_symbols[EXT_LATEX_FRAGMENT_TOKEN]) && consumed) break;
        if (cur == '$' && valid_symbols[EXT_LATEX_FRAGMENT_TOKEN] && consumed) break;
        if (cur == '^' && valid_symbols[EXT_SUPERSCRIPT_TOKEN] && consumed) break;
        if (cur == '_' && valid_symbols[EXT_SUBSCRIPT_TOKEN] && consumed) break;
        if (cur == '=' && valid_symbols[EXT_VERBATIM_TOKEN] && consumed) break;
        if (cur == '~' && valid_symbols[EXT_CODE_TOKEN] && consumed) break;
        if (cur == 's' && valid_symbols[EXT_INLINE_SRC_BLOCK_TOKEN] && consumed) {
            lexer->mark_end(lexer);
            lexer->advance(lexer, false);
            bool is_src = false;
            if (lexer->lookahead == 'r') {
                lexer->advance(lexer, false);
                if (lexer->lookahead == 'c') {
                    lexer->advance(lexer, false);
                    if (lexer->lookahead == '_') is_src = true;
                }
            }
            if (is_src) {
                lexer->result_symbol = (TSSymbol)EXT_PLAIN_TEXT_TOKEN;
                return true;
            }
            consumed = true;
            continue;
        }
        if (cur == 'c' && valid_symbols[EXT_INLINE_BABEL_CALL_TOKEN] && consumed) {
            lexer->mark_end(lexer);
            lexer->advance(lexer, false);
            bool is_call = false;
            static const char kCall2[] = "all_";
            bool match = true;
            for (int i = 0; i < 4 && match; i++) {
                if (lexer->lookahead != (int32_t)kCall2[i]) match = false;
                else lexer->advance(lexer, false);
            }
            is_call = match;
            if (is_call) {
                lexer->result_symbol = (TSSymbol)EXT_PLAIN_TEXT_TOKEN;
                return true;
            }
            consumed = true;
            continue;
        }
        if (cur == '<' && (valid_symbols[EXT_LINK_ANGLE_TOKEN] || valid_symbols[EXT_LINK_RADIO_TOKEN] ||
                           valid_symbols[EXT_TS_OPEN_ACTIVE]) && consumed) break;
        if (is_inline_opener(cur)) {
            if (consumed) break;
            if (s->span_depth > 0) {
                uint8_t top = s->span_stack[s->span_depth - 1];
                if (top == (uint8_t)cur) break;
            }
            s->prev_char = (uint8_t)(cur & 0xFF);
            lexer->advance(lexer, false);
            consumed = true;
            continue;
        }
        s->prev_char = (uint8_t)(cur & 0xFF);
        lexer->advance(lexer, false);
        consumed = true;
    }
    if (!consumed) return false;
    lexer->mark_end(lexer);
    lexer->result_symbol = (TSSymbol)EXT_PLAIN_TEXT_TOKEN;
    return true;
}
