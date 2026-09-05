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
    EXT_BABEL_END_OPEN,
    EXT_COUNT,
};

#define SPAN_STACK_MAX 16

/* ts_substate values */
#define TS_OUTSIDE        0
#define TS_EXPECT_DATE    1
#define TS_EXPECT_FIELDS  2

/* eol_no_close bits.  Each marks a delimiter that a probe has already
 * proven absent between the probe's own start and the end of the line;
 * see the field's comment in InlineState. */
#define EOL_NO_LINK_CLOSE      0x0001  /* `]`  ending a `[[...]]` part     */
#define EOL_NO_MATH_PAREN      0x0002  /* `\)` closing `\(...\)`           */
#define EOL_NO_MATH_BRACKET    0x0004  /* `\]` closing `\[...\]`           */
#define EOL_NO_SCRIPT_BRACE    0x0008  /* `}`  closing `_{...}` / `^{...}` */
#define EOL_NO_SRC_BRACE       0x0010  /* `{`  opening a src_LANG body     */
#define EOL_NO_CALL_PAREN      0x0020  /* `(`  opening call_NAME args      */
#define EOL_NO_VERBATIM_CLOSE  0x0040  /* `=`  closing a verbatim span     */
#define EOL_NO_CODE_CLOSE      0x0080  /* `~`  closing a code span         */
#define EOL_NO_BOLD_CLOSE      0x0100  /* `*`  closing a bold span         */
#define EOL_NO_ITALIC_CLOSE    0x0200  /* `/`  closing an italic span      */
#define EOL_NO_UNDERLINE_CLOSE 0x0400  /* `_`  closing an underline span   */
#define EOL_NO_STRIKE_CLOSE    0x0800  /* `+`  closing a strike span       */
/* scan_underscore_ahead's close rule rejects one more pre-char (`\r`)
 * than span_close_ahead's, so its answer gets its own bit rather than
 * sharing EOL_NO_UNDERLINE_CLOSE. */
#define EOL_NO_USCORE_CLOSE    0x1000  /* `_` close, underscore-ahead rule */

/* Characters of row re-walking one line may spend on `lexer->get_column`
 * before the scanner stops asking; see the call site for why the call
 * has to happen at all.
 *
 * The trade this number sets, both halves measured:
 *
 *  - Up.  Asking marks the token column-dependent, so tree-sitter will
 *    not reuse it after an edit shifts its column.  Past the budget that
 *    protection stops, and an edit landing there can leave an
 *    incremental reparse of the line different from a fresh parse of it.
 *    The budget is spent as a sum of columns, so it buys a protected
 *    line length of about sqrt(budget): measured against edits placed
 *    late on a line, 4096 covered lines under ~270 characters, 65536 up
 *    to ~400, 262144 up to ~700, 1048576 up to ~1500.
 *
 *  - Down.  The budget is spent once per LINE, so its cost scales with
 *    the line count, not the document size.  On the stress tier's
 *    200 x 4 KB lines (bound 5000 ms): 4096 -> 246 ms, 262144 -> 443 ms,
 *    1048576 -> 1066 ms, and unbudgeted -> 2997 ms.
 *
 * 262144 is the largest value that still leaves several times its own
 * measured cost as headroom under that bound for a slower machine;
 * 1048576 protects longer lines but spends 85% of the headroom.  Beyond
 * the budget the weaker line_tokens barrier still applies, which is why
 * the residue there is 10 of 112 rather than 46.  Raising the budget
 * only ever costs time, never correctness -- re-measure the "many long
 * lines" shape in scripts/large-input-stress-test.js if you do. */
#define COLUMN_BUDGET 262144

typedef struct {
    uint8_t span_stack[SPAN_STACK_MAX];
    uint8_t span_depth;
    uint8_t ts_substate;
    /* Citation sub-token state machine.  0 = outside; 1 = just opened
     * (`[cite` consumed; expect /style or :); 2 = in body (expect text /
     * @key / ; / ]). */
    uint8_t citation_state;
    /* The codepoint immediately before the next token to be matched.
     * 0 means beginning-of-line / beginning-of-range.  Every token
     * emission updates it (see emit_token); the emphasis, verbatim,
     * and script pre-char rules read it. */
    int32_t prev_char;
    /* Delimiters already proven absent from here to the end of the line
     * (EOL_NO_* bits).  A probe that gives up only after walking to the
     * newline has answered the same question for every later position on
     * the line, so recording the answer stops one failed probe per
     * candidate position from re-walking the whole line -- the shape
     * that makes an unclosed `[[`, `\(`, `_{`, `src_`, `call_`, `=`, `~`
     * or emphasis-marker run quadratic in the line's length.  Cleared
     * where plain_text passes a newline and at each range start; carried
     * in the serialized state so a parse-stack version can never inherit
     * an answer that was established past its own position.
     *
     * Sound because each answer is the absence of a delimiter over a
     * region, and every later probe of the same construct on the line
     * searches a suffix of that region under the same close rule.  A
     * probe that gave up for any other reason (a span close crossed, a
     * shape mismatch) proves nothing and records nothing. */
    uint16_t eol_no_close;
    /* Characters `lexer->get_column` has already re-walked for the
     * current line, against COLUMN_BUDGET.  Reset with eol_no_close. */
    uint32_t column_spent;
    /* Index of this token within its line, and nothing reads it: it
     * exists purely to be part of the serialized state.  Tree-sitter
     * will not reuse an external token whose serialized scanner state
     * differs from the state now reached at that position, so a field
     * that advances with every emission stops the rest of a line being
     * reused once an edit has changed how many tokens precede it.  That
     * is the same protection `lexer->get_column` buys by marking a token
     * column-dependent, except it costs nothing and does not run out
     * with COLUMN_BUDGET -- but it is strictly weaker, because an edit
     * that changes byte lengths without changing the token count leaves
     * the index alone where a column would have moved.  The two are
     * complementary and both are kept: measured against edits placed
     * late on a line, the budget alone left 46 of 112 reparses differing
     * from a fresh parse beyond its reach, the index alone 10 of 112 at
     * every length, and the pair 0 within the budget and 10 of 112
     * beyond it.  Reset per line so an edit on one line does not
     * renumber, and so stop reuse of, every line after it. */
    uint32_t line_tokens;
} InlineState;

void *tree_sitter_org_inline_external_scanner_create(void) {
    void *p = calloc(1, sizeof(InlineState));
    if (!p) abort();
    return p;
}

void tree_sitter_org_inline_external_scanner_destroy(void *p) { free(p); }

unsigned tree_sitter_org_inline_external_scanner_serialize(void *p, char *b) {
    InlineState *s = (InlineState *)p;
    if (s->span_depth > SPAN_STACK_MAX) return 0;
    unsigned i = 0;
    b[i++] = (char)s->span_depth;
    for (uint8_t k = 0; k < s->span_depth; k++) b[i++] = (char)s->span_stack[k];
    b[i++] = (char)s->ts_substate;
    b[i++] = (char)s->citation_state;
    b[i++] = (char)(s->prev_char & 0xFF);
    b[i++] = (char)((s->prev_char >> 8) & 0xFF);
    b[i++] = (char)((s->prev_char >> 16) & 0xFF);
    b[i++] = (char)((s->prev_char >> 24) & 0xFF);
    b[i++] = (char)(s->eol_no_close & 0xFF);
    b[i++] = (char)((s->eol_no_close >> 8) & 0xFF);
    b[i++] = (char)(s->column_spent & 0xFF);
    b[i++] = (char)((s->column_spent >> 8) & 0xFF);
    b[i++] = (char)((s->column_spent >> 16) & 0xFF);
    b[i++] = (char)((s->column_spent >> 24) & 0xFF);
    b[i++] = (char)(s->line_tokens & 0xFF);
    b[i++] = (char)((s->line_tokens >> 8) & 0xFF);
    b[i++] = (char)((s->line_tokens >> 16) & 0xFF);
    b[i++] = (char)((s->line_tokens >> 24) & 0xFF);
    return i;
}

void tree_sitter_org_inline_external_scanner_deserialize(void *p, const char *b, unsigned l) {
    InlineState *s = (InlineState *)p;
    s->span_depth = 0;
    s->ts_substate = 0;
    s->citation_state = 0;
    s->prev_char = 0;
    s->eol_no_close = 0;
    s->column_spent = 0;
    s->line_tokens = 0;
    if (l == 0) return;
    s->span_depth = (uint8_t)b[0];
    if (s->span_depth > SPAN_STACK_MAX) { s->span_depth = 0; return; }
    for (uint8_t i = 0; i < s->span_depth && (1u + i) < l; i++)
        s->span_stack[i] = (uint8_t)b[1 + i];
    unsigned base = 1 + s->span_depth;
    if (base     < l) s->ts_substate    = (uint8_t)b[base];
    if (base + 1 < l) s->citation_state = (uint8_t)b[base + 1];
    if (base + 5 < l)
        s->prev_char = (int32_t)((uint32_t)(uint8_t)b[base + 2]
                     | ((uint32_t)(uint8_t)b[base + 3] << 8)
                     | ((uint32_t)(uint8_t)b[base + 4] << 16)
                     | ((uint32_t)(uint8_t)b[base + 5] << 24));
    if (base + 7 < l)
        s->eol_no_close = (uint16_t)((uint16_t)(uint8_t)b[base + 6]
                        | ((uint16_t)(uint8_t)b[base + 7] << 8));
    if (base + 11 < l)
        s->column_spent = (uint32_t)(uint8_t)b[base + 8]
                        | ((uint32_t)(uint8_t)b[base + 9] << 8)
                        | ((uint32_t)(uint8_t)b[base + 10] << 16)
                        | ((uint32_t)(uint8_t)b[base + 11] << 24);
    if (base + 15 < l)
        s->line_tokens = (uint32_t)(uint8_t)b[base + 12]
                       | ((uint32_t)(uint8_t)b[base + 13] << 8)
                       | ((uint32_t)(uint8_t)b[base + 14] << 16)
                       | ((uint32_t)(uint8_t)b[base + 15] << 24);
}

static void span_push(InlineState *s, uint8_t marker) {
    s->span_stack[s->span_depth++] = marker;
}

static void span_pop(InlineState *s) {
    if (s->span_depth > 0) s->span_depth--;
}

/* Emacs `org-emphasis-regexp-components` pre set: BOL, whitespace, or
 * one of ('"{- ; plus a deliberate '[' extension beyond Emacs, locked
 * by the "Bold inside plain brackets survives" test. Always satisfied
 * inside an open span. */
static bool span_pre_ok(const InlineState *s) {
    if (s->span_depth > 0) return true;
    int32_t p = s->prev_char;
    return p == 0 || p == ' ' || p == '\t' || p == '\n'
        || p == '(' || p == '[' || p == '{' || p == '\'' || p == '"' || p == '-';
}

/* Emacs post ("after") set for a close marker, plus the four span
 * markers so a close can butt against an enclosing marker. */
static bool span_post_close_char_ok(TSLexer *lexer) {
    if (lexer->eof(lexer)) return true;
    int32_t k = lexer->lookahead;
    return k == ' ' || k == '\t' || k == '\n' || k == '\r'
        || k == '-' || k == '.' || k == ',' || k == ':' || k == '!'
        || k == '?' || k == ';' || k == '\'' || k == '"' || k == ')'
        || k == '}' || k == '[' || k == ']' || k == '\\'
        || k == '*' || k == '/' || k == '_' || k == '+';
}

/* True when `ch` -- just advanced past, with `prev` before it and
 * lookahead after it -- could close one of the currently-open spans.
 * Emacs fixes object extents leftmost-first: an open span's close
 * binds tighter than any construct that would swallow it, so scans
 * treat such a position as a hard boundary and degrade to text. */
static bool crosses_span_close(const InlineState *s, TSLexer *lexer,
                               int32_t ch, int32_t prev) {
    if (s->span_depth == 0) return false;
    bool stacked = false;
    for (uint8_t i = 0; i < s->span_depth; i++)
        if ((int32_t)s->span_stack[i] == ch) { stacked = true; break; }
    if (!stacked) return false;
    if (prev == 0 || prev == ' ' || prev == '\t'
        || prev == '\n' || prev == '\r') return false;
    return span_post_close_char_ok(lexer);
}

static uint16_t span_close_memo_bit(int32_t marker) {
    switch (marker) {
    case '*': return EOL_NO_BOLD_CLOSE;
    case '/': return EOL_NO_ITALIC_CLOSE;
    case '_': return EOL_NO_UNDERLINE_CLOSE;
    default:  return EOL_NO_STRIKE_CLOSE;   /* '+' */
    }
}

/* Look ahead (token end already pinned) for a plausible close: same
 * marker, non-whitespace before it, valid char after it.  Emacs lets
 * the body span at most one newline, so give up at the second. */
static bool span_close_ahead(InlineState *s, TSLexer *lexer, int32_t marker) {
    uint16_t memo = span_close_memo_bit(marker);
    if (s->eol_no_close & memo) return false;
    int newlines = 0;
    int32_t prev = 0;
    /* crosses_span_close needs the TRUE preceding char (the marker just
     * opened) to see a boundary at the very first position scanned;
     * `prev` itself must stay 0-seeded so an immediately-adjacent
     * marker is never mistaken for a valid (non-empty-body) close. */
    int32_t bprev = marker;
    while (!lexer->eof(lexer)) {
        int32_t k = lexer->lookahead;
        if (k == '\n' && ++newlines == 2) {
            s->eol_no_close |= memo;
            return false;
        }
        lexer->advance(lexer, false);
        if (k == marker
            && prev != 0 && prev != ' ' && prev != '\t' && prev != '\n'
            && span_post_close_char_ok(lexer))
            return true;
        if (crosses_span_close(s, lexer, k, bprev)) return false;
        prev = k;
        bprev = k;
    }
    s->eol_no_close |= memo;
    return false;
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
 * construct when the char before it is not a word constituent.  BOL
 * (prev == 0) qualifies; alnum and `_` do not (so `xhttps://y` is one
 * word, not text + `https://y`). */
static bool word_boundary_pre(int32_t prev) {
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

static bool proto_known_nonslash(const char *p, int n, int cap) {
    if (n < 1 || n > cap) return false;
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
    int32_t last = 0;
    while (is_alpha(lexer->lookahead)) {
        if (n < (int)sizeof(buf)) buf[n] = (char)lexer->lookahead;
        if (n <= (int)sizeof(buf)) n++;
        last = lexer->lookahead;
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
            if (proto_known_nonslash(buf, n, (int)sizeof(buf))) return PT_RUN_YIELD; /* file:/p */
        } else if (proto_known_nonslash(buf, n, (int)sizeof(buf))) {
            return PT_RUN_YIELD;                                 /* mailto:x */
        }
    } else if (term == '_') {
        bool is_src  = n == 3 && buf[0] == 's' && buf[1] == 'r' && buf[2] == 'c';
        bool is_call = n == 4 && buf[0] == 'c' && buf[1] == 'a'
                    && buf[2] == 'l' && buf[3] == 'l';
        if (is_src && valid_symbols[EXT_INLINE_SRC_BLOCK_TOKEN]) return PT_RUN_YIELD;
        if (is_call && valid_symbols[EXT_INLINE_BABEL_CALL_TOKEN]) return PT_RUN_YIELD;
        if (is_src || is_call) {
            /* Construct gated off here: keep the whole prefix,
             * underscore included, as one word of text so the
             * subscript path cannot split it. */
            lexer->advance(lexer, false);
            last = '_';
        }
    }
    s->prev_char = last;
    return PT_RUN_NONE;
}

/* A probe consumed input that turned out not to start its construct.
 * Emit everything up to mark_end (the probe pins mark_end just past
 * the chars that are safe to give up) as plain_text so the rest of
 * the line re-lexes fresh instead of being swallowed.  `last` is the
 * final char inside the emitted token, recorded for the pre-char
 * rules. */
/* Every successful emission goes through here so prev_char is never
 * stale: `last` is the final char inside the token being emitted. */
static bool emit_token(InlineState *s, TSLexer *lexer,
                       enum InlineExternal sym, int32_t last) {
    s->line_tokens++;
    s->prev_char = last;
    lexer->result_symbol = (TSSymbol)sym;
    return true;
}

static bool emit_pending_as_text(InlineState *s, TSLexer *lexer,
                                 const bool *valid_symbols, int32_t last) {
    if (!valid_symbols[EXT_PLAIN_TEXT_TOKEN]) return false;
    return emit_token(s, lexer, EXT_PLAIN_TEXT_TOKEN, last);
}

/* Guards the fixed-size span_stack array (SPAN_STACK_MAX slots) against
 * overflow.  With only four distinct markers and crosses_span_close's
 * boundary check keyed on stack MEMBERSHIP rather than per-level
 * identity, reusing any marker below the top poisons every shallower
 * open span's own close-ahead search (that search must scan past the
 * reused marker's close, which -- needing non-whitespace before it to
 * be a close at all -- is indistinguishable from the ancestor's own
 * plausible close); the deepest depth reachable through this
 * dispatcher is believed to be 4, one per marker, not 16.  Kept as
 * memory-safety defense-in-depth regardless: it is the only thing
 * standing between the leftmost-extent rules and an out-of-bounds
 * write if those rules ever loosen. */
static bool open_span(InlineState *s, TSLexer *lexer,
                      const bool *valid_symbols,
                      int open_sym, uint8_t marker) {
    if (s->span_depth >= SPAN_STACK_MAX)
        return emit_pending_as_text(s, lexer, valid_symbols, (int32_t)marker);
    span_push(s, marker);
    return emit_token(s, lexer, (enum InlineExternal)open_sym, (int32_t)marker);
}

static bool try_verbatim(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (!valid_symbols[EXT_VERBATIM_TOKEN]) return false;
    if (lexer->lookahead != '=') return false;
    if (!span_pre_ok(s)) return false;
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
    if (s->eol_no_close & EOL_NO_VERBATIM_CLOSE)
        return emit_pending_as_text(s, lexer, valid_symbols, '=');
    int32_t k = lexer->lookahead;
    if (k == ' ' || k == '\t' || k == '\n' || k == '\r' || lexer->eof(lexer))
        return emit_pending_as_text(s, lexer, valid_symbols, '=');
    int32_t prev = '=';
    while (!lexer->eof(lexer)) {
        k = lexer->lookahead;
        if (k == '\n') break;
        lexer->advance(lexer, false);
        if (k == '=' && prev != '=' && prev != ' ' && prev != '\t'
            && span_post_close_char_ok(lexer)) {
            lexer->mark_end(lexer);
            return emit_token(s, lexer, EXT_VERBATIM_TOKEN, '=');
        }
        if (crosses_span_close(s, lexer, k, prev))
            return emit_pending_as_text(s, lexer, valid_symbols, '=');
        prev = k;
    }
    s->eol_no_close |= EOL_NO_VERBATIM_CLOSE;
    return emit_pending_as_text(s, lexer, valid_symbols, '=');
}

static bool try_code(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (!valid_symbols[EXT_CODE_TOKEN]) return false;
    if (lexer->lookahead != '~') return false;
    if (!span_pre_ok(s)) return false;
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
    if (s->eol_no_close & EOL_NO_CODE_CLOSE)
        return emit_pending_as_text(s, lexer, valid_symbols, '~');
    int32_t k = lexer->lookahead;
    if (k == ' ' || k == '\t' || k == '\n' || k == '\r' || lexer->eof(lexer))
        return emit_pending_as_text(s, lexer, valid_symbols, '~');
    int32_t prev = '~';
    while (!lexer->eof(lexer)) {
        k = lexer->lookahead;
        if (k == '\n') break;
        lexer->advance(lexer, false);
        if (k == '~' && prev != '~' && prev != ' ' && prev != '\t'
            && span_post_close_char_ok(lexer)) {
            lexer->mark_end(lexer);
            return emit_token(s, lexer, EXT_CODE_TOKEN, '~');
        }
        if (crosses_span_close(s, lexer, k, prev))
            return emit_pending_as_text(s, lexer, valid_symbols, '~');
        prev = k;
    }
    s->eol_no_close |= EOL_NO_CODE_CLOSE;
    return emit_pending_as_text(s, lexer, valid_symbols, '~');
}

/* Consume a plain-link path, per Emacs `org-link-plain-re`: stop at
 * whitespace / `<` / `>` / `[` / `]`; allow balanced parens; and require
 * the path to END in a non-punctuation char (mark_end trails the last
 * such char so trailing `.`/`,`/`)` etc. are excluded).  Returns true
 * iff at least one valid final char was consumed. */
static bool scan_plain_url_path(TSLexer *lexer, int32_t *last) {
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
            *last = ')';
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
        *last = c;
        valid_final = true;
    }
    return valid_final;
}

/* True iff the input continues with `rest` and then `_`.  Advances
 * over whatever it inspects; callers pin mark_end beforehand. */
static bool run_continues_construct(TSLexer *lexer, const char *rest) {
    for (const char *p = rest; *p; p++) {
        if (lexer->lookahead != (int32_t)*p) return false;
        lexer->advance(lexer, false);
    }
    return lexer->lookahead == '_';
}

static bool scan_plain_text_run(InlineState *s, TSLexer *lexer,
                                const bool *valid_symbols, bool consumed) {
    if (!valid_symbols[EXT_PLAIN_TEXT_TOKEN]) return false;
    while (!lexer->eof(lexer)) {
        int32_t cur = lexer->lookahead;
        /* Yield before a `proto://` / `src_` / `call_` at a word boundary
         * so the next scan dispatches the construct.  Plain links are
         * only dispatched at span_depth==0; inside a span we let the run
         * stay as plain text (consistent with try_link_plain's gate). */
        if (consumed && cur >= 'a' && cur <= 'z' && word_boundary_pre(s->prev_char)) {
            lexer->mark_end(lexer);
            if (scan_boundary_alpha_run(s, lexer, valid_symbols,
                                        s->span_depth == 0) == PT_RUN_YIELD)
                return emit_token(s, lexer, EXT_PLAIN_TEXT_TOKEN, s->prev_char);
            continue;
        }
        if (cur == '[' && (valid_symbols[EXT_LINK_REGULAR_TOKEN] || valid_symbols[EXT_TS_OPEN_INACTIVE] || valid_symbols[EXT_CITATION_OPEN] || valid_symbols[EXT_FOOTNOTE_REF_TOKEN] || valid_symbols[EXT_STATISTICS_COOKIE_TOKEN]) && consumed) break;
        if (cur == '{' && valid_symbols[EXT_MACRO_TOKEN] && consumed) break;
        if (cur == '@' && valid_symbols[EXT_EXPORT_SNIPPET_TOKEN] && consumed) break;
        if (cur == '\\' && (valid_symbols[EXT_LINE_BREAK_TOKEN] || valid_symbols[EXT_ENTITY_TOKEN] || valid_symbols[EXT_LATEX_FRAGMENT_TOKEN]) && consumed) break;
        if (cur == '$' && valid_symbols[EXT_LATEX_FRAGMENT_TOKEN] && consumed) break;
        if (cur == '^' && valid_symbols[EXT_SUPERSCRIPT_TOKEN] && consumed) break;
        if (cur == '_' && valid_symbols[EXT_SUBSCRIPT_TOKEN] && consumed) break;
        if (cur == '=' && valid_symbols[EXT_VERBATIM_TOKEN] && consumed) break;
        if (cur == '~' && valid_symbols[EXT_CODE_TOKEN] && consumed) break;
        if (cur == 's' && valid_symbols[EXT_INLINE_SRC_BLOCK_TOKEN]
            && s->span_depth == 0 && consumed) {
            lexer->mark_end(lexer);
            lexer->advance(lexer, false);
            if (run_continues_construct(lexer, "rc"))
                return emit_token(s, lexer, EXT_PLAIN_TEXT_TOKEN, s->prev_char);
            consumed = true;
            continue;
        }
        if (cur == 'c' && valid_symbols[EXT_INLINE_BABEL_CALL_TOKEN]
            && s->span_depth == 0 && consumed) {
            lexer->mark_end(lexer);
            lexer->advance(lexer, false);
            if (run_continues_construct(lexer, "all"))
                return emit_token(s, lexer, EXT_PLAIN_TEXT_TOKEN, s->prev_char);
            consumed = true;
            continue;
        }
        if (cur == '<' && (valid_symbols[EXT_LINK_ANGLE_TOKEN] || valid_symbols[EXT_LINK_RADIO_TOKEN]
             || valid_symbols[EXT_TS_OPEN_ACTIVE] || valid_symbols[EXT_TARGET_TOKEN]
             || valid_symbols[EXT_TS_DIARY_TOKEN]) && consumed) break;
        if (is_inline_opener(cur)) {
            if (consumed) break;
            s->prev_char = cur;
            lexer->advance(lexer, false);
            consumed = true;
            continue;
        }
        /* The only committing consumer of a newline, so the only place a
         * line's close-absence answers stop applying and its column
         * budget starts over. */
        if (cur == '\n') { s->eol_no_close = 0; s->column_spent = 0; s->line_tokens = 0; }
        s->prev_char = cur;
        lexer->advance(lexer, false);
        consumed = true;
    }
    if (!consumed) return false;
    lexer->mark_end(lexer);
    return emit_token(s, lexer, EXT_PLAIN_TEXT_TOKEN, s->prev_char);
}

static bool try_link_plain(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (!valid_symbols[EXT_LINK_PLAIN_TOKEN]) return false;
    lexer->mark_end(lexer);
    bool got_proto = false;
    char proto[16];
    int  plen = 0;
    int32_t url_last = 0;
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
            if (run_continues_construct(lexer, "rc"))
                return emit_token(s, lexer, EXT_PLAIN_TEXT_TOKEN, s->prev_char);
            if (plen < (int)sizeof(proto)) proto[plen++] = 's';
            got_proto = true;
            continue;
        }
        if (got_proto && lexer->lookahead == 'c'
            && valid_symbols[EXT_INLINE_BABEL_CALL_TOKEN]) {
            lexer->mark_end(lexer);
            lexer->advance(lexer, false);
            if (run_continues_construct(lexer, "all"))
                return emit_token(s, lexer, EXT_PLAIN_TEXT_TOKEN, s->prev_char);
            if (plen < (int)sizeof(proto)) proto[plen++] = 'c';
            got_proto = true;
            continue;
        }
        if (plen < (int)sizeof(proto)) proto[plen++] = (char)lexer->lookahead;
        s->prev_char = lexer->lookahead;
        lexer->advance(lexer, false);
        got_proto = true;
    }
    if (!got_proto) return false;
    if (lexer->lookahead == ':') {
        lexer->advance(lexer, false);
        s->prev_char = ':';
        /* A plain link is either `<proto>://<path>` (any protocol) or a
         * registered `<proto>:<path>` type that omits the `//`. */
        bool is_link = proto_known_nonslash(proto, plen, (int)sizeof(proto));
        if (!is_link && lexer->lookahead == '/') {
            lexer->advance(lexer, false);
            s->prev_char = '/';
            if (lexer->lookahead == '/') {
                lexer->advance(lexer, false);
                is_link = true;
            }
        }
        if (is_link && scan_plain_url_path(lexer, &url_last))
            return emit_token(s, lexer, EXT_LINK_PLAIN_TOKEN, url_last);
    }
    return scan_plain_text_run(s, lexer, valid_symbols, true);
}

/* --- Bracket dispatchers ------------------------------------------------
 * try_angle_or_ts_active / try_bracket_open own their opening bracket:
 * they advance past it, pin mark_end, and either emit a construct token
 * or emit the consumed prefix as plain_text via emit_pending_as_text.
 * They never return false after consuming input. */

/* Defined with the other timestamp field handlers, below; forward
 * declared here since both open-site dispatchers validate the
 * interior before opening the construct. */
static bool ts_interior_ok(InlineState *s, TSLexer *lexer, int32_t close_char);

/* Called when lookahead is '<'. Advances past '<', then dispatches. */
static bool try_angle_or_ts_active(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (lexer->lookahead != '<') return false;

    bool want_link_angle = valid_symbols[EXT_LINK_ANGLE_TOKEN];
    bool want_link_radio = valid_symbols[EXT_LINK_RADIO_TOKEN];
    bool want_ts_active  = valid_symbols[EXT_TS_OPEN_ACTIVE];
    bool want_target     = valid_symbols[EXT_TARGET_TOKEN];
    bool want_diary      = valid_symbols[EXT_TS_DIARY_TOKEN];

    if (!want_link_angle && !want_link_radio && !want_ts_active && !want_target && !want_diary) return false;

    lexer->advance(lexer, false);  /* consume first '<' */
    lexer->mark_end(lexer);

    /* Radio link: '<<<' */
    if (lexer->lookahead == '<' && (want_link_radio || want_target)) {
        lexer->advance(lexer, false);  /* second '<' */

        /* Target: '<<' + non-bracket content + '>>' (exactly 2 angle brackets, not 3).
         * Per ABNF `target = "<<" 1*non-bracket ">>"`, the body must
         * contain at least one non-bracket char; bare '<<>>' is not
         * a valid target. */
        if (lexer->lookahead != '<') {
            if (!want_target) return emit_pending_as_text(s, lexer, valid_symbols, '<');
            /* Consume until '>>' */
            bool body_nonempty = false;
            int32_t prev = '<';
            while (!lexer->eof(lexer)) {
                int32_t c = lexer->lookahead;
                if (c == '\n' || c == '[' || c == ']' || c == '<') return emit_pending_as_text(s, lexer, valid_symbols, '<');
                if (c == '>') {
                    lexer->advance(lexer, false);
                    if (lexer->lookahead == '>') {
                        if (!body_nonempty) return emit_pending_as_text(s, lexer, valid_symbols, '<');
                        lexer->advance(lexer, false);
                        lexer->mark_end(lexer);
                        return emit_token(s, lexer, EXT_TARGET_TOKEN, '>');
                    }
                    return emit_pending_as_text(s, lexer, valid_symbols, '<');
                }
                body_nonempty = true;
                lexer->advance(lexer, false);
                if (crosses_span_close(s, lexer, c, prev)) return emit_pending_as_text(s, lexer, valid_symbols, '<');
                prev = c;
            }
            return emit_pending_as_text(s, lexer, valid_symbols, '<');
        }

        /* If we're here, lookahead is '<' (third '<' of radio link) */
        if (!want_link_radio)
            return emit_pending_as_text(s, lexer, valid_symbols, '<');
        lexer->advance(lexer, false);      /* third '<' */
        lexer->mark_end(lexer);            /* token = `<<<` */
        bool body = false;
        int32_t prev = '<';
        while (!lexer->eof(lexer)) {
            int32_t k = lexer->lookahead;
            if (k == '\n' || k == '<' || k == '[' || k == ']')
                return emit_pending_as_text(s, lexer, valid_symbols, '<');
            if (k == '>') break;
            lexer->advance(lexer, false);
            body = true;
            if (crosses_span_close(s, lexer, k, prev)) return emit_pending_as_text(s, lexer, valid_symbols, '<');
            prev = k;
        }
        if (!body)
            return emit_pending_as_text(s, lexer, valid_symbols, '<');
        for (int i = 0; i < 3; i++) {
            if (lexer->lookahead != '>')
                return emit_pending_as_text(s, lexer, valid_symbols, '<');
            lexer->advance(lexer, false);
        }
        return emit_token(s, lexer, EXT_LINK_RADIO_TOKEN, '<');
    }

    /* Diary timestamp: `<%%(SEXP)>` -- sexp form per Emacs `org-element`.
     * Captured as a single opaque token; sub-decomposition is deferred. */
    if (lexer->lookahead == '%' && valid_symbols[EXT_TS_DIARY_TOKEN]) {
        lexer->advance(lexer, false);
        if (lexer->lookahead != '%') return emit_pending_as_text(s, lexer, valid_symbols, '<');
        lexer->advance(lexer, false);
        if (lexer->lookahead != '(') return emit_pending_as_text(s, lexer, valid_symbols, '<');
        lexer->advance(lexer, false);
        int paren_depth = 1;
        int32_t diary_prev = '(';
        while (!lexer->eof(lexer) && paren_depth > 0) {
            int32_t cc = lexer->lookahead;
            if (cc == '\n') return emit_pending_as_text(s, lexer, valid_symbols, '<');
            if (cc == '(') paren_depth++;
            else if (cc == ')') paren_depth--;
            lexer->advance(lexer, false);
            if (crosses_span_close(s, lexer, cc, diary_prev)) return emit_pending_as_text(s, lexer, valid_symbols, '<');
            diary_prev = cc;
        }
        if (paren_depth != 0) return emit_pending_as_text(s, lexer, valid_symbols, '<');
        if (lexer->lookahead != '>') return emit_pending_as_text(s, lexer, valid_symbols, '<');
        lexer->advance(lexer, false);
        lexer->mark_end(lexer);
        return emit_token(s, lexer, EXT_TS_DIARY_TOKEN, '>');
    }

    /* Timestamp active: '<' + digit */
    if (is_digit(lexer->lookahead) && want_ts_active) {
        /* Peek/verify YYYY-MM-DD pattern; bytes after mark_end will be re-lexed. */
        for (int i = 0; i < 4; i++) {
            if (!is_digit(lexer->lookahead)) return emit_pending_as_text(s, lexer, valid_symbols, '<');
            lexer->advance(lexer, false);
        }
        if (lexer->lookahead != '-') return emit_pending_as_text(s, lexer, valid_symbols, '<');
        lexer->advance(lexer, false);
        for (int i = 0; i < 2; i++) {
            if (!is_digit(lexer->lookahead)) return emit_pending_as_text(s, lexer, valid_symbols, '<');
            lexer->advance(lexer, false);
        }
        if (lexer->lookahead != '-') return emit_pending_as_text(s, lexer, valid_symbols, '<');
        lexer->advance(lexer, false);
        for (int i = 0; i < 2; i++) {
            if (!is_digit(lexer->lookahead)) return emit_pending_as_text(s, lexer, valid_symbols, '<');
            lexer->advance(lexer, false);
        }
        if (!ts_interior_ok(s, lexer, '>'))
            return emit_pending_as_text(s, lexer, valid_symbols, '<');
        /* Pattern confirmed: token = just '<' (mark_end was called after '<'). */
        s->ts_substate = TS_EXPECT_DATE;
        return emit_token(s, lexer, EXT_TS_OPEN_ACTIVE, '<');
    }

    /* Angle link: '<' + alpha + ':' + '//' */
    if (is_alpha(lexer->lookahead) && want_link_angle) {
        int32_t scheme_prev = '<';
        while (is_alpha(lexer->lookahead)) {
            int32_t sc = lexer->lookahead;
            lexer->advance(lexer, false);
            if (crosses_span_close(s, lexer, sc, scheme_prev))
                return emit_pending_as_text(s, lexer, valid_symbols, '<');
            scheme_prev = sc;
        }
        if (lexer->lookahead != ':')
            return emit_pending_as_text(s, lexer, valid_symbols, '<');
        lexer->advance(lexer, false);
        if (crosses_span_close(s, lexer, ':', scheme_prev))
            return emit_pending_as_text(s, lexer, valid_symbols, '<');
        scheme_prev = ':';
        if (lexer->lookahead != '/')
            return emit_pending_as_text(s, lexer, valid_symbols, '<');
        lexer->advance(lexer, false);
        if (crosses_span_close(s, lexer, '/', scheme_prev))
            return emit_pending_as_text(s, lexer, valid_symbols, '<');
        scheme_prev = '/';
        if (lexer->lookahead != '/')
            return emit_pending_as_text(s, lexer, valid_symbols, '<');
        lexer->advance(lexer, false);
        if (crosses_span_close(s, lexer, '/', scheme_prev))
            return emit_pending_as_text(s, lexer, valid_symbols, '<');
        bool body = false;
        int32_t prev = '/';
        while (!lexer->eof(lexer)) {
            int32_t k = lexer->lookahead;
            if (k == '\n')
                return emit_pending_as_text(s, lexer, valid_symbols, '<');
            if (k == '>') {
                if (!body)
                    return emit_pending_as_text(s, lexer, valid_symbols, '<');
                return emit_token(s, lexer, EXT_LINK_ANGLE_TOKEN, '<');
            }
            lexer->advance(lexer, false);
            body = true;
            if (crosses_span_close(s, lexer, k, prev)) return emit_pending_as_text(s, lexer, valid_symbols, '<');
            prev = k;
        }
        return emit_pending_as_text(s, lexer, valid_symbols, '<');
    }

    /* No `<` construct matched.  A lone trailing `<` at end of input would
     * be orphaned (the bracket was consumed) -- emit it as literal text. */
    return emit_pending_as_text(s, lexer, valid_symbols, '<');
}

/* `[[` consumed and pinned.  Accept exactly the shape the JS rule
 * lexes: target = 1+ (escape pair | non-]), then either `]]`, or
 * `][` + 1+ description chars + `]]`. */
static bool link_regular_shape_ok(InlineState *s, TSLexer *lexer) {
    if (s->eol_no_close & EOL_NO_LINK_CLOSE) return false;
    int part = 0;                     /* 0 = target, 1 = description */
    int32_t prev = '[';
    for (;;) {
        int n = 0;
        for (;;) {
            int32_t k = lexer->lookahead;
            if (lexer->eof(lexer) || k == '\n') {
                /* Only while still in the target: past a `][` the walk
                 * started after a `]` this position has not seen yet. */
                if (part == 0) s->eol_no_close |= EOL_NO_LINK_CLOSE;
                return false;
            }
            if (k == ']') break;
            lexer->advance(lexer, false);
            if (crosses_span_close(s, lexer, k, prev)) return false;
            prev = k;
            if (k == '\\') {
                if (lexer->eof(lexer) || lexer->lookahead == '\n') return false;
                int32_t esc = lexer->lookahead;
                lexer->advance(lexer, false);
                if (crosses_span_close(s, lexer, esc, prev)) return false;
                prev = esc;
            }
            n++;
        }
        if (n == 0) return false;
        lexer->advance(lexer, false);           /* ']' */
        if (lexer->lookahead == ']') return true;
        if (part == 1 || lexer->lookahead != '[') return false;
        lexer->advance(lexer, false);           /* '[' of `][` */
        prev = '[';
        part = 1;
    }
}

/* Emacs org-element--citation-key-re charset: word constituents
 * (multibyte included) plus most punctuation; excludes SP `"` `,`
 * `;` `=` `[` `]` `\`. */
static bool is_citation_key_char(int32_t c) {
    if (is_alpha(c) || is_digit(c) || c == '_' || c == '-') return true;
    if (c > 127) return true;
    switch (c) {
    case '!': case '#': case '$': case '%': case '&': case '\'':
    case '(': case ')': case '*': case '+': case '.': case '/':
    case ':': case '<': case '>': case '?': case '@': case '^':
    case '`': case '{': case '|': case '}': case '~':
        return true;
    default:
        return false;
    }
}

/* Called when lookahead is '['. Advances past '[', then dispatches. */
static bool try_bracket_open(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (lexer->lookahead != '[') return false;

    bool want_link_regular    = valid_symbols[EXT_LINK_REGULAR_TOKEN];
    bool want_ts_inactive     = valid_symbols[EXT_TS_OPEN_INACTIVE];
    bool want_citation_open   = valid_symbols[EXT_CITATION_OPEN];
    bool want_footnote_ref    = valid_symbols[EXT_FOOTNOTE_REF_TOKEN];
    bool want_stats_cookie    = valid_symbols[EXT_STATISTICS_COOKIE_TOKEN];

    if (!want_link_regular && !want_ts_inactive && !want_citation_open && !want_footnote_ref && !want_stats_cookie) return false;

    lexer->advance(lexer, false);  /* consume first '[' */
    lexer->mark_end(lexer);

    /* Regular link: '[[...]]'. We emit a ZERO-WIDTH validator token --
     * the JS rule consumes the literal `[[`, target text, optional
     * `][description]`, and `]]` so each component is a named node.
     * link_regular_shape_ok validates the escape-aware target/description
     * shape below; on failure tree-sitter restores the lexer position. */
    if (lexer->lookahead == '[' && want_link_regular) {
        /* The open token covers `[[`; the JS rule consumes target/description. */
        lexer->advance(lexer, false);  /* second '[' */
        lexer->mark_end(lexer);  /* OPEN token covers `[[` */
        if (link_regular_shape_ok(s, lexer))
            return emit_token(s, lexer, EXT_LINK_REGULAR_TOKEN, '[');
        return emit_pending_as_text(s, lexer, valid_symbols, '[');
    }

    /* Statistics cookie with no leading digits: '[%]' or '[/digits]'.
     * A failed probe must NOT fall through -- chars are consumed, and
     * the citation/footnote branches below would otherwise match at
     * the wrong offset (`[/cite:...]` is plain text, not a citation). */
    if (want_stats_cookie && (lexer->lookahead == '%' || lexer->lookahead == '/')) {
        int32_t first = lexer->lookahead;
        lexer->advance(lexer, false);
        if (crosses_span_close(s, lexer, first, '['))
            return emit_pending_as_text(s, lexer, valid_symbols, '[');
        if (first == '/') {
            while (!lexer->eof(lexer) && is_digit(lexer->lookahead))
                lexer->advance(lexer, false);
        }
        if (lexer->lookahead == ']') {
            lexer->advance(lexer, false);
            lexer->mark_end(lexer);
            return emit_token(s, lexer, EXT_STATISTICS_COOKIE_TOKEN, ']');
        }
        return emit_pending_as_text(s, lexer, valid_symbols, '[');
    }

    /* Statistics cookie OR timestamp inactive: '[' + digit */
    if (is_digit(lexer->lookahead) && (want_stats_cookie || want_ts_inactive)) {
        /* mark_end records position after '[', needed for timestamp (token = just '[') */
        lexer->mark_end(lexer);
        /* Consume all leading digits */
        int digit_count = 0;
        int32_t dg_prev = '[';
        while (!lexer->eof(lexer) && is_digit(lexer->lookahead)) {
            dg_prev = lexer->lookahead;
            lexer->advance(lexer, false);
            if (digit_count < 5) digit_count++;
        }
        int32_t after_digits = lexer->lookahead;
        if (want_stats_cookie) {
            if (after_digits == '%') {
                lexer->advance(lexer, false);
                if (lexer->lookahead == ']') {
                    lexer->advance(lexer, false);
                    lexer->mark_end(lexer);  /* update token end to after ']' */
                    return emit_token(s, lexer, EXT_STATISTICS_COOKIE_TOKEN, ']');
                }
            } else if (after_digits == '/') {
                lexer->advance(lexer, false);
                if (crosses_span_close(s, lexer, '/', dg_prev))
                    return emit_pending_as_text(s, lexer, valid_symbols, '[');
                while (!lexer->eof(lexer) && is_digit(lexer->lookahead))
                    lexer->advance(lexer, false);
                if (lexer->lookahead == ']') {
                    lexer->advance(lexer, false);
                    lexer->mark_end(lexer);  /* update token end to after ']' */
                    return emit_token(s, lexer, EXT_STATISTICS_COOKIE_TOKEN, ']');
                }
            }
        }
        /* Timestamp inactive: YYYY-MM-DD
         * mark_end was already set to after '[', so token will be just '['. */
        if (want_ts_inactive && digit_count == 4 && after_digits == '-') {
            lexer->advance(lexer, false);  /* '-' after YYYY */
            for (int i = 0; i < 2; i++) {
                if (!is_digit(lexer->lookahead)) return emit_pending_as_text(s, lexer, valid_symbols, '[');
                lexer->advance(lexer, false);
            }
            if (lexer->lookahead != '-') return emit_pending_as_text(s, lexer, valid_symbols, '[');
            lexer->advance(lexer, false);
            for (int i = 0; i < 2; i++) {
                if (!is_digit(lexer->lookahead)) return emit_pending_as_text(s, lexer, valid_symbols, '[');
                lexer->advance(lexer, false);
            }
            if (!ts_interior_ok(s, lexer, ']'))
                return emit_pending_as_text(s, lexer, valid_symbols, '[');
            s->ts_substate = TS_EXPECT_DATE;
            return emit_token(s, lexer, EXT_TS_OPEN_INACTIVE, '[');
        }
        return emit_pending_as_text(s, lexer, valid_symbols, '[');
    }

    /* Citation: emit `_citation_open` for "[cite" and switch the scanner
     * into citation sub-token mode (handled before this dispatcher on
     * subsequent calls). */
    if (lexer->lookahead == 'c' && valid_symbols[EXT_CITATION_OPEN]) {
        static const char kCite[] = "cite";
        for (int i = 0; i < 4; i++) {
            if (lexer->lookahead != (int32_t)kCite[i]) return emit_pending_as_text(s, lexer, valid_symbols, '[');
            lexer->advance(lexer, false);
        }
        lexer->mark_end(lexer);  /* _citation_open covers `[cite` */
        if (lexer->lookahead == '/') {
            lexer->advance(lexer, false);
            if (!is_alpha(lexer->lookahead) && !is_digit(lexer->lookahead)
                && lexer->lookahead != '/' && lexer->lookahead != '_'
                && lexer->lookahead != '-')
                return emit_pending_as_text(s, lexer, valid_symbols, 'e');
            while (is_alpha(lexer->lookahead) || is_digit(lexer->lookahead)
                   || lexer->lookahead == '/' || lexer->lookahead == '_'
                   || lexer->lookahead == '-')
                lexer->advance(lexer, false);
        }
        if (lexer->lookahead != ':')
            return emit_pending_as_text(s, lexer, valid_symbols, 'e');
        /* Body must close with `]` on this line, must not contain `[`
         * (Emacs kills the whole citation on one), and needs at least
         * one `@` directly followed by a key char -- a keyless
         * `[cite:...]` is plain text in Emacs. */
        bool has_key = false;
        int32_t prev = '[';
        while (!lexer->eof(lexer) && lexer->lookahead != '\n'
               && lexer->lookahead != ']') {
            if (lexer->lookahead == '[')
                return emit_pending_as_text(s, lexer, valid_symbols, 'e');
            int32_t cite_c = lexer->lookahead;
            if (prev == '@' && is_citation_key_char(cite_c))
                has_key = true;
            lexer->advance(lexer, false);
            if (crosses_span_close(s, lexer, cite_c, prev))
                return emit_pending_as_text(s, lexer, valid_symbols, 'e');
            prev = cite_c;
        }
        if (lexer->lookahead == ']' && has_key) {
            s->citation_state = 1;
            return emit_token(s, lexer, EXT_CITATION_OPEN, 'e');
        }
        return emit_pending_as_text(s, lexer, valid_symbols, 'e');
    }

    /* Footnote ref: '[fn:' */
    if (lexer->lookahead == 'f' && want_footnote_ref) {
        static const char kFn[] = "fn:";
        for (int i = 0; i < 3; i++) {
            if (lexer->lookahead != (int32_t)kFn[i]) return emit_pending_as_text(s, lexer, valid_symbols, '[');
            lexer->advance(lexer, false);
        }
        /* Cover only `[fn:` so the JS rule can consume the label and
         * optional `:body`. mark_end is set at the colon. */
        lexer->mark_end(lexer);
        int label_n = 0;
        int32_t lprev = ':';
        while (is_alpha(lexer->lookahead) || is_digit(lexer->lookahead)
               || lexer->lookahead == '_' || lexer->lookahead == '-') {
            int32_t lc = lexer->lookahead;
            lexer->advance(lexer, false);
            if (crosses_span_close(s, lexer, lc, lprev))
                return emit_pending_as_text(s, lexer, valid_symbols, ':');
            lprev = lc;
            label_n++;
        }
        if (lexer->lookahead == ']' && label_n > 0)
            return emit_token(s, lexer, EXT_FOOTNOTE_REF_TOKEN, ':');
        if (lexer->lookahead != ':')
            return emit_pending_as_text(s, lexer, valid_symbols, ':');
        lexer->advance(lexer, false);
        int body_n = 0;
        int32_t bprev = ':';
        while (!lexer->eof(lexer) && lexer->lookahead != ']'
               && lexer->lookahead != '\n') {
            int32_t bc = lexer->lookahead;
            lexer->advance(lexer, false);
            if (crosses_span_close(s, lexer, bc, bprev))
                return emit_pending_as_text(s, lexer, valid_symbols, ':');
            bprev = bc;
            body_n++;
        }
        if (body_n > 0 && lexer->lookahead == ']')
            return emit_token(s, lexer, EXT_FOOTNOTE_REF_TOKEN, ':');
        return emit_pending_as_text(s, lexer, valid_symbols, ':');
    }

    /* No `[` construct matched.  A lone trailing `[` at end of input would
     * be orphaned (the bracket was consumed) -- emit it as literal text. */
    return emit_pending_as_text(s, lexer, valid_symbols, '[');
}

static bool try_export_snippet(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (!valid_symbols[EXT_EXPORT_SNIPPET_TOKEN]) return false;
    if (lexer->lookahead != '@') return false;
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
    if (lexer->lookahead != '@') return emit_pending_as_text(s, lexer, valid_symbols, '@');
    lexer->advance(lexer, false);
    /* backend: 1*(ALPHA / '-') */
    if (!is_alpha(lexer->lookahead) && lexer->lookahead != '-') return emit_pending_as_text(s, lexer, valid_symbols, '@');
    while (!lexer->eof(lexer) && (is_alpha(lexer->lookahead) || lexer->lookahead == '-'))
        lexer->advance(lexer, false);
    if (lexer->lookahead != ':') return emit_pending_as_text(s, lexer, valid_symbols, '@');
    lexer->advance(lexer, false);
    /* value: *(any except @@) */
    int32_t vprev = ':';
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (c == '\n') return emit_pending_as_text(s, lexer, valid_symbols, '@');
        if (c == '@') {
            lexer->advance(lexer, false);
            if (lexer->lookahead == '@') {
                lexer->advance(lexer, false);
                lexer->mark_end(lexer);
                return emit_token(s, lexer, EXT_EXPORT_SNIPPET_TOKEN, '@');
            }
            if (crosses_span_close(s, lexer, c, vprev))
                return emit_pending_as_text(s, lexer, valid_symbols, '@');
            vprev = c;
            continue;
        }
        lexer->advance(lexer, false);
        if (crosses_span_close(s, lexer, c, vprev))
            return emit_pending_as_text(s, lexer, valid_symbols, '@');
        vprev = c;
    }
    return emit_pending_as_text(s, lexer, valid_symbols, '@');
}

static bool try_inline_src_block(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (!valid_symbols[EXT_INLINE_SRC_BLOCK_TOKEN]) return false;
    if (lexer->lookahead != 's') return false;
    static const char kSrc[] = "src_";
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
    for (int i = 1; i < 4; i++) {
        if (lexer->lookahead != (int32_t)kSrc[i])
            return emit_pending_as_text(s, lexer, valid_symbols, kSrc[i - 1]);
        lexer->advance(lexer, false);
        lexer->mark_end(lexer);
    }
    /* Cover only `src_` so JS rules can consume language + args + body. */
    if (s->eol_no_close & EOL_NO_SRC_BRACE)
        return emit_pending_as_text(s, lexer, valid_symbols, '_');
    /* consume language name: 1+ (ALPHA / DIGIT / '_' / '-' / '+') */
    if (!is_alpha(lexer->lookahead) && !is_digit(lexer->lookahead)
        && lexer->lookahead != '_' && lexer->lookahead != '-'
        && lexer->lookahead != '+')
        return emit_pending_as_text(s, lexer, valid_symbols, '_');
    while (!lexer->eof(lexer) &&
           (is_alpha(lexer->lookahead) || is_digit(lexer->lookahead) ||
            lexer->lookahead == '_' || lexer->lookahead == '-' || lexer->lookahead == '+')) {
        lexer->advance(lexer, false);
    }
    /* Language chars can never be `{`, so a run that ran into the end of
     * the line proves no body can open anywhere after `src_` on it. */
    if (lexer->eof(lexer) || lexer->lookahead == '\n') {
        s->eol_no_close |= EOL_NO_SRC_BRACE;
        return emit_pending_as_text(s, lexer, valid_symbols, '_');
    }
    /* optional args: '[' ... ']' */
    if (lexer->lookahead == '[') {
        lexer->advance(lexer, false);
        while (!lexer->eof(lexer) && lexer->lookahead != ']' && lexer->lookahead != '\n')
            lexer->advance(lexer, false);
        if (lexer->lookahead != ']') return emit_pending_as_text(s, lexer, valid_symbols, '_');
        lexer->advance(lexer, false);
    }
    /* body: '{' ... '}' */
    if (lexer->lookahead != '{') return emit_pending_as_text(s, lexer, valid_symbols, '_');
    lexer->advance(lexer, false);
    while (!lexer->eof(lexer)) {
        int32_t c = lexer->lookahead;
        if (c == '\n') return emit_pending_as_text(s, lexer, valid_symbols, '_');
        if (c == '\\') {
            lexer->advance(lexer, false);
            if (lexer->lookahead == '}') lexer->advance(lexer, false);
            continue;
        }
        if (c == '}') {
            lexer->advance(lexer, false);
            return emit_token(s, lexer, EXT_INLINE_SRC_BLOCK_TOKEN, '_');
        }
        lexer->advance(lexer, false);
    }
    return emit_pending_as_text(s, lexer, valid_symbols, '_');
}

/* Combined '\' dispatcher: entity, latex \(...\), latex \[...\], line_break \\ */
static bool try_backslash(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (lexer->lookahead != '\\') return false;

    bool want_entity  = valid_symbols[EXT_ENTITY_TOKEN];
    bool want_latex   = valid_symbols[EXT_LATEX_FRAGMENT_TOKEN];
    bool want_lbreak  = valid_symbols[EXT_LINE_BREAK_TOKEN];

    if (!want_entity && !want_latex && !want_lbreak) return false;

    lexer->advance(lexer, false);  /* consume first '\' */
    lexer->mark_end(lexer);

    /* Line break: '\\' then optional WS then EOL */
    if (lexer->lookahead == '\\' && want_lbreak) {
        lexer->advance(lexer, false);
        int32_t lb_last = '\\';
        while (!lexer->eof(lexer) && (lexer->lookahead == ' ' || lexer->lookahead == '\t')) {
            lexer->advance(lexer, false);
            lb_last = ' ';
        }
        if (lexer->lookahead == '\r') {
            lexer->mark_end(lexer);      /* CR/LF stay outside the token */
            lexer->advance(lexer, false);
            if (lexer->lookahead == '\n')
                return emit_token(s, lexer, EXT_LINE_BREAK_TOKEN, lb_last);
            return emit_pending_as_text(s, lexer, valid_symbols, lb_last);
        }
        if (lexer->lookahead == '\n' || lexer->eof(lexer)) {
            lexer->mark_end(lexer);
            return emit_token(s, lexer, EXT_LINE_BREAK_TOKEN, lb_last);
        }
        return emit_pending_as_text(s, lexer, valid_symbols, '\\');
    }

    /* LaTeX \(...\) */
    if (lexer->lookahead == '(' && want_latex) {
        if (s->eol_no_close & EOL_NO_MATH_PAREN)
            return emit_pending_as_text(s, lexer, valid_symbols, '\\');
        lexer->advance(lexer, false);
        int32_t prev = '(';
        while (!lexer->eof(lexer)) {
            int32_t c = lexer->lookahead;
            if (c == '\n') {
                s->eol_no_close |= EOL_NO_MATH_PAREN;
                return emit_pending_as_text(s, lexer, valid_symbols, '\\');
            }
            if (c == '\\') {
                lexer->advance(lexer, false);
                if (lexer->lookahead == ')') {
                    lexer->advance(lexer, false);
                    lexer->mark_end(lexer);
                    return emit_token(s, lexer, EXT_LATEX_FRAGMENT_TOKEN, ')');
                }
                if (crosses_span_close(s, lexer, c, prev))
                    return emit_pending_as_text(s, lexer, valid_symbols, '\\');
                prev = c;
                continue;
            }
            lexer->advance(lexer, false);
            if (crosses_span_close(s, lexer, c, prev))
                return emit_pending_as_text(s, lexer, valid_symbols, '\\');
            prev = c;
        }
        return emit_pending_as_text(s, lexer, valid_symbols, '\\');
    }

    /* LaTeX \[...\] */
    if (lexer->lookahead == '[' && want_latex) {
        if (s->eol_no_close & EOL_NO_MATH_BRACKET)
            return emit_pending_as_text(s, lexer, valid_symbols, '\\');
        lexer->advance(lexer, false);
        int32_t prev = '[';
        while (!lexer->eof(lexer)) {
            int32_t c = lexer->lookahead;
            if (c == '\n') {
                s->eol_no_close |= EOL_NO_MATH_BRACKET;
                return emit_pending_as_text(s, lexer, valid_symbols, '\\');
            }
            if (c == '\\') {
                lexer->advance(lexer, false);
                if (lexer->lookahead == ']') {
                    lexer->advance(lexer, false);
                    lexer->mark_end(lexer);
                    return emit_token(s, lexer, EXT_LATEX_FRAGMENT_TOKEN, ']');
                }
                if (crosses_span_close(s, lexer, c, prev))
                    return emit_pending_as_text(s, lexer, valid_symbols, '\\');
                prev = c;
                continue;
            }
            lexer->advance(lexer, false);
            if (crosses_span_close(s, lexer, c, prev))
                return emit_pending_as_text(s, lexer, valid_symbols, '\\');
            prev = c;
        }
        return emit_pending_as_text(s, lexer, valid_symbols, '\\');
    }

    /* Entity: '\' + 1*ALPHA + optional '{}' */
    if (is_alpha(lexer->lookahead) && want_entity) {
        int32_t ent_last = 0;
        while (!lexer->eof(lexer) && is_alpha(lexer->lookahead)) {
            ent_last = lexer->lookahead;
            lexer->advance(lexer, false);
        }
        if (lexer->lookahead == '{') {
            lexer->advance(lexer, false);
            if (lexer->lookahead == '}') {
                lexer->advance(lexer, false);
                ent_last = '}';
            }
        }
        lexer->mark_end(lexer);
        return emit_token(s, lexer, EXT_ENTITY_TOKEN, ent_last);
    }

    return emit_pending_as_text(s, lexer, valid_symbols, '\\');
}

/* LaTeX dollar: $...$  or $$...$$ */
static bool try_latex_dollar(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (!valid_symbols[EXT_LATEX_FRAGMENT_TOKEN]) return false;
    if (lexer->lookahead != '$') return false;
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
    if (lexer->lookahead == '$') {
        lexer->advance(lexer, false);
        int32_t prev = '$';
        while (!lexer->eof(lexer)) {
            int32_t k = lexer->lookahead;
            if (k == '\n') break;
            if (k == '$') {
                lexer->advance(lexer, false);
                if (lexer->lookahead == '$') {
                    lexer->advance(lexer, false);
                    lexer->mark_end(lexer);
                    return emit_token(s, lexer, EXT_LATEX_FRAGMENT_TOKEN, '$');
                }
                if (crosses_span_close(s, lexer, k, prev)) break;
                prev = k;
                continue;
            }
            lexer->advance(lexer, false);
            if (crosses_span_close(s, lexer, k, prev)) break;
            prev = k;
        }
        return emit_pending_as_text(s, lexer, valid_symbols, '$');
    }
    bool consumed = false;
    int32_t prev = '$';
    while (!lexer->eof(lexer)) {
        int32_t k = lexer->lookahead;
        if (k == '\n') break;
        if (k == '$' && consumed) {
            lexer->advance(lexer, false);
            lexer->mark_end(lexer);
            return emit_token(s, lexer, EXT_LATEX_FRAGMENT_TOKEN, '$');
        }
        if (k == '$') break;
        lexer->advance(lexer, false);
        if (crosses_span_close(s, lexer, k, prev)) break;
        prev = k;
        consumed = true;
    }
    return emit_pending_as_text(s, lexer, valid_symbols, '$');
}

/* Inline babel call: call_name[(header)](args)[results] */
static bool try_inline_babel_call(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (!valid_symbols[EXT_INLINE_BABEL_CALL_TOKEN]) return false;
    /* 'call_' prefix */
    static const char kCall[] = "call_";
    if (lexer->lookahead != (int32_t)kCall[0]) return false;
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
    for (int i = 1; i < 5; i++) {
        if (lexer->lookahead != (int32_t)kCall[i])
            return emit_pending_as_text(s, lexer, valid_symbols, kCall[i - 1]);
        lexer->advance(lexer, false);
        lexer->mark_end(lexer);
    }
    /* Cover only `call_` so JS rules consume name + args + result. */
    if (s->eol_no_close & EOL_NO_CALL_PAREN)
        return emit_pending_as_text(s, lexer, valid_symbols, '_');
    /* name: 1+(ALPHA/DIGIT/'_'/'-') */
    if (!is_alpha(lexer->lookahead) && !is_digit(lexer->lookahead)) return emit_pending_as_text(s, lexer, valid_symbols, '_');
    while (!lexer->eof(lexer) &&
           (is_alpha(lexer->lookahead) || is_digit(lexer->lookahead) ||
            lexer->lookahead == '_' || lexer->lookahead == '-'))
        lexer->advance(lexer, false);
    /* Name chars can never be `(`, so a run that ran into the end of the
     * line proves no argument list can open after `call_` on it. */
    if (lexer->eof(lexer) || lexer->lookahead == '\n') {
        s->eol_no_close |= EOL_NO_CALL_PAREN;
        return emit_pending_as_text(s, lexer, valid_symbols, '_');
    }
    /* optional [header] */
    if (lexer->lookahead == '[') {
        lexer->advance(lexer, false);
        while (!lexer->eof(lexer) && lexer->lookahead != ']' && lexer->lookahead != '\n')
            lexer->advance(lexer, false);
        if (lexer->lookahead != ']') return emit_pending_as_text(s, lexer, valid_symbols, '_');
        lexer->advance(lexer, false);
    }
    /* required (args) */
    if (lexer->lookahead != '(') return emit_pending_as_text(s, lexer, valid_symbols, '_');
    lexer->advance(lexer, false);
    while (!lexer->eof(lexer) && lexer->lookahead != ')' && lexer->lookahead != '\n')
        lexer->advance(lexer, false);
    if (lexer->lookahead != ')') return emit_pending_as_text(s, lexer, valid_symbols, '_');
    lexer->advance(lexer, false);
    /* The optional [results] tail is validated separately by
     * EXT_BABEL_END_OPEN once call_NAME(...) is already committed, so
     * an unclosed tail demotes only the tail to text instead of the
     * whole call. */
    return emit_token(s, lexer, EXT_INLINE_BABEL_CALL_TOKEN, '_');
}


/* Marker consumed, mark_end pinned at it.  All three helpers are pure
 * lookahead: they advance but never move mark_end. */

static bool braced_script_ahead(InlineState *s, TSLexer *lexer) {
    if (s->eol_no_close & EOL_NO_SCRIPT_BRACE) return false;
    lexer->advance(lexer, false);          /* '{' */
    int n = 0;
    int32_t prev = '{';
    while (!lexer->eof(lexer) && lexer->lookahead != '}'
           && lexer->lookahead != '\n') {
        int32_t c = lexer->lookahead;
        lexer->advance(lexer, false);
        if (crosses_span_close(s, lexer, c, prev)) return false;
        prev = c;
        if (n < 2) n++;
    }
    if (lexer->lookahead != '}') {
        s->eol_no_close |= EOL_NO_SCRIPT_BRACE;
        return false;
    }
    return n > 0;
}

static bool plain_script_ahead(InlineState *s, TSLexer *lexer) {
    int32_t prev = '_';
    if (lexer->lookahead == '+' || lexer->lookahead == '-') {
        int32_t c = lexer->lookahead;
        lexer->advance(lexer, false);
        if (crosses_span_close(s, lexer, c, prev)) return false;
        prev = c;
    }
    bool ok = false;
    while (!lexer->eof(lexer)) {
        int32_t k = lexer->lookahead;
        if (is_alpha(k) || is_digit(k)) ok = true;
        else if (k != '.' && k != ',' && k != '\\') break;
        lexer->advance(lexer, false);
        if (crosses_span_close(s, lexer, k, prev)) return false;
        prev = k;
    }
    return ok;
}

/* One pass after `_`: does a plain script body start here, and is
 * there a plausible `_` close on this line (one newline allowed)? */
static void scan_underscore_ahead(InlineState *s, TSLexer *lexer,
                                  bool *script_ok, bool *close_ok) {
    *script_ok = false;
    *close_ok = false;
    /* With no close left on the line the answer is fixed once the body
     * run has ended, so the walk stops there instead of at the newline. */
    bool no_close = (s->eol_no_close & EOL_NO_USCORE_CLOSE) != 0;
    int phase = 0;               /* 0 = sign slot, 1 = in run, 2 = done */
    int32_t prev = 0;
    /* See span_close_ahead: crosses_span_close needs the TRUE preceding
     * char (the '_' just consumed) so a boundary at the first scanned
     * position is not missed; `prev` itself stays 0-seeded for the
     * non-empty-body close rule. */
    int32_t bprev = '_';
    int newlines = 0;
    while (!lexer->eof(lexer)) {
        if (no_close && phase == 2) return;
        int32_t k = lexer->lookahead;
        if (k == '\n' && ++newlines == 2) {
            s->eol_no_close |= EOL_NO_USCORE_CLOSE;
            return;
        }
        if (k == '_') {
            phase = 2;
            lexer->advance(lexer, false);
            if (prev != 0 && prev != ' ' && prev != '\t' && prev != '\n' && prev != '\r'
                && span_post_close_char_ok(lexer)) {
                *close_ok = true;
                return;
            }
            if (crosses_span_close(s, lexer, k, bprev)) return;
            prev = k;
            bprev = k;
            continue;
        }
        if (phase == 0 && (k == '+' || k == '-')) phase = 1;
        else if (phase != 2 && (is_alpha(k) || is_digit(k))) { phase = 1; *script_ok = true; }
        else if (phase != 2 && (k == '.' || k == ',' || k == '\\')) phase = 1;
        else phase = 2;
        lexer->advance(lexer, false);
        if (crosses_span_close(s, lexer, k, bprev)) return;
        prev = k;
        bprev = k;
    }
    s->eol_no_close |= EOL_NO_USCORE_CLOSE;
}

static bool script_pre_blocked(const InlineState *s) {
    return s->prev_char == 0 || s->prev_char == ' '
        || s->prev_char == '\t' || s->prev_char == '\n';
}

static bool try_subscript(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (!valid_symbols[EXT_SUBSCRIPT_TOKEN]) return false;
    if (lexer->lookahead != '_') return false;
    if (script_pre_blocked(s)) return false;
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
    bool ok = (lexer->lookahead == '{')
        ? braced_script_ahead(s, lexer)
        : plain_script_ahead(s, lexer);
    if (!ok) return emit_pending_as_text(s, lexer, valid_symbols, '_');
    return emit_token(s, lexer, EXT_SUBSCRIPT_TOKEN, '_');
}

static bool try_superscript(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (!valid_symbols[EXT_SUPERSCRIPT_TOKEN]) return false;
    if (lexer->lookahead != '^') return false;
    if (script_pre_blocked(s)) return false;
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
    bool ok = (lexer->lookahead == '{')
        ? braced_script_ahead(s, lexer)
        : plain_script_ahead(s, lexer);
    if (!ok) return emit_pending_as_text(s, lexer, valid_symbols, '^');
    return emit_token(s, lexer, EXT_SUPERSCRIPT_TOKEN, '^');
}

/* Pure lookahead: consumes zero or more chars of a macro_argument, per
 * grammar.js's /(\\[,)]|[^,()}\n])+/ -- an escaped `\,`/`\)` pair, or any
 * other char outside `,()}` and newline (a bare backslash not followed
 * by `,`/`)` is itself such a char, so it is consumed and reprocessed). */
static bool skip_macro_argument(InlineState *s, TSLexer *lexer) {
    int32_t prev = '(';
    for (;;) {
        if (lexer->eof(lexer)) return true;
        int32_t c = lexer->lookahead;
        if (c == '\n' || c == ',' || c == '(' || c == ')' || c == '}') return true;
        lexer->advance(lexer, false);
        if (crosses_span_close(s, lexer, c, prev)) return false;
        prev = c;
        if (c == '\\' && (lexer->lookahead == ',' || lexer->lookahead == ')')) {
            int32_t esc = lexer->lookahead;
            lexer->advance(lexer, false);
            if (crosses_span_close(s, lexer, esc, prev)) return false;
            prev = esc;
        }
    }
}

/* Pure lookahead: does a macro_name, optional `(args)`, then `}}}`
 * follow here?  Mirrors grammar.js's macro rule shape so try_macro
 * never opens a token the JS rules would fail to close out. */
static bool macro_shape_ok(InlineState *s, TSLexer *lexer) {
    int name_n = 0;
    int32_t nprev = '{';
    while (!lexer->eof(lexer) &&
           (is_alpha(lexer->lookahead) || is_digit(lexer->lookahead)
            || lexer->lookahead == '_' || lexer->lookahead == '-')) {
        int32_t nc = lexer->lookahead;
        lexer->advance(lexer, false);
        if (crosses_span_close(s, lexer, nc, nprev)) return false;
        nprev = nc;
        name_n++;
    }
    if (name_n == 0) return false;

    if (!lexer->eof(lexer) && lexer->lookahead == '(') {
        lexer->advance(lexer, false);
        if (!skip_macro_argument(s, lexer)) return false;
        while (!lexer->eof(lexer) && lexer->lookahead == ',') {
            lexer->advance(lexer, false);
            if (!skip_macro_argument(s, lexer)) return false;
        }
        if (lexer->eof(lexer) || lexer->lookahead != ')') return false;
        lexer->advance(lexer, false);
    }

    for (int i = 0; i < 3; i++) {
        if (lexer->eof(lexer) || lexer->lookahead != '}') return false;
        lexer->advance(lexer, false);
    }
    return true;
}

static bool try_macro(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (!valid_symbols[EXT_MACRO_TOKEN]) return false;
    if (lexer->lookahead != '{') return false;
    lexer->advance(lexer, false);
    lexer->mark_end(lexer);
    if (lexer->lookahead != '{') return emit_pending_as_text(s, lexer, valid_symbols, '{');
    lexer->advance(lexer, false);
    if (lexer->lookahead != '{') return emit_pending_as_text(s, lexer, valid_symbols, '{');
    lexer->advance(lexer, false);
    /* Cover only `{{{` so JS rules can decompose name + args + `}}}`. */
    lexer->mark_end(lexer);
    if (macro_shape_ok(s, lexer)) return emit_token(s, lexer, EXT_MACRO_TOKEN, '{');
    return emit_pending_as_text(s, lexer, valid_symbols, '{');
}

/* --- Timestamp field handlers ------------------------------------------- */

static bool advance_digits(TSLexer *lexer, int n, int32_t *last) {
    for (int i = 0; i < n; i++) {
        if (!is_digit(lexer->lookahead)) return false;
        *last = lexer->lookahead;
        lexer->advance(lexer, false);
    }
    return true;
}

/* Emacs dayname-slot charset (org-ts-regexp0): any char except
 * `]` `+` digits `>` CR LF SP `-`.  Tabs are additionally excluded so
 * the SP-separated field walk stays deterministic; a tabbed interior
 * degrades to plain text instead. */
static bool is_ts_dayname_char(int32_t c) {
    return !(c == ']' || c == '+' || is_digit(c) || c == '>'
          || c == '\r' || c == '\n' || c == ' ' || c == '-'
          || c == '\t' || c == 0);
}

/* HH:MM with a 1-2 digit hour, per Emacs (`9:00` binds, `009:00`
 * does not). */
static bool scan_ts_time(TSLexer *lexer, int32_t *last) {
    if (!is_digit(lexer->lookahead)) return false;
    *last = lexer->lookahead;
    lexer->advance(lexer, false);
    if (is_digit(lexer->lookahead)) {
        *last = lexer->lookahead;
        lexer->advance(lexer, false);
    }
    if (lexer->lookahead != ':') return false;
    lexer->advance(lexer, false);
    return advance_digits(lexer, 2, last);
}

/* 1*DIGIT + unit, the tail shared by repeater / alarm / warning. */
static bool scan_ts_period(TSLexer *lexer, int32_t *unit) {
    if (!is_digit(lexer->lookahead)) return false;
    while (is_digit(lexer->lookahead)) lexer->advance(lexer, false);
    int32_t u = lexer->lookahead;
    if (u != 'h' && u != 'd' && u != 'w' && u != 'm' && u != 'y') return false;
    *unit = u;
    lexer->advance(lexer, false);
    return true;
}

/* Position: just past YYYY-MM-DD inside a candidate timestamp.  Pure
 * lookahead over the exact field grammar (mirrors tsBody order in
 * grammar.js): [1*SP dayname] [1*SP time|time-range] [1*SP repeater]
 * [1*SP alarm] [1*SP filter] [1*SP warning] *SP close.  Emacs accepts
 * arbitrary interior text here; whatever does not fit this field
 * grammar degrades the whole bracket run to plain text -- matched-or-
 * text, never ERROR.  Must classify exactly like try_ts_fields. */
static bool ts_interior_ok(InlineState *s, TSLexer *lexer, int32_t close_char) {
    int stage = 0;   /* highest field consumed: 0 none, 1 dayname,
                        2 time, 3 repeater, 4 alarm, 5 filter, 6 warning */
    if (lexer->eof(lexer)) return false;
    /* A field, if present at all, must be separated from the date by
     * at least one space; try_ts_date's caller already verified this
     * (Emacs rejects `<2024-01-01Mon>`).  Every LATER field boundary
     * mirrors try_ts_fields, which treats its separator as optional
     * (e.g. the repeater alarm `/Nu` binds with zero space). */
    if (lexer->lookahead != close_char && lexer->lookahead != ' ') return false;
    for (;;) {
        if (lexer->eof(lexer)) return false;
        if (lexer->lookahead == close_char) return true;
        while (lexer->lookahead == ' ') lexer->advance(lexer, false);
        if (lexer->lookahead == close_char) return true;
        int32_t c = lexer->lookahead;
        int32_t scratch = 0;
        if (is_digit(c)) {
            if (stage >= 2 || !scan_ts_time(lexer, &scratch)) return false;
            if (lexer->lookahead == '-') {
                lexer->advance(lexer, false);
                if (!scan_ts_time(lexer, &scratch)) return false;
            }
            stage = 2;
        } else if (c == '.') {
            lexer->advance(lexer, false);
            if (lexer->lookahead == '+') {                 /* .+Nu repeater */
                if (stage >= 3) return false;
                lexer->advance(lexer, false);
                if (!scan_ts_period(lexer, &scratch)) return false;
                stage = 3;
            } else {                                       /* dayname led by '.' */
                if (stage >= 1) return false;
                int32_t dprev = ' ';
                while (is_ts_dayname_char(lexer->lookahead)) {
                    int32_t dc = lexer->lookahead;
                    lexer->advance(lexer, false);
                    if (crosses_span_close(s, lexer, dc, dprev)) return false;
                    dprev = dc;
                }
                if (lexer->lookahead != ' ' && lexer->lookahead != '>'
                    && lexer->lookahead != ']') return false;
                stage = 1;
            }
        } else if (c == '+') {
            if (stage >= 3) return false;
            lexer->advance(lexer, false);
            if (lexer->lookahead == '+') lexer->advance(lexer, false);
            if (!scan_ts_period(lexer, &scratch)) return false;
            stage = 3;
        } else if (c == '/') {
            if (stage >= 4) return false;
            lexer->advance(lexer, false);
            if (!scan_ts_period(lexer, &scratch)) return false;
            stage = 4;
        } else if (c == '[') {
            if (stage >= 5) return false;
            lexer->advance(lexer, false);
            int32_t fprev = '[';
            while (lexer->lookahead != ']' && lexer->lookahead != '>'
                   && lexer->lookahead != '\n' && !lexer->eof(lexer)) {
                int32_t fc = lexer->lookahead;
                lexer->advance(lexer, false);
                if (crosses_span_close(s, lexer, fc, fprev)) return false;
                fprev = fc;
            }
            if (lexer->lookahead != ']') return false;
            lexer->advance(lexer, false);
            stage = 5;
        } else if (c == '-') {
            if (stage >= 6) return false;
            lexer->advance(lexer, false);
            if (lexer->lookahead == '-') lexer->advance(lexer, false);
            if (!scan_ts_period(lexer, &scratch)) return false;
            stage = 6;
        } else if (is_ts_dayname_char(c)) {
            if (stage >= 1) return false;
            int32_t dprev = ' ';
            while (is_ts_dayname_char(lexer->lookahead)) {
                int32_t dc = lexer->lookahead;
                lexer->advance(lexer, false);
                if (crosses_span_close(s, lexer, dc, dprev)) return false;
                dprev = dc;
            }
            if (lexer->lookahead != ' ' && lexer->lookahead != '>'
                && lexer->lookahead != ']') return false;
            stage = 1;
        } else {
            return false;
        }
    }
}

static bool try_ts_date(InlineState *s, TSLexer *lexer, const bool *valid_symbols) {
    if (s->ts_substate != TS_EXPECT_DATE) return false;
    if (!valid_symbols[EXT_TS_DATE_TOKEN]) return false;

    int32_t dg_last = 0;
    if (!advance_digits(lexer, 4, &dg_last)) return false;
    if (lexer->lookahead != '-') return false;
    lexer->advance(lexer, false);
    if (!advance_digits(lexer, 2, &dg_last)) return false;
    if (lexer->lookahead != '-') return false;
    lexer->advance(lexer, false);
    if (!advance_digits(lexer, 2, &dg_last)) return false;

    s->ts_substate = TS_EXPECT_FIELDS;
    return emit_token(s, lexer, EXT_TS_DATE_TOKEN, dg_last);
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
    return emit_token(s, lexer, active ? EXT_TS_CLOSE_ACTIVE : EXT_TS_CLOSE_INACTIVE, c);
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

    /* Optional space separator(s): skipped so the token starts after them */
    while (lexer->lookahead == ' ') {
        lexer->advance(lexer, true);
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

    /* Time or time range: 1-2 digit hour, ':', 2-digit minutes */
    if (is_digit(c) && (valid_symbols[EXT_TS_TIME_TOKEN] || valid_symbols[EXT_TS_TIME_RANGE_TOKEN])) {
        int32_t dg_last = 0;
        if (!scan_ts_time(lexer, &dg_last)) return false;
        if (lexer->lookahead == '-' && valid_symbols[EXT_TS_TIME_RANGE_TOKEN]) {
            lexer->advance(lexer, false);
            if (!scan_ts_time(lexer, &dg_last)) return false;
            return emit_token(s, lexer, EXT_TS_TIME_RANGE_TOKEN, dg_last);
        }
        if (!valid_symbols[EXT_TS_TIME_TOKEN]) return false;
        return emit_token(s, lexer, EXT_TS_TIME_TOKEN, dg_last);
    }

    /* Repeater: (.+|++|+) digit+ unit.  A '.' not followed by '+' falls
     * through to the dayname rule (daynames may start with '.'). */
    if ((c == '+' || c == '.') && valid_symbols[EXT_TS_REPEATER_TOKEN]) {
        int32_t u = 0;
        if (c == '.') {
            lexer->advance(lexer, false);
            if (lexer->lookahead != '+') {
                if (!valid_symbols[EXT_TS_DAYNAME_TOKEN]) return false;
                int32_t last = '.';
                while (is_ts_dayname_char(lexer->lookahead)) {
                    last = lexer->lookahead;
                    lexer->advance(lexer, false);
                }
                int32_t term = lexer->lookahead;
                if (term == ' ' || term == '>' || term == ']')
                    return emit_token(s, lexer, EXT_TS_DAYNAME_TOKEN, last);
                return false;
            }
            lexer->advance(lexer, false);
        } else {
            lexer->advance(lexer, false);
            if (lexer->lookahead == '+') lexer->advance(lexer, false);
        }
        if (!scan_ts_period(lexer, &u)) return false;
        return emit_token(s, lexer, EXT_TS_REPEATER_TOKEN, u);
    }

    /* Repeater alarm: /Nu (org-habit) */
    if (c == '/' && valid_symbols[EXT_TS_REPEATER_ALARM_TOKEN]) {
        int32_t u = 0;
        lexer->advance(lexer, false);
        if (!scan_ts_period(lexer, &u)) return false;
        return emit_token(s, lexer, EXT_TS_REPEATER_ALARM_TOKEN, u);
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
        return emit_token(s, lexer, EXT_TS_REPEATER_FILTER_TOKEN, ']');
    }

    /* Warning: (--|-) digit+ unit */
    if (c == '-' && valid_symbols[EXT_TS_WARNING_TOKEN]) {
        int32_t u = 0;
        lexer->advance(lexer, false);
        if (lexer->lookahead == '-') lexer->advance(lexer, false);
        if (!scan_ts_period(lexer, &u)) return false;
        return emit_token(s, lexer, EXT_TS_WARNING_TOKEN, u);
    }

    /* Dayname: 1+ chars from the Emacs dayname charset, terminated by
     * a space or the close bracket.  Tried last so 10:00 / +1w / /2d /
     * [wd] / -1d / .+3d bind their structured fields first. */
    if (is_ts_dayname_char(c) && valid_symbols[EXT_TS_DAYNAME_TOKEN]) {
        int32_t last = 0;
        while (is_ts_dayname_char(lexer->lookahead)) {
            last = lexer->lookahead;
            lexer->advance(lexer, false);
        }
        int32_t term = lexer->lookahead;
        if (term == ' ' || term == '>' || term == ']')
            return emit_token(s, lexer, EXT_TS_DAYNAME_TOKEN, last);
        return false;
    }

    return false;
}

bool tree_sitter_org_inline_external_scanner_scan(void *payload, TSLexer *lexer,
                                                    const bool *valid_symbols) {
    InlineState *s = (InlineState *)payload;

    if (lexer->eof(lexer)) return false;

    /* Reset prev_char at the start of each injection range.  The inline
     * parser is injected per-paragraph / per-headline; the first emphasis
     * open of a range has BOL semantics regardless of whatever prev_char
     * the previous range left behind. */
    if (lexer->is_at_included_range_start(lexer)) {
        s->prev_char = 0;
        s->eol_no_close = 0;
        s->column_spent = 0;
        s->line_tokens = 0;
    }

    /* Ask for the column -- until one line's answers have cost more than
     * COLUMN_BUDGET characters of re-walking.
     *
     * The answer itself only resets prev_char at a row start, which is
     * redundant inside a range: a token can end at a row start only by
     * ending with the newline itself (internal tokens never span one),
     * leaving prev_char == '\n', which every pre-char rule accepts
     * exactly where it accepts 0.  The CALL is what matters -- asking
     * marks the token column-dependent, and tree-sitter then refuses to
     * reuse it once an edit shifts its column, which is what keeps an
     * incremental reparse of an edited line equal to a fresh parse of
     * that line (this scanner's tokens depend on the character before
     * them through prev_char, which tree-sitter cannot see).
     *
     * But get_column re-walks the row from its start on every call, so
     * asking once per token costs O(column) per token: one 64 KB line
     * took ~9 s, freezing an editor that parses on the main thread.  So
     * it is budgeted, and line_tokens carries a weaker form of the same
     * barrier past the budget -- a line short enough to edit comfortably
     * is covered exactly, and a pathologically long one degrades instead
     * of freezing.  Gating the call on the valid_symbols that actually
     * depend on prev_char was measured and does not help: on the inputs
     * that matter every call has one of them valid, so the gated form
     * costs exactly what the ungated one does. */
    if (s->column_spent < COLUMN_BUDGET) {
        uint32_t col = lexer->get_column(lexer);
        s->column_spent += (col > COLUMN_BUDGET) ? COLUMN_BUDGET : col;
        if (col == 0) s->prev_char = 0;
    }

    /* --- Inside-timestamp sub-state machine -------------------------------- */
    if (s->ts_substate == TS_EXPECT_DATE) {
        if (try_ts_date(s, lexer, valid_symbols)) return true;
        s->ts_substate = TS_OUTSIDE;
        return false;
    }

    if (s->ts_substate == TS_EXPECT_FIELDS) {
        if (try_ts_fields(s, lexer, valid_symbols)) return true;
        s->ts_substate = TS_OUTSIDE;
        return false;
    }

    /* --- Inside-citation sub-token dispatch -------------------------------- */
    if (s->citation_state == 1) {
        /* Just opened: expect `/style` or `:` */
        if (lexer->lookahead == '/' && valid_symbols[EXT_CITATION_STYLE]) {
            lexer->advance(lexer, false);
            int32_t st_last = '/';
            while (!lexer->eof(lexer)
                   && (is_alpha(lexer->lookahead) || is_digit(lexer->lookahead)
                       || lexer->lookahead == '/' || lexer->lookahead == '_'
                       || lexer->lookahead == '-')) {
                st_last = lexer->lookahead;
                lexer->advance(lexer, false);
            }
            lexer->mark_end(lexer);
            return emit_token(s, lexer, EXT_CITATION_STYLE, st_last);
        }
        if (lexer->lookahead == ':' && valid_symbols[EXT_CITATION_COLON]) {
            lexer->advance(lexer, false);
            int32_t cl_last = ':';
            /* Eat optional trailing whitespace into the colon token. */
            while (lexer->lookahead == ' ' || lexer->lookahead == '\t') {
                lexer->advance(lexer, false);
                cl_last = ' ';
            }
            lexer->mark_end(lexer);
            s->citation_state = 2;
            return emit_token(s, lexer, EXT_CITATION_COLON, cl_last);
        }
        /* Malformed citation -- fall through to plain scanning, reset state. */
        s->citation_state = 0;
    }
    if (s->citation_state == 2 || s->citation_state == 3) {
        if (lexer->lookahead == ']' && valid_symbols[EXT_CITATION_CLOSE]) {
            lexer->advance(lexer, false);
            lexer->mark_end(lexer);
            s->citation_state = 0;
            return emit_token(s, lexer, EXT_CITATION_CLOSE, ']');
        }
        if (lexer->lookahead == ';' && valid_symbols[EXT_CITATION_SEPARATOR]) {
            lexer->advance(lexer, false);
            int32_t sep_last = ';';
            while (lexer->lookahead == ' ' || lexer->lookahead == '\t') {
                lexer->advance(lexer, false);
                sep_last = ' ';
            }
            lexer->mark_end(lexer);
            s->citation_state = 2;
            return emit_token(s, lexer, EXT_CITATION_SEPARATOR, sep_last);
        }
        /* Key: `@` + 1+ key chars, only while this chunk has no key yet
         * (Emacs binds the FIRST `@key` per chunk; later `@`s are
         * suffix text).  A bare `@` is text, not an empty key. */
        if (s->citation_state == 2 && lexer->lookahead == '@'
            && valid_symbols[EXT_CITATION_KEY]) {
            lexer->advance(lexer, false);
            if (is_citation_key_char(lexer->lookahead)) {
                int32_t key_last = '@';
                while (!lexer->eof(lexer)
                       && is_citation_key_char(lexer->lookahead)) {
                    key_last = lexer->lookahead;
                    lexer->advance(lexer, false);
                }
                lexer->mark_end(lexer);
                s->citation_state = 3;
                return emit_token(s, lexer, EXT_CITATION_KEY, key_last);
            }
            /* bare `@`: prefix/suffix text, with the `@` already
             * consumed into this run */
            if (!valid_symbols[EXT_CITATION_TEXT]) { s->citation_state = 0; return false; }
            int32_t text_last = '@';
            for (;;) {
                int32_t cc = lexer->lookahead;
                if (lexer->eof(lexer) || cc == '\n' || cc == ']' || cc == ';')
                    break;
                if (cc == '@') {
                    lexer->mark_end(lexer);
                    lexer->advance(lexer, false);
                    if (is_citation_key_char(lexer->lookahead))
                        return emit_token(s, lexer, EXT_CITATION_TEXT, text_last);
                    text_last = '@';
                    continue;
                }
                lexer->advance(lexer, false);
                text_last = cc;
            }
            lexer->mark_end(lexer);
            return emit_token(s, lexer, EXT_CITATION_TEXT, text_last);
        }
        /* Free-text prefix/suffix run.  In state 2 it stops just short
         * of a real key start (`@` + key char) and swallows bare `@`s;
         * in state 3 the chunk's key is already bound, so `@` is plain
         * suffix text (` @key2` stays one token, per Emacs). */
        if (valid_symbols[EXT_CITATION_TEXT]) {
            bool any = false;
            int32_t text_last = 0;
            for (;;) {
                int32_t cc = lexer->lookahead;
                if (lexer->eof(lexer) || cc == '\n' || cc == ']' || cc == ';')
                    break;
                if (cc == '@' && s->citation_state == 2) {
                    lexer->mark_end(lexer);
                    lexer->advance(lexer, false);
                    if (is_citation_key_char(lexer->lookahead)) {
                        if (!any) { s->citation_state = 0; return false; }
                        return emit_token(s, lexer, EXT_CITATION_TEXT, text_last);
                    }
                    text_last = '@';
                    any = true;
                    continue;
                }
                lexer->advance(lexer, false);
                text_last = cc;
                any = true;
            }
            if (!any) { s->citation_state = 0; return false; }
            lexer->mark_end(lexer);
            return emit_token(s, lexer, EXT_CITATION_TEXT, text_last);
        }
        s->citation_state = 0;
        return false;
    }

    /* --- Normal inline scanning ------------------------------------------- */
    int32_t c = lexer->lookahead;

    if (s->span_depth > 0) {
        uint8_t top = s->span_stack[s->span_depth - 1];
        int close_sym = -1;
        if      (top == '*' && c == '*' && valid_symbols[EXT_BOLD_CLOSE])      close_sym = EXT_BOLD_CLOSE;
        else if (top == '/' && c == '/' && valid_symbols[EXT_ITALIC_CLOSE])    close_sym = EXT_ITALIC_CLOSE;
        else if (top == '_' && c == '_' && valid_symbols[EXT_UNDERLINE_CLOSE]) close_sym = EXT_UNDERLINE_CLOSE;
        else if (top == '+' && c == '+' && valid_symbols[EXT_STRIKE_CLOSE])    close_sym = EXT_STRIKE_CLOSE;
        if (close_sym >= 0 && s->prev_char != 0 && s->prev_char != ' '
            && s->prev_char != '\t' && s->prev_char != '\n') {
            lexer->advance(lexer, false);
            lexer->mark_end(lexer);
            if (span_post_close_char_ok(lexer)) {
                span_pop(s);
                return emit_token(s, lexer, (enum InlineExternal)close_sym, c);
            }
            return emit_pending_as_text(s, lexer, valid_symbols, c);
        }
    }

    if (lexer->lookahead == '=' && try_verbatim(s, lexer, valid_symbols)) return true;
    if (lexer->lookahead == '~' && try_code(s, lexer, valid_symbols))     return true;

    /* Combined handlers for '<' and '[' that never fail after consuming the bracket */
    if (lexer->lookahead == '<') {
        if (try_angle_or_ts_active(s, lexer, valid_symbols)) return true;
    }
    /* `_babel_end_open` is valid only in the state directly after a
     * babel call's closing paren, so valid_symbols pinpoints it. */
    if (lexer->lookahead == '[' && valid_symbols[EXT_BABEL_END_OPEN]) {
        lexer->advance(lexer, false);
        lexer->mark_end(lexer);
        int32_t babel_prev = '[';
        while (!lexer->eof(lexer) && lexer->lookahead != '\n'
               && lexer->lookahead != '[') {
            if (lexer->lookahead == ']')
                return emit_token(s, lexer, EXT_BABEL_END_OPEN, '[');
            int32_t babel_c = lexer->lookahead;
            lexer->advance(lexer, false);
            if (crosses_span_close(s, lexer, babel_c, babel_prev))
                return emit_pending_as_text(s, lexer, valid_symbols, '[');
            babel_prev = babel_c;
        }
        return emit_pending_as_text(s, lexer, valid_symbols, '[');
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

    /* Timestamp range separator: `--` directly before a COMPLETE valid
     * timestamp.  The grammar commits to a range after this token, so
     * emitting it in front of a malformed tail would strand the parse;
     * on any mismatch the consumed dash run degrades to plain text. */
    if (lexer->lookahead == '-' && valid_symbols[EXT_TS_RANGE_SEPARATOR]) {
        lexer->advance(lexer, false);
        lexer->mark_end(lexer);
        if (lexer->lookahead != '-')
            return emit_pending_as_text(s, lexer, valid_symbols, '-');
        lexer->advance(lexer, false);
        lexer->mark_end(lexer);                 /* token = `--` */
        int32_t open = lexer->lookahead;
        bool ok = (open == '<' || open == '[');
        if (ok) {
            int32_t close = (open == '<') ? '>' : ']';
            int32_t dg = 0;
            lexer->advance(lexer, false);
            ok = advance_digits(lexer, 4, &dg)
              && lexer->lookahead == '-';
            if (ok) { lexer->advance(lexer, false); ok = advance_digits(lexer, 2, &dg); }
            if (ok && lexer->lookahead == '-') lexer->advance(lexer, false);
            else ok = false;
            if (ok) ok = advance_digits(lexer, 2, &dg);
            if (ok) ok = ts_interior_ok(s, lexer, close);
        }
        if (!ok)
            return emit_pending_as_text(s, lexer, valid_symbols, '-');
        return emit_token(s, lexer, EXT_TS_RANGE_SEPARATOR, '-');
    }

    if (lexer->lookahead == '^' && try_superscript(s, lexer, valid_symbols)) return true;

    if (s->span_depth == 0 && lexer->lookahead == 's' && try_inline_src_block(s, lexer, valid_symbols)) return true;

    if (s->span_depth == 0 && lexer->lookahead == 'c' && try_inline_babel_call(s, lexer, valid_symbols)) return true;

    if (s->span_depth == 0 &&
        (lexer->lookahead >= 'a' && lexer->lookahead <= 'z') &&
        try_link_plain(s, lexer, valid_symbols)) return true;

    int open_sym = -1;
    uint8_t marker = 0;
    /* Emphasis pre-char rule (Emacs `org-emphasis-regexp-components`):
     * BOL, whitespace, one of `('"{[`, or inside an existing span. */
    if (c == '*' && valid_symbols[EXT_BOLD_OPEN]      && span_pre_ok(s)) { open_sym = EXT_BOLD_OPEN;      marker = '*'; }
    else if (c == '/' && valid_symbols[EXT_ITALIC_OPEN]    && span_pre_ok(s)) { open_sym = EXT_ITALIC_OPEN;    marker = '/'; }
    else if (c == '_' && valid_symbols[EXT_UNDERLINE_OPEN] && span_pre_ok(s)) {
        if (valid_symbols[EXT_SUBSCRIPT_TOKEN]) {
            /* Emacs order: underline wins when a valid close exists on
             * the line; otherwise subscript, which additionally needs a
             * non-space pre-char; otherwise literal text. */
            bool sub_pre = !script_pre_blocked(s);
            lexer->advance(lexer, false);
            lexer->mark_end(lexer);        /* every outcome is a 1-char token */
            int32_t first = lexer->lookahead;
            if (first == '{') {
                if (sub_pre && braced_script_ahead(s, lexer))
                    return emit_token(s, lexer, EXT_SUBSCRIPT_TOKEN, '_');
                return emit_pending_as_text(s, lexer, valid_symbols, '_');
            }
            bool ws_first = first == ' ' || first == '\t' || first == '\n'
                         || first == '\r' || lexer->eof(lexer);
            bool script_ok = false, close_ok = false;
            scan_underscore_ahead(s, lexer, &script_ok, &close_ok);
            if (close_ok && !ws_first
                && !(s->span_depth > 0
                     && s->span_stack[s->span_depth - 1] == '_'))
                return open_span(s, lexer, valid_symbols, EXT_UNDERLINE_OPEN, '_');
            if (sub_pre && script_ok)
                return emit_token(s, lexer, EXT_SUBSCRIPT_TOKEN, '_');
            return emit_pending_as_text(s, lexer, valid_symbols, '_');
        }
        open_sym = EXT_UNDERLINE_OPEN; marker = '_';
    }
    else if (c == '+' && valid_symbols[EXT_STRIKE_OPEN]    && span_pre_ok(s)) { open_sym = EXT_STRIKE_OPEN;    marker = '+'; }
    if (open_sym >= 0) {
        lexer->advance(lexer, false);
        lexer->mark_end(lexer);
        int32_t after = lexer->lookahead;
        bool ok = !(after == ' ' || after == '\t' || after == '\n'
                    || after == '\r' || lexer->eof(lexer));
        if (ok && s->span_depth > 0
            && s->span_stack[s->span_depth - 1] == marker) ok = false;
        if (ok) ok = span_close_ahead(s, lexer, (int32_t)marker);
        if (!ok) return emit_pending_as_text(s, lexer, valid_symbols, (int32_t)marker);
        return open_span(s, lexer, valid_symbols, open_sym, marker);
    }

    /* Subscript: placed AFTER span openers so it doesn't interfere with underline */
    if (lexer->lookahead == '_' && try_subscript(s, lexer, valid_symbols)) return true;

    return scan_plain_text_run(s, lexer, valid_symbols, false);
}
