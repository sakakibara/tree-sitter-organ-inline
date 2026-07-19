const NAME_RE = /[A-Za-z0-9_-]+/;

function markup($, open, close) {
  return seq(open, repeat($._span_object), close);
}

function tsBody($) {
  return [
    field('date', $.ts_date),
    optional(field('dayname', $.ts_dayname)),
    optional(field('time', choice($.ts_time, $.ts_time_range))),
    optional(field('repeater', $.ts_repeater)),
    optional(field('alarm',    $.ts_repeater_alarm)),
    optional(field('filter',   $.ts_repeater_filter)),
    optional(field('warning',  $.ts_warning)),
  ];
}

function tsRange(ts, sep) {
  return seq(field('start', ts), sep, field('end', ts));
}

module.exports = grammar({
  name: 'org_inline',
  externals: $ => [
    $._bold_open,      $._bold_close,
    $._italic_open,    $._italic_close,
    $._underline_open, $._underline_close,
    $._strike_open,    $._strike_close,
    $._verbatim_token,
    $._code_token,
    $._plain_text_token,
    $._link_regular_token,
    $._link_plain_token,
    $._link_angle_token,
    $._link_radio_token,
    $._ts_open_active,
    $._ts_close_active,
    $._ts_open_inactive,
    $._ts_close_inactive,
    $._ts_date_token,
    $._ts_dayname_token,
    $._ts_time_token,
    $._ts_time_range_token,
    $._ts_repeater_token,
    $._ts_repeater_alarm_token,
    $._ts_repeater_filter_token,
    $._ts_warning_token,
    $._ts_diary_token,
    $._ts_range_separator,
    $._citation_open,
    $._citation_style_token,
    $._citation_colon,
    $._citation_text_token,
    $._citation_key_token,
    $._citation_separator,
    $._citation_close,
    $._macro_token,
    $._inline_src_block_token,
    $._export_snippet_token,
    $._footnote_ref_token,
    $._target_token,
    $._statistics_cookie_token,
    $._line_break_token,
    $._subscript_token,
    $._superscript_token,
    $._entity_token,
    $._latex_fragment_token,
    $._inline_babel_call_token,
    $._babel_end_open,
  ],
  extras: _ => [],
  rules: {
    inline_content: $ => repeat($._inline_object),

    _inline_object: $ => choice(
      $._span_object,
      $.inline_src_block,
      $.inline_babel_call,
    ),

    /* Inline src blocks and babel calls are top-level-only by design;
     * emphasis spans exclude them so grammar and scanner agree. */
    _span_object: $ => choice(
      $.bold, $.italic, $.underline, $.strike,
      $.verbatim, $.code,
      $.link_regular, $.link_plain, $.link_angle, $.link_radio,
      $.timestamp_range_active, $.timestamp_range_inactive,
      $.timestamp_active, $.timestamp_inactive, $.timestamp_diary,
      $.citation,
      $.macro,
      $.export_snippet,
      $.footnote_ref,
      $.target,
      $.statistics_cookie,
      $.line_break,
      $.subscript,
      $.superscript,
      $.entity,
      $.latex_fragment,
      $.plain_text,
    ),

    bold:      $ => markup($, $._bold_open,      $._bold_close),
    italic:    $ => markup($, $._italic_open,    $._italic_close),
    underline: $ => markup($, $._underline_open, $._underline_close),
    strike:    $ => markup($, $._strike_open,    $._strike_close),

    verbatim: $ => $._verbatim_token,
    code:     $ => $._code_token,

    /* `_link_regular_token` is emitted by the C scanner covering only
     * the leading `[[`. The JS rule below consumes the rest, exposing
     * `target` and (optional) `description` as named children. */
    link_regular: $ => seq(
      $._link_regular_token,
      field('target', $.link_target),
      optional(seq('][', field('description', $.link_description))),
      ']]',
    ),

    /* Link target: a backslash always escapes the following char (stays
     * inside the target, whatever it is), and a bare backslash never
     * terminates or stands alone -- that's what excludes it from the
     * second alternative. Description is the same shape but non-empty.
     * The C scanner's validation guarantees the full `[[...]]` /
     * `[[...][...]]` shape exists. */
    link_target:      $ => /(\\[^\n]|[^\]\\\n])+/,
    link_description: $ => /(\\[^\n]|[^\]\\\n])+/,

    /* Plain URL link (`https://example.com`). Single token, but we
     * alias it as a `target` field for consistency with link_regular. */
    link_plain: $ => field('target',
      alias($._link_plain_token, $.link_target)),

    /* Scanner validates the full shape and emits a token covering
     * only the opening delimiter; the target is lexed here so its
     * text matches the other link kinds (no delimiters). */
    link_angle: $ => seq(
      $._link_angle_token,
      field('target', alias(token.immediate(/[A-Za-z]+:\/\/[^>\n]+/), $.link_target)),
      '>',
    ),

    link_radio: $ => seq(
      $._link_radio_token,
      field('target', alias(token.immediate(/[^<>\[\]\n]+/), $.link_target)),
      '>>>',
    ),

    timestamp_active:   $ => seq($._ts_open_active,   ...tsBody($), $._ts_close_active),
    timestamp_inactive: $ => seq($._ts_open_inactive, ...tsBody($), $._ts_close_inactive),

    ts_date:             $ => $._ts_date_token,
    ts_dayname:          $ => $._ts_dayname_token,
    ts_time:             $ => $._ts_time_token,
    ts_time_range:       $ => $._ts_time_range_token,
    ts_repeater:         $ => $._ts_repeater_token,
    ts_repeater_alarm:   $ => $._ts_repeater_alarm_token,
    ts_repeater_filter:  $ => $._ts_repeater_filter_token,
    ts_warning:          $ => $._ts_warning_token,

    timestamp_diary:     $ => $._ts_diary_token,

    timestamp_range_active:   $ => tsRange($.timestamp_active,   $._ts_range_separator),
    timestamp_range_inactive: $ => tsRange($.timestamp_inactive, $._ts_range_separator),

    /* Emacs org-cite tolerates keyless and empty `;`-chunks (global
     * prefix/suffix, stray separators) as long as at least one chunk
     * carries an `@key`; the scanner's open-time validation enforces
     * that floor, so the rule itself accepts any chunk sequence. */
    citation: $ => seq(
      $._citation_open,
      optional(field('style', $.citation_style)),
      $._citation_colon,
      repeat(seq(optional(field('reference', $.citation_reference)), $._citation_separator)),
      optional(field('reference', $.citation_reference)),
      $._citation_close,
    ),
    citation_reference: $ => choice(
      seq(field('prefix', $.citation_prefix),
          optional(seq(field('key', $.citation_key),
                       optional(field('suffix', $.citation_suffix))))),
      seq(field('key', $.citation_key),
          optional(field('suffix', $.citation_suffix))),
    ),
    citation_style:     $ => $._citation_style_token,
    citation_prefix:    $ => $._citation_text_token,
    citation_suffix:    $ => $._citation_text_token,
    citation_key:       $ => $._citation_key_token,

    /* `_macro_token` is emitted by the C scanner covering only the
     * leading `{{{`. JS rules decompose into `name` and optional
     * comma-separated `arguments`. */
    macro: $ => seq(
      $._macro_token,
      field('name', $.macro_name),
      optional(seq(
        '(',
        optional(field('argument', $.macro_argument)),
        repeat(seq(',', optional(field('argument', $.macro_argument)))),
        ')',
      )),
      '}}}',
    ),

    macro_name:     $ => NAME_RE,
    macro_argument: $ => /(\\[,)]|[^,()}\n])+/,

    /* Inline source block `src_LANG[ARGS]{BODY}`. Scanner emits
     * `_inline_src_block_token` covering `src_`; JS rules pull out
     * the language, optional header args (in `[]`), and body (in `{}`). */
    inline_src_block: $ => seq(
      $._inline_src_block_token,
      field('language', $.inline_src_language),
      optional(seq(
        '[',
        field('header_args', $.inline_src_args),
        ']',
      )),
      '{',
      optional(field('body', $.inline_src_body)),
      '}',
    ),

    inline_src_language: $ => /[A-Za-z0-9_+-]+/,
    inline_src_args:     $ => /[^\]\n]*/,
    inline_src_body:     $ => /(\\\}|[^}\n])+/,

    export_snippet: $ => $._export_snippet_token,

    /* Footnote reference. Three surface forms:
     *   `[fn:label]`        — labelled
     *   `[fn:label:body]`   — labelled with inline definition
     *   `[fn::body]`        — anonymous (empty label) inline definition
     * Scanner emits `_footnote_ref_token` covering only `[fn:`. */
    footnote_ref: $ => seq(
      $._footnote_ref_token,
      optional(field('label', $.footnote_label)),
      optional(seq(':', field('body', $.footnote_body))),
      ']',
    ),

    footnote_label: $ => NAME_RE,
    footnote_body:  $ => /[^\]\n]+/,

    target: $ => $._target_token,

    statistics_cookie: $ => $._statistics_cookie_token,
    line_break:        $ => $._line_break_token,
    subscript:   $ => seq($._subscript_token,   $._script_body),
    superscript: $ => seq($._superscript_token, $._script_body),

    /* Scanner validates the shape and emits the 1-char marker token;
     * the body is lexed here so the marker token never has to rewind. */
    _script_body: $ => token.immediate(choice(
      /\{[^}\n]+\}/,
      /[+-]?[A-Za-z0-9.,\\]*[A-Za-z0-9]/,
    )),

    entity:           $ => $._entity_token,
    latex_fragment:   $ => $._latex_fragment_token,
    /* Inline babel call `call_NAME[INSIDE_HDR](ARGS)[END_HDR]`. */
    inline_babel_call: $ => seq(
      $._inline_babel_call_token,
      field('name', $.inline_call_name),
      optional(seq('[', field('inside_header', alias($._bracket_call_args, $.inline_call_args)), ']')),
      '(',
      field('arguments', $.inline_call_args),
      ')',
      optional(seq($._babel_end_open, field('end_header', alias($._bracket_call_args, $.inline_call_args)), ']')),
    ),

    inline_call_name: $ => NAME_RE,
    /* Paren args stop only at `)` / newline (a `]` inside is data);
     * bracket headers stop only at `]` / newline (a `)` inside is
     * data).  Mirrors what the C scanner validates before committing
     * `call_`. */
    inline_call_args: $ => /[^\n)]*/,
    _bracket_call_args: $ => /[^\]\n]*/,

    plain_text: $ => $._plain_text_token,
  },
});
