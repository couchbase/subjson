/* Copyright (C) 2012-2015 Mark Nunberg.
 *
 * See included LICENSE file for license details.
 */

#include "jsonsl.h"
#include <assert.h>
#include <limits.h>

/* SIMD for locating the end of the simple characters in a string (see
 * jsonsl__str_fastparse()) */
#if !defined(JSONSL_USE_WCHAR) && !defined(JSONSL_USE_METRICS)
#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define JSONSL_STR_NEON 1
#elif defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define JSONSL_STR_SSE2 1
#endif
#endif
#if defined(_MSC_VER) && (defined(JSONSL_STR_NEON) || defined(JSONSL_STR_SSE2))
#include <intrin.h>
#endif
#include <ctype.h>

#ifdef JSONSL_USE_METRICS
#define XMETRICS \
    X(STRINGY_INSIGNIFICANT) \
    X(STRINGY_SLOWPATH) \
    X(ALLOWED_WHITESPACE) \
    X(QUOTE_FASTPATH) \
    X(SPECIAL_FASTPATH) \
    X(SPECIAL_WSPOP) \
    X(SPECIAL_SLOWPATH) \
    X(GENERIC) \
    X(STRUCTURAL_TOKEN) \
    X(SPECIAL_SWITCHFIRST) \
    X(STRINGY_CATCH) \
    X(NUMBER_FASTPATH) \
    X(ESCAPES) \
    X(TOTAL) \

struct jsonsl_metrics_st {
#define X(m) \
    unsigned long metric_##m;
    XMETRICS
#undef X
};

static struct jsonsl_metrics_st GlobalMetrics = { 0 };
static unsigned long GenericCounter[0x100] = { 0 };
static unsigned long StringyCatchCounter[0x100] = { 0 };

#define INCR_METRIC(m) \
    GlobalMetrics.metric_##m++;

#define INCR_GENERIC(c) \
        INCR_METRIC(GENERIC); \
        GenericCounter[c]++; \

#define INCR_STRINGY_CATCH(c) \
    INCR_METRIC(STRINGY_CATCH); \
    StringyCatchCounter[c]++;

JSONSL_API
void jsonsl_dump_global_metrics(void)
{
    int ii;
    printf("JSONSL Metrics:\n");
#define X(m) \
    printf("\t%-30s %20lu (%0.2f%%)\n", #m, GlobalMetrics.metric_##m, \
           (float)((float)(GlobalMetrics.metric_##m/(float)GlobalMetrics.metric_TOTAL)) * 100);
    XMETRICS
#undef X
    printf("Generic Characters:\n");
    for (ii = 0; ii < 0xff; ii++) {
        if (GenericCounter[ii]) {
            printf("\t[ %c ] %lu\n", ii, GenericCounter[ii]);
        }
    }
    printf("Weird string loop\n");
    for (ii = 0; ii < 0xff; ii++) {
        if (StringyCatchCounter[ii]) {
            printf("\t[ %c ] %lu\n", ii, StringyCatchCounter[ii]);
        }
    }
}

#else
#define INCR_METRIC(m)
#define INCR_GENERIC(c)
#define INCR_STRINGY_CATCH(c)
JSONSL_API
void jsonsl_dump_global_metrics(void) { }
#endif /* JSONSL_USE_METRICS */

#define CASE_DIGITS \
case '1': \
case '2': \
case '3': \
case '4': \
case '5': \
case '6': \
case '7': \
case '8': \
case '9': \
case '0':

static unsigned extract_special(unsigned);
static int is_special_end(unsigned);
static int is_allowed_whitespace(unsigned);
static int is_allowed_escape(unsigned);
static int is_hex_digit(unsigned);
static int is_simple_char(unsigned);
static char get_escape_equiv(unsigned);

JSONSL_API
jsonsl_t jsonsl_new(int nlevels)
{
    struct jsonsl_st *jsn = (struct jsonsl_st *)
            calloc(1, sizeof (*jsn) +
                    ( (nlevels-1) * sizeof (struct jsonsl_state_st) )
            );

    jsn->levels_max = nlevels;
    jsn->max_callback_level = -1ULL;
    jsonsl_reset(jsn);
    return jsn;
}

JSONSL_API
void jsonsl_reset(jsonsl_t jsn)
{
    unsigned int ii;
    jsn->tok_last = 0;
    jsn->can_insert = 1;
    jsn->pos = 0;
    jsn->level = 0;
    jsn->stopfl = 0;
    jsn->skip_bytes = 0;
    jsn->skip_members = 0;
    jsn->in_escape = 0;
    jsn->uescape_digits = 0;
    jsn->expecting = 0;

    memset(jsn->stack, 0, (jsn->levels_max * sizeof (struct jsonsl_state_st)));

    for (ii = 0; ii < jsn->levels_max; ii++) {
        jsn->stack[ii].level = ii;
    }
}

JSONSL_API
void jsonsl_destroy(jsonsl_t jsn)
{
    if (jsn) {
        free(jsn);
    }
}


#define FASTPARSE_EXHAUSTED 1
#define FASTPARSE_BREAK 0

/*
 * This function is meant to accelerate string parsing, reducing the main loop's
 * check if we are indeed a string.
 *
 * @param[in,out] bytes_p A pointer to the current buffer (i.e. current
 * position)
 * @param end The end of the buffer
 * @return true if all bytes have been exhausted (and thus the main loop can
 * return), false if a special character was examined which requires greater
 * examination.
 */
static int jsonsl__str_fastparse(const jsonsl_uchar_t** bytes_p,
                                 const jsonsl_uchar_t* end) {
    const jsonsl_uchar_t *bytes = *bytes_p;
#if defined(JSONSL_STR_NEON) || defined(JSONSL_STR_SSE2)
    /* Look at 16 characters at a time for a character which isn't simple
     * (see String_No_Passthrough): a control character (below 0x20), a quote
     * or a backslash. The rest is handled by the loop below. */
    while (end - bytes >= 16) {
#if defined(JSONSL_STR_NEON)
        const uint8x16_t chars = vld1q_u8(bytes);
        const uint8x16_t stop =
                vorrq_u8(vcltq_u8(chars, vdupq_n_u8(0x20)),
                         vorrq_u8(vceqq_u8(chars, vdupq_n_u8('"')),
                                  vceqq_u8(chars, vdupq_n_u8('\\'))));
        /* 4 bits per character */
        const uint64_t mask = vget_lane_u64(
                vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(stop), 4)),
                0);
        if (mask) {
#if defined(_MSC_VER)
            unsigned long idx;
            _BitScanForward64(&idx, mask);
#else
            const int idx = __builtin_ctzll(mask);
#endif
            *bytes_p = bytes + (idx >> 2);
            return FASTPARSE_BREAK;
        }
#else
        const __m128i chars = _mm_loadu_si128((const __m128i*)bytes);
        /* Unsigned chars < 0x20: min(chars, 0x1f) == chars */
        const __m128i stop = _mm_or_si128(
                _mm_cmpeq_epi8(_mm_min_epu8(chars, _mm_set1_epi8(0x1f)), chars),
                _mm_or_si128(_mm_cmpeq_epi8(chars, _mm_set1_epi8('"')),
                             _mm_cmpeq_epi8(chars, _mm_set1_epi8('\\'))));
        const int mask = _mm_movemask_epi8(stop);
        if (mask) {
#if defined(_MSC_VER)
            unsigned long idx;
            _BitScanForward(&idx, (unsigned long)mask);
#else
            const int idx = __builtin_ctz((unsigned)mask);
#endif
            *bytes_p = bytes + idx;
            return FASTPARSE_BREAK;
        }
#endif
        bytes += 16;
    }
#endif
    for (; bytes != end; bytes++) {
        if (
#ifdef JSONSL_USE_WCHAR
                *bytes >= 0x100 ||
#endif /* JSONSL_USE_WCHAR */
                (is_simple_char(*bytes))) {
            INCR_METRIC(TOTAL);
            INCR_METRIC(STRINGY_INSIGNIFICANT);
        } else {
            *bytes_p = bytes;
            return FASTPARSE_BREAK;
        }
    }
    return FASTPARSE_EXHAUSTED;
}

/* Functions exactly like str_fastparse, except it also accepts a 'state'
 * argument, since the number's value is updated in the state. */
static int jsonsl__num_fastparse(const jsonsl_uchar_t** bytes_p,
                                 const jsonsl_uchar_t* end,
                                 struct jsonsl_state_st* state) {
    const jsonsl_uchar_t *bytes = *bytes_p;

    for (; bytes != end; bytes++) {
        jsonsl_uchar_t c = *bytes;
        if (isdigit(c)) {
            INCR_METRIC(TOTAL);
            INCR_METRIC(NUMBER_FASTPATH);
            state->nelem = (state->nelem * 10) + (c - 0x30);
        } else {
            *bytes_p = bytes;
            return FASTPARSE_BREAK;
        }
    }
    return FASTPARSE_EXHAUSTED;
}

/*
 * Skip the run of whitespace following the (whitespace) character at the
 * current position. It isn't inlined, as that slows down the main loop of
 * jsonsl_feed() for documents without whitespace.
 *
 * @param bytes The current position
 * @param end The end of the buffer
 * @return The position of the last whitespace character in the run
 */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#elif defined(_MSC_VER)
__declspec(noinline)
#endif
static const jsonsl_uchar_t* jsonsl__skip_whitespace(
        const jsonsl_uchar_t* bytes, const jsonsl_uchar_t* end) {
    /* Space, <TAB>, <LF> and <CR> (see Allowed_Whitespace) */
    const uint64_t whitespace =
            (1ULL << ' ') | (1ULL << '\t') | (1ULL << '\n') | (1ULL << '\r');
    while (bytes + 1 != end && bytes[1] <= ' ' &&
           ((whitespace >> bytes[1]) & 1)) {
        INCR_METRIC(TOTAL);
        INCR_METRIC(ALLOWED_WHITESPACE);
        bytes++;
    }
    return bytes;
}

/*
 * Skip the literal (true, false or null) which was just pushed if all of it
 * is in the buffer, rather than verifying it one character at a time in the
 * main loop. If it isn't all in the buffer (or doesn't match) the main loop
 * verifies it (and reports the error) as before.
 *
 * @param state The state of the literal
 * @param bytes The position of the first character of the literal
 * @param end The end of the buffer
 * @return The position of the last character of the literal if it was
 *         skipped, otherwise the position of the first character
 */
static const jsonsl_uchar_t* jsonsl__skip_literal(struct jsonsl_state_st* state,
                                                  const jsonsl_uchar_t* bytes,
                                                  const jsonsl_uchar_t* end) {
    const char* literal;
    size_t length;
    size_t ii;
    if (state->special_flags == JSONSL_SPECIALf_TRUE) {
        literal = "true";
        length = 4;
    } else if (state->special_flags == JSONSL_SPECIALf_FALSE) {
        literal = "false";
        length = 5;
    } else {
        literal = "null";
        length = 4;
    }
    if ((size_t)(end - bytes) < length) {
        return bytes;
    }
    for (ii = 1; ii < length; ii++) {
        if (bytes[ii] != (jsonsl_uchar_t)literal[ii]) {
            return bytes;
        }
    }
    state->nescapes = (unsigned int)length; /* STATE_SPECIAL_LENGTH */
    return bytes + length - 1;
}

/*
 * Check if the fast path may insert a value (or an array or object) in the
 * current array or object: one is expected, and there is a level for it.
 */
static JSONSL_INLINE int jsonsl__fast_can_insert(
        jsonsl_t jsn,
        const struct jsonsl_state_st* state,
        unsigned int levels_max) {
    return jsn->can_insert &&
           !(state->type == JSONSL_T_OBJECT && state->nelem % 2 == 0) &&
           jsn->level < levels_max - 1;
}

/*
 * Check if the fast path may insert a string (or a key if is_key is set) in
 * the current array or object.
 */
static JSONSL_INLINE int jsonsl__fast_can_insert_string(
        jsonsl_t jsn,
        const struct jsonsl_state_st* state,
        int is_key,
        unsigned int levels_max) {
    if (state->type == JSONSL_T_OBJECT) {
        if (is_key ? jsn->expecting != '"' : jsn->tok_last != ':') {
            return 0;
        }
    } else if (!jsn->can_insert) {
        /* A string in an array must be the first value, or follow a comma */
        return 0;
    }
    return jsn->level < levels_max - 1;
}

/*
 * Check if the fast path may pop the current array or object at the
 * closing bracket (or brace) close: no callback may be invoked for it, and
 * the bracket matches and is allowed here.
 */
static JSONSL_INLINE int jsonsl__fast_can_pop(
        jsonsl_t jsn,
        const struct jsonsl_state_st* state,
        jsonsl_uchar_t close) {
    if (!state->ignore_callback && jsn->max_callback_level > state->level) {
        return 0;
    }
    if (jsn->tok_last == ',' && jsn->options.allow_trailing_comma == 0) {
        return 0;
    }
    if (close == ']') {
        return state->type == JSONSL_T_LIST;
    }
    return state->type == JSONSL_T_OBJECT && state->nelem % 2 == 0;
}

/*
 * Push a child of the given type in the fast path, at position pos, as the
 * main loop would. The caller sets the fields specific to the type.
 *
 * @return The state of the child
 */
static JSONSL_INLINE struct jsonsl_state_st* jsonsl__fast_push(
        jsonsl_t jsn,
        struct jsonsl_state_st* parent,
        unsigned type,
        size_t pos) {
    struct jsonsl_state_st* child;
    parent->nelem++;
    child = jsn->stack + (++jsn->level);
    child->ignore_callback = parent->ignore_callback;
    child->pos_begin = pos;
    child->type = type;
    return child;
}

/*
 * Pop the string or scalar ending at position pos in the fast path, as the
 * main loop would.
 *
 * @return The state of the parent
 */
static JSONSL_INLINE struct jsonsl_state_st* jsonsl__fast_pop_value(
        jsonsl_t jsn, struct jsonsl_state_st* child, size_t pos) {
    struct jsonsl_state_st* parent;
    child->pos_cur = pos;
    child->nescapes = 0;
    parent = jsn->stack + (--jsn->level);
    parent->pos_cur = pos;
    return parent;
}

/*
 * Find the closing quote of the string which was just pushed, counting the
 * escape sequences in it as the main loop would.
 *
 * @param jsn The parser
 * @param state The state of the string
 * @param[in,out] cur_p The position of the first character of the contents
 *                      of the string, and on return the position of the
 *                      closing quote, or where the main loop must continue
 *                      in the string
 * @param end The end of the buffer
 * @return 1 if the closing quote was found, 0 if the main loop must continue
 *         in the string
 */
static JSONSL_INLINE int jsonsl__fast_string(jsonsl_t jsn,
                                             struct jsonsl_state_st* state,
                                             const jsonsl_uchar_t** cur_p,
                                             const jsonsl_uchar_t* end) {
    const jsonsl_uchar_t* cur = *cur_p;
    int found = 0;
    for (;;) {
        if (jsonsl__str_fastparse(&cur, end) == FASTPARSE_EXHAUSTED) {
            cur = end;
            break;
        }
        if (*cur == '"') {
            found = 1;
            break;
        }
        if (*cur != '\\' || cur + 1 == end || !is_allowed_escape(cur[1])) {
            break;
        }
        if (cur[1] == 'u') {
            /* The main loop handles a \u escape which isn't followed by
             * four hex digits in the buffer (and reports the error) */
            if (jsn->return_UESCAPE || end - cur < 6 || !is_hex_digit(cur[2]) ||
                !is_hex_digit(cur[3]) || !is_hex_digit(cur[4]) ||
                !is_hex_digit(cur[5])) {
                break;
            }
            state->nescapes++;
            cur += 6;
            continue;
        }
        state->nescapes++;
        cur += 2;
    }
    *cur_p = cur;
    return found;
}

/*
 * Scan the literal (true, false or null) starting at *cur_p.
 *
 * @param[in,out] cur_p The position of the first character of the literal,
 *                      and on return the position of the character
 *                      following it (if the literal was scanned)
 * @param end The end of the buffer
 * @param flags The special flags of the first character
 * @return 1 if the literal was scanned, 0 if the main loop must handle it
 *         (it doesn't match, or the following character isn't in the
 *         buffer)
 */
static JSONSL_INLINE int jsonsl__scan_literal(const jsonsl_uchar_t** cur_p,
                                              const jsonsl_uchar_t* end,
                                              unsigned flags) {
    const jsonsl_uchar_t* cur = *cur_p;
    const char* literal = "null";
    size_t length = 4;
    size_t ii;
    if (flags == JSONSL_SPECIALf_TRUE) {
        literal = "true";
    } else if (flags == JSONSL_SPECIALf_FALSE) {
        literal = "false";
        length = 5;
    }
    if ((size_t)(end - cur) <= length) {
        return 0;
    }
    for (ii = 1; ii < length; ii++) {
        if (cur[ii] != (jsonsl_uchar_t)literal[ii]) {
            return 0;
        }
    }
    *cur_p = cur + length;
    return 1;
}

/*
 * Scan the number starting at *cur_p with the number state machine of the
 * main loop, and compute the special flags and value it would have set.
 *
 * @param[in,out] cur_p The position of the first character of the number,
 *                      and on return the position of the character
 *                      following it (if the number was scanned)
 * @param end The end of the buffer
 * @param[in,out] flags_p The special flags of the first character, and on
 *                        return the special flags of the number
 * @param[out] value_p The value of the number (if it is an integer)
 * @return 1 if the number was scanned, 0 if the main loop must handle it
 *         (an unusual form, an error, or the following character isn't in
 *         the buffer)
 */
static JSONSL_INLINE int jsonsl__scan_number(const jsonsl_uchar_t** cur_p,
                                             const jsonsl_uchar_t* end,
                                             unsigned* flags_p,
                                             uint64_t* value_p) {
    const jsonsl_uchar_t* cur = *cur_p;
    unsigned flags = *flags_p;
    unsigned num_last = flags == JSONSL_SPECIALf_UNSIGNED ? '1' : '-';
    uint64_t value = 0;
    if (flags == JSONSL_SPECIALf_UNSIGNED) {
        value = *cur - '0';
    }
    for (cur++;; cur++) {
        unsigned digit;
        if (cur == end) {
            return 0;
        }
        digit = (unsigned)*cur - '0';
        if (flags == JSONSL_SPECIALf_UNSIGNED ||
            flags == JSONSL_SPECIALf_SIGNED) {
            if (digit < 10) {
                value = (value * 10) + digit;
                continue;
            }
        } else if (flags == JSONSL_SPECIALf_DASH) {
            if (digit >= 10) {
                return 0;
            }
            if (digit == 0) {
                flags = JSONSL_SPECIALf_ZERO | JSONSL_SPECIALf_SIGNED;
            } else {
                flags = JSONSL_SPECIALf_SIGNED;
                value = digit;
            }
            continue;
        } else if ((flags & ~JSONSL_SPECIALf_SIGNED) == JSONSL_SPECIALf_ZERO) {
            /* A leading zero, which may follow a minus sign */
            if (digit < 10) {
                return 0;
            }
            flags = (flags & JSONSL_SPECIALf_SIGNED) ? JSONSL_SPECIALf_SIGNED
                                                     : JSONSL_SPECIALf_UNSIGNED;
        } else if (!(flags & JSONSL_SPECIALf_NUMERIC)) {
            return 0;
        }
        if (digit < 10) {
            num_last = '1';
        } else if (*cur == '.') {
            if (flags & (JSONSL_SPECIALf_FLOAT | JSONSL_SPECIALf_EXPONENT)) {
                return 0;
            }
            flags |= JSONSL_SPECIALf_FLOAT;
            num_last = '.';
        } else if (*cur == 'e' || *cur == 'E') {
            if ((flags & JSONSL_SPECIALf_EXPONENT) || num_last == '.') {
                return 0;
            }
            flags |= JSONSL_SPECIALf_EXPONENT;
            num_last = 'e';
        } else if (*cur == '-' || *cur == '+') {
            if (num_last != 'e') {
                return 0;
            }
            num_last = '-';
        } else {
            break;
        }
    }
    /* The check at the end of a number. The loop can't end with a dash
     * (which must be followed by a digit) or a leading zero (whose flag is
     * cleared at the following character, like in the main loop, so -0 is
     * signed), so only a fraction or exponent can be incomplete: 1. and
     * 1e+ are left to the main loop to report. */
    if (flags != JSONSL_SPECIALf_UNSIGNED && flags != JSONSL_SPECIALf_SIGNED &&
        num_last != '1') {
        return 0;
    }
    *cur_p = cur;
    *flags_p = flags;
    *value_p = value;
    return 1;
}

/*
 * Fast path of jsonsl_feed() for the tokens in an array or object, used
 * while no callbacks can be invoked for them (they are deeper than
 * max_callback_level, or ignore_callback is set). It handles a whole token
 * (string, key, number, literal, bracket, comma, colon) per step rather than
 * a character per iteration of the main loop, and leaves the parser in
 * exactly the state the main loop would have left it in.
 *
 * Anything else (errors, escape sequences it doesn't handle, numbers in an
 * unusual form, tokens which don't end in the buffer, or tokens for which
 * a callback may be invoked) is left to the main loop: the fast path
 * returns the position of the character the main loop must continue with,
 * with the parser in the state the main loop would have had at that
 * position.
 *
 * @param jsn The parser
 * @param[in,out] state_p The current state (an array or object)
 * @param cur The current position
 * @param end The end of the buffer
 * @param bytes The beginning of the buffer
 * @param pos_bytes The position of the beginning of the buffer
 * @return The position of the character the main loop must process next
 *         (end if the whole buffer was processed)
 */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#elif defined(_MSC_VER)
__declspec(noinline)
#endif
static const jsonsl_uchar_t* jsonsl__feed_tokens(jsonsl_t jsn,
                                                 const jsonsl_uchar_t* cur,
                                                 const jsonsl_uchar_t* end,
                                                 const jsonsl_uchar_t* bytes,
                                                 size_t pos_bytes) {
#define FAST_POS(ptr) (pos_bytes + (size_t)((ptr) - bytes))
    /* Space, <TAB>, <LF> and <CR> (see Allowed_Whitespace) */
    const uint64_t whitespace =
            (1ULL << ' ') | (1ULL << '\t') | (1ULL << '\n') | (1ULL << '\r');
#define FAST_IS_WS(ch) ((ch) <= ' ' && ((whitespace >> (ch)) & 1))
    /* The characters which may follow a number or literal handled here,
     * which the main loop handles the same way whether or not they follow
     * a number or literal */
#define FAST_IS_VALUE_END(ch) \
    (FAST_IS_WS(ch) || (ch) == ',' || (ch) == ']' || (ch) == '}')
    struct jsonsl_state_st* state = jsn->stack + jsn->level;
    const unsigned int levels_max = jsn->levels_max;

    while (cur != end) {
        const jsonsl_uchar_t ch = *cur;
        if (state->type != JSONSL_T_OBJECT && state->type != JSONSL_T_LIST) {
            break;
        }
        /* No callbacks may be invoked for the children */
        if (!state->ignore_callback &&
            jsn->max_callback_level > state->level + 1) {
            break;
        }
        if (FAST_IS_WS(ch)) {
            do {
                cur++;
            } while (cur != end && FAST_IS_WS(*cur));
            continue;
        }
        switch (ch) {
        case ',':
            if (jsn->expecting != ',') {
                goto GT_BAIL;
            }
            if (state->type != JSONSL_T_OBJECT) {
                jsn->can_insert = 1;
            }
            jsn->tok_last = ',';
            jsn->expecting = '"';
            break;

        case ':':
            if (jsn->expecting != ':') {
                goto GT_BAIL;
            }
            jsn->tok_last = ':';
            jsn->can_insert = 1;
            jsn->expecting = '"';
            break;

        case '{':
        case '[':
            if (!jsonsl__fast_can_insert(jsn, state, levels_max)) {
                goto GT_BAIL;
            }
            state = jsonsl__fast_push(jsn, state, ch, FAST_POS(cur));
            state->nelem = 0;
            jsn->can_insert = 1;
            if (ch == '{') {
                jsn->expecting = '"';
            }
            jsn->tok_last = 0;
            break;

        case '}':
        case ']':
            if (!jsonsl__fast_can_pop(jsn, state, ch)) {
                goto GT_BAIL;
            }
            jsn->can_insert = 0;
            jsn->level--;
            jsn->expecting = ',';
            jsn->tok_last = 0;
            state = jsn->stack + jsn->level;
            state->pos_cur = FAST_POS(cur);
            break;

        case '"': {
            const int is_key =
                    state->type == JSONSL_T_OBJECT && state->nelem % 2 == 0;
            if (!jsonsl__fast_can_insert_string(
                        jsn, state, is_key, levels_max)) {
                goto GT_BAIL;
            }
            jsn->can_insert = 0;
            jsn->expecting = is_key ? ':' : ',';
            jsn->tok_last = 0;
            state = jsonsl__fast_push(jsn,
                                      state,
                                      is_key ? JSONSL_T_HKEY : JSONSL_T_STRING,
                                      FAST_POS(cur));
            cur++;
            /* From here on the main loop may continue at any character in
             * the string */
            if (!jsonsl__fast_string(jsn, state, &cur, end)) {
                goto GT_BAIL;
            }
            state = jsonsl__fast_pop_value(jsn, state, FAST_POS(cur));
            break;
        }

        case '-':
        case '0':
        case '1':
        case '2':
        case '3':
        case '4':
        case '5':
        case '6':
        case '7':
        case '8':
        case '9':
        case 't':
        case 'f':
        case 'n': {
            /* Find the end of the value (and the flags and value the main
             * loop would have set) before pushing it */
            unsigned flags = extract_special(ch);
            uint64_t value = 0;
            const jsonsl_uchar_t* value_end = cur;
            int scanned;
            if (!jsonsl__fast_can_insert(jsn, state, levels_max)) {
                goto GT_BAIL;
            }
            if (flags & (JSONSL_SPECIALf_TRUE | JSONSL_SPECIALf_FALSE |
                         JSONSL_SPECIALf_NULL)) {
                scanned = jsonsl__scan_literal(&value_end, end, flags);
                value = flags == JSONSL_SPECIALf_TRUE ? 1 : 0;
            } else {
                scanned = jsonsl__scan_number(&value_end, end, &flags, &value);
            }
            if (!scanned || !FAST_IS_VALUE_END(*value_end)) {
                goto GT_BAIL;
            }
            state = jsonsl__fast_push(
                    jsn, state, JSONSL_T_SPECIAL, FAST_POS(cur));
            state->special_flags = flags;
            state->nelem = value;
            state = jsonsl__fast_pop_value(jsn, state, FAST_POS(value_end));
            /* As SPECIAL_POP: a comma must follow the value */
            jsn->tok_last = 0;
            jsn->expecting = ',';
            jsn->can_insert = 0;
            /* The character following the value is processed next */
            cur = value_end;
            continue;
        }

        default:
            goto GT_BAIL;
        }
        cur++;
    }
GT_BAIL:
    return cur;
#undef FAST_POS
#undef FAST_IS_WS
#undef FAST_IS_VALUE_END
}

JSONSL_API
void
jsonsl_feed(jsonsl_t jsn, const jsonsl_char_t *bytes, size_t nbytes)
{
/* The position of the current character. It is derived from the pointer
 * rather than kept up to date in jsn->pos for every character; jsn->pos is
 * only updated (SYNC_POS) before invoking a callback and when returning,
 * so a change made to jsn->pos by a callback is not carried forward (see
 * jsonsl_st::pos). */
#define CUR_POS (pos_begin_feed + (size_t)(c - (const jsonsl_uchar_t*)bytes))
#define SYNC_POS jsn->pos = CUR_POS

#define INVOKE_ERROR(eb)                                                \
    SYNC_POS;                                                           \
    if (jsn->error_callback(jsn, JSONSL_ERROR_##eb, state, (char*)c)) { \
        goto GT_AGAIN;                                                  \
    }                                                                   \
    return;

#define STACK_PUSH                                                       \
    if (jsn->level >= (levels_max - 1)) {                                \
        SYNC_POS;                                                        \
        jsn->error_callback(                                             \
                jsn, JSONSL_ERROR_LEVELS_EXCEEDED, state, (char*)c);     \
        return;                                                          \
    }                                                                    \
    state = jsn->stack + (++jsn->level);                                 \
    state->ignore_callback = jsn->stack[jsn->level - 1].ignore_callback; \
    state->pos_begin = CUR_POS;

/* Skip to the closing quote of the string just pushed, if requested by
 * the PUSH callback (see jsonsl_st::skip_bytes). The closing quote is
 * processed as normal (popping the string). */
#define SKIP_STRING_CONTENTS            \
    if (jsn->skip_bytes) {              \
        size_t skip = jsn->skip_bytes;  \
        jsn->skip_bytes = 0;            \
        if (skip < (size_t)(end - c)) { \
            c += skip - 1;              \
        }                               \
    }

#define STACK_POP_NOPOS       \
    state->pos_cur = CUR_POS; \
    state = jsn->stack + (--jsn->level);

#define STACK_POP    \
    STACK_POP_NOPOS; \
    state->pos_cur = CUR_POS;

#define CALLBACK_AND_POP_NOPOS(T) \
    state->pos_cur = CUR_POS;     \
    DO_CALLBACK(T, POP);          \
    state->nescapes = 0;          \
    state = jsn->stack + (--jsn->level);

#define CALLBACK_AND_POP(T)    \
    CALLBACK_AND_POP_NOPOS(T); \
    state->pos_cur = CUR_POS;

/* A value can't directly follow the special: a comma must come first */
#define SPECIAL_POP            \
    CALLBACK_AND_POP(SPECIAL); \
    jsn->expecting = 0;        \
    jsn->tok_last = 0;         \
    jsn->can_insert = 0;

#define CUR_CHAR (*(jsonsl_uchar_t*)c)

#define DO_CALLBACK(T, action)                                              \
    if (jsn->call_##T && jsn->max_callback_level > state->level &&          \
        state->ignore_callback == 0) {                                      \
        SYNC_POS;                                                           \
        if (jsn->action_callback_##action) {                                \
            jsn->action_callback_##action(                                  \
                    jsn, JSONSL_ACTION_##action, state, (jsonsl_char_t*)c); \
        } else if (jsn->action_callback) {                                  \
            jsn->action_callback(                                           \
                    jsn, JSONSL_ACTION_##action, state, (jsonsl_char_t*)c); \
        }                                                                   \
        if (jsn->stopfl) {                                                  \
            return;                                                         \
        }                                                                   \
    }

    /**
     * Verifies that we are able to insert the (non-string) item into a hash.
     */
#define ENSURE_HVAL \
    if (state->nelem % 2 == 0 && state->type == JSONSL_T_OBJECT) { \
        INVOKE_ERROR(HKEY_EXPECTED); \
    }

/* lit must be a string literal; the bounds check stops a character which
 * matches the terminating NUL from moving the index past its end */
#define VERIFY_SPECIAL(lit)                              \
    if (CUR_POS - state->pos_begin >= sizeof(lit) - 1 || \
        CUR_CHAR != (lit)[CUR_POS - state->pos_begin]) { \
        INVOKE_ERROR(SPECIAL_EXPECTED);                  \
    }

#define STATE_SPECIAL_LENGTH \
    (state)->nescapes

#define IS_NORMAL_NUMBER \
    ((state)->special_flags == JSONSL_SPECIALf_UNSIGNED || \
        (state)->special_flags == JSONSL_SPECIALf_SIGNED)

#define STATE_NUM_LAST jsn->tok_last

#define CONTINUE_NEXT_CHAR() continue

/* Check if the tokens of the current array or object can be handled by the
 * fast path (no callbacks may be invoked for them) */
#define CAN_FAST_TOKENS                                                  \
    ((state->type == JSONSL_T_OBJECT || state->type == JSONSL_T_LIST) && \
     (state->ignore_callback ||                                          \
      jsn->max_callback_level <= state->level + 1) &&                    \
     !jsn->options.disable_token_fast_path)

/* Continue with the fast path after the current character if possible.
 * It is invoked from a single place outside the main loop, as calling it
 * from every token boundary made the main loop slower. */
#define FAST_TOKENS()        \
    if (CAN_FAST_TOKENS) {   \
        c++;                 \
        goto GT_FAST_TOKENS; \
    }

    const jsonsl_uchar_t *c = (jsonsl_uchar_t*)bytes;
    const jsonsl_uchar_t* const end = c + nbytes;
    const size_t pos_begin_feed = jsn->pos;
    size_t levels_max = jsn->levels_max;
    struct jsonsl_state_st *state = jsn->stack + jsn->level;
    jsn->base = bytes;

GT_FAST_TOKENS:
    if (c != end && CAN_FAST_TOKENS) {
        c = jsonsl__feed_tokens(
                jsn, c, end, (const jsonsl_uchar_t*)bytes, pos_begin_feed);
        state = jsn->stack + jsn->level;
    }
    for (; c != end; c++) {
        unsigned state_type;
        INCR_METRIC(TOTAL);

        GT_AGAIN:
        state_type = state->type;
        /* Most common type is typically a string: */
        if (state_type & JSONSL_Tf_STRINGY) {
            /* Special escape handling for some stuff */
            if (jsn->in_escape) {
                if (jsn->uescape_digits) {
                    /* A \u escape must be followed by four hex digits.
                     * They're checked here rather than when the escape is
                     * decoded, as most strings are never decoded. */
                    if (!is_hex_digit(CUR_CHAR)) {
                        INVOKE_ERROR(UESCAPE_TOOSHORT);
                    }
                    if (--jsn->uescape_digits == 0) {
                        jsn->in_escape = 0;
                    }
                    CONTINUE_NEXT_CHAR();
                }
                jsn->in_escape = 0;
                if (!is_allowed_escape(CUR_CHAR)) {
                    INVOKE_ERROR(ESCAPE_INVALID);
                } else if (CUR_CHAR == 'u') {
                    /* Stay in the escape for its hex digits */
                    jsn->in_escape = 1;
                    jsn->uescape_digits = 4;
                    DO_CALLBACK(UESCAPE, UESCAPE);
                    if (jsn->return_UESCAPE) {
                        /* The 'u' has been consumed (the parser now expects
                         * the hex digits), so parsing continues after it:
                         * feeding the 'u' again would be taken as an
                         * invalid hex digit */
                        jsn->pos = CUR_POS + 1;
                        return;
                    }
                }
                CONTINUE_NEXT_CHAR();
            }

            if (jsonsl__str_fastparse(&c, end) == FASTPARSE_EXHAUSTED) {
                jsn->pos = pos_begin_feed + nbytes;
                return;
            } else {
                if (CUR_CHAR == '"') {
                    goto GT_QUOTE;
                } else if (CUR_CHAR == '\\') {
                    goto GT_ESCAPE;
                } else {
                    INVOKE_ERROR(WEIRD_WHITESPACE);
                }
            }
            INCR_METRIC(STRINGY_SLOWPATH);

        } else if (state_type == JSONSL_T_SPECIAL) {
            /* Fast track for signed/unsigned */
            if (IS_NORMAL_NUMBER) {
                if (jsonsl__num_fastparse(&c, end, state) ==
                    FASTPARSE_EXHAUSTED) {
                    jsn->pos = pos_begin_feed + nbytes;
                    return;
                } else {
                    goto GT_SPECIAL_NUMERIC;
                }
            } else if (state->special_flags == JSONSL_SPECIALf_DASH) {
                if (!isdigit(CUR_CHAR)) {
                    INVOKE_ERROR(INVALID_NUMBER);
                }

                if (CUR_CHAR == '0') {
                    state->special_flags = JSONSL_SPECIALf_ZERO|JSONSL_SPECIALf_SIGNED;
                } else if (isdigit(CUR_CHAR)) {
                    state->special_flags = JSONSL_SPECIALf_SIGNED;
                    state->nelem = CUR_CHAR - 0x30;
                } else {
                    INVOKE_ERROR(INVALID_NUMBER);
                }
                CONTINUE_NEXT_CHAR();

            } else if ((state->special_flags & ~JSONSL_SPECIALf_SIGNED) ==
                       JSONSL_SPECIALf_ZERO) {
                /* A leading zero, which may follow a minus sign: 0, -0 and
                 * 0.5 are valid, 01 and -01 aren't */
                if (isdigit(CUR_CHAR)) {
                    /* Following a zero! */
                    INVOKE_ERROR(INVALID_NUMBER);
                }
                /* Unset the 'zero' flag: */
                if (state->special_flags & JSONSL_SPECIALf_SIGNED) {
                    state->special_flags = JSONSL_SPECIALf_SIGNED;
                } else {
                    state->special_flags = JSONSL_SPECIALf_UNSIGNED;
                }
                goto GT_SPECIAL_NUMERIC;
            }

            if (state->special_flags & JSONSL_SPECIALf_NUMERIC) {
                GT_SPECIAL_NUMERIC:
                switch (CUR_CHAR) {
                CASE_DIGITS
                    STATE_NUM_LAST = '1';
                    CONTINUE_NEXT_CHAR();

                case '.':
                    /* There can only be one fraction, before the exponent:
                     * 1.5e3 is valid, 1.2.3, 1e5.3 and 1e.5 aren't */
                    if (state->special_flags &
                        (JSONSL_SPECIALf_FLOAT | JSONSL_SPECIALf_EXPONENT)) {
                        INVOKE_ERROR(INVALID_NUMBER);
                    }
                    state->special_flags |= JSONSL_SPECIALf_FLOAT;
                    STATE_NUM_LAST = '.';
                    CONTINUE_NEXT_CHAR();

                case 'e':
                case 'E':
                    /* The fraction (if any) must have a digit: 1.0e5 is
                     * valid, 1.e5 isn't */
                    if ((state->special_flags & JSONSL_SPECIALf_EXPONENT) ||
                        STATE_NUM_LAST == '.') {
                        INVOKE_ERROR(INVALID_NUMBER);
                    }
                    state->special_flags |= JSONSL_SPECIALf_EXPONENT;
                    STATE_NUM_LAST = 'e';
                    CONTINUE_NEXT_CHAR();

                case '-':
                case '+':
                    if (STATE_NUM_LAST != 'e') {
                        INVOKE_ERROR(INVALID_NUMBER);
                    }
                    STATE_NUM_LAST = '-';
                    CONTINUE_NEXT_CHAR();

                default:
                    if (is_special_end(CUR_CHAR)) {
                        goto GT_SPECIAL_POP;
                    }
                    INVOKE_ERROR(INVALID_NUMBER);
                    break;
                }
            }
            /* else if (!NUMERIC) */
            if (!is_special_end(CUR_CHAR)) {
                STATE_SPECIAL_LENGTH++;

                /* Verify TRUE, FALSE, NULL */
                if (state->special_flags == JSONSL_SPECIALf_TRUE) {
                    VERIFY_SPECIAL("true");
                } else if (state->special_flags == JSONSL_SPECIALf_FALSE) {
                    VERIFY_SPECIAL("false");
                } else if (state->special_flags == JSONSL_SPECIALf_NULL) {
                    VERIFY_SPECIAL("null");
                }
                INCR_METRIC(SPECIAL_FASTPATH);
                CONTINUE_NEXT_CHAR();
            }

            GT_SPECIAL_POP:
            if (IS_NORMAL_NUMBER) {
                /* Nothing */
            } else if (state->special_flags == JSONSL_SPECIALf_ZERO ||
                    state->special_flags == (JSONSL_SPECIALf_ZERO|JSONSL_SPECIALf_SIGNED)) {
                /* 0 is unsigned! */
                state->special_flags = JSONSL_SPECIALf_UNSIGNED;
            } else if (state->special_flags == JSONSL_SPECIALf_DASH) {
                /* Still in dash! */
                INVOKE_ERROR(INVALID_NUMBER);
            } else if (state->special_flags & JSONSL_SPECIALf_NUMERIC) {
                /* Check that we're not at the end of a token */
                if (STATE_NUM_LAST != '1') {
                    INVOKE_ERROR(INVALID_NUMBER);
                }
            } else if (state->special_flags == JSONSL_SPECIALf_TRUE) {
                if (STATE_SPECIAL_LENGTH != 4) {
                    INVOKE_ERROR(SPECIAL_INCOMPLETE);
                }
                state->nelem = 1;
            } else if (state->special_flags == JSONSL_SPECIALf_FALSE) {
                if (STATE_SPECIAL_LENGTH != 5) {
                    INVOKE_ERROR(SPECIAL_INCOMPLETE);
                }
            } else if (state->special_flags == JSONSL_SPECIALf_NULL) {
                if (STATE_SPECIAL_LENGTH != 4) {
                    INVOKE_ERROR(SPECIAL_INCOMPLETE);
                }
            }
            SPECIAL_POP;
            jsn->expecting = ',';
            if (is_allowed_whitespace(CUR_CHAR)) {
                CONTINUE_NEXT_CHAR();
            }
            /**
             * This works because we have a non-whitespace token
             * which is not a special token. If this is a structural
             * character then it will be gracefully handled by the
             * switch statement. Otherwise it will default to the 'special'
             * state again,
             */
            goto GT_STRUCTURAL_TOKEN;
        } else if (is_allowed_whitespace(CUR_CHAR)) {
            INCR_METRIC(ALLOWED_WHITESPACE);
            /* So we're not special. Harmless insignificant whitespace
             * passthrough. Skip the whole run of it here rather than going
             * through the checks above for every character.
             */
            c = jsonsl__skip_whitespace(c, end);
            CONTINUE_NEXT_CHAR();
        } else if (extract_special(CUR_CHAR)) {
            /* not a string, whitespace, or structural token. must be special */
            goto GT_SPECIAL_BEGIN;
        }

        INCR_GENERIC(CUR_CHAR);

        if (CUR_CHAR == '"') {
            /* A string in an array (or at the root) must be the first
             * value, or follow a comma (object keys and values are checked
             * with expecting). The closing quote of a string jumps to
             * GT_QUOTE directly. */
            if ((state_type == JSONSL_T_LIST || state_type == JSONSL_T_ROOT) &&
                !jsn->can_insert) {
                INVOKE_ERROR(CANT_INSERT);
            }
            GT_QUOTE:
            jsn->can_insert = 0;
            switch (state_type) {

            /* the end of a string or hash key */
            case JSONSL_T_STRING:
                CALLBACK_AND_POP(STRING);
                CONTINUE_NEXT_CHAR();
            case JSONSL_T_HKEY:
                CALLBACK_AND_POP(HKEY);
                CONTINUE_NEXT_CHAR();

            case JSONSL_T_OBJECT:
                state->nelem++;
                if ( (state->nelem-1) % 2 ) {
                    /* Odd, this must be a hash value */
                    if (jsn->tok_last != ':') {
                        INVOKE_ERROR(MISSING_TOKEN);
                    }
                    jsn->expecting = ','; /* Can't figure out what to expect next */
                    jsn->tok_last = 0;

                    STACK_PUSH;
                    state->type = JSONSL_T_STRING;
                    DO_CALLBACK(STRING, PUSH);
                    SKIP_STRING_CONTENTS;

                } else {
                    /* hash key */
                    if (jsn->expecting != '"') {
                        INVOKE_ERROR(STRAY_TOKEN);
                    }
                    jsn->tok_last = 0;
                    jsn->expecting = ':';

                    STACK_PUSH;
                    state->type = JSONSL_T_HKEY;
                    DO_CALLBACK(HKEY, PUSH);
                }
                CONTINUE_NEXT_CHAR();

            case JSONSL_T_LIST:
            case JSONSL_T_ROOT:
                /* A string is a valid root value, like a number or literal */
                state->nelem++;
                STACK_PUSH;
                state->type = JSONSL_T_STRING;
                jsn->expecting = ',';
                jsn->tok_last = 0;
                DO_CALLBACK(STRING, PUSH);
                SKIP_STRING_CONTENTS;
                CONTINUE_NEXT_CHAR();

            case JSONSL_T_SPECIAL:
                INVOKE_ERROR(STRAY_TOKEN);
                break;

            default:
                INVOKE_ERROR(STRING_OUTSIDE_CONTAINER);
                break;
            } /* switch(state->type) */
        } else if (CUR_CHAR == '\\') {
            GT_ESCAPE:
            INCR_METRIC(ESCAPES);
        /* Escape */
            if ( (state->type & JSONSL_Tf_STRINGY) == 0 ) {
                INVOKE_ERROR(ESCAPE_OUTSIDE_STRING);
            }
            state->nescapes++;
            jsn->in_escape = 1;
            CONTINUE_NEXT_CHAR();
        } /* " or \ */

        GT_STRUCTURAL_TOKEN:
        switch (CUR_CHAR) {
        case ':':
            INCR_METRIC(STRUCTURAL_TOKEN);
            if (jsn->expecting != CUR_CHAR) {
                INVOKE_ERROR(STRAY_TOKEN);
            }
            jsn->tok_last = ':';
            jsn->can_insert = 1;
            jsn->expecting = '"';
            CONTINUE_NEXT_CHAR();

        case ',':
            INCR_METRIC(STRUCTURAL_TOKEN);
            /**
             * The comma is one of the more generic tokens.
             * In the context of an OBJECT, the can_insert flag
             * should never be set, and no other action is
             * necessary.
             */
            if (jsn->expecting != CUR_CHAR) {
                /* make this branch execute only when we haven't manually
                 * just placed the ',' in the expecting register.
                 */
                INVOKE_ERROR(STRAY_TOKEN);
            }

            if (state->type == JSONSL_T_OBJECT) {
                /* end of hash value, expect a string as a hash key */
                jsn->expecting = '"';
            } else {
                jsn->can_insert = 1;
            }

            jsn->tok_last = ',';
            jsn->expecting = '"';
            FAST_TOKENS();
            CONTINUE_NEXT_CHAR();

            /* new list or object */
            /* hashes are more common */
        case '{':
        case '[':
            INCR_METRIC(STRUCTURAL_TOKEN);
            if (!jsn->can_insert) {
                INVOKE_ERROR(CANT_INSERT);
            }

            ENSURE_HVAL;
            state->nelem++;

            STACK_PUSH;
            /* because the constants match the opening delimiters, we can do this: */
            state->type = CUR_CHAR;
            state->nelem = 0;
            jsn->can_insert = 1;
            if (CUR_CHAR == '{') {
                /* If we're a hash, we expect a key first, which is quouted */
                jsn->expecting = '"';
            }
            if (CUR_CHAR == JSONSL_T_OBJECT) {
                DO_CALLBACK(OBJECT, PUSH);
            } else {
                DO_CALLBACK(LIST, PUSH);
            }
            if (jsn->skip_bytes) {
                size_t skip = jsn->skip_bytes;
                size_t members = jsn->skip_members;
                jsn->skip_bytes = 0;
                jsn->skip_members = 0;
                /* The closing bracket must be within this buffer, otherwise
                 * ignore the request and parse the container as normal */
                if (skip < (size_t)(end - c) && members) {
                    /* Continue at the comma (or closing bracket) following
                     * the skipped elements, as if they had been parsed */
                    c += skip - 1;
                    state->nelem = state->type == JSONSL_T_OBJECT ? members * 2
                                                                  : members;
                    jsn->can_insert = 0;
                    jsn->expecting = ',';
                    jsn->tok_last = 0;
                    CONTINUE_NEXT_CHAR();
                }
                if (skip < (size_t)(end - c)) {
                    c += skip;
                    jsn->can_insert = 0;
                    jsn->level--;
                    jsn->expecting = ',';
                    jsn->tok_last = 0;
                    state = jsn->stack + jsn->level;
                    state->pos_cur = CUR_POS;
                    CONTINUE_NEXT_CHAR();
                }
            }
            jsn->tok_last = 0;
            FAST_TOKENS();
            CONTINUE_NEXT_CHAR();

            /* closing of list or object */
        case '}':
        case ']':
            INCR_METRIC(STRUCTURAL_TOKEN);
            if (jsn->tok_last == ',' && jsn->options.allow_trailing_comma == 0) {
                INVOKE_ERROR(TRAILING_COMMA);
            }

            jsn->can_insert = 0;
            jsn->level--;
            jsn->expecting = ',';
            jsn->tok_last = 0;
            if (CUR_CHAR == ']') {
                if (state->type != '[') {
                    INVOKE_ERROR(BRACKET_MISMATCH);
                }
                DO_CALLBACK(LIST, POP);
            } else {
                if (state->type != '{') {
                    INVOKE_ERROR(BRACKET_MISMATCH);
                } else if (state->nelem && state->nelem % 2 != 0) {
                    INVOKE_ERROR(VALUE_EXPECTED);
                }
                DO_CALLBACK(OBJECT, POP);
            }
            state = jsn->stack + jsn->level;
            state->pos_cur = CUR_POS;
            CONTINUE_NEXT_CHAR();

        default:
            GT_SPECIAL_BEGIN:
            /**
             * Not a string, not a structural token, and not benign whitespace.
             * Technically we should iterate over the character always, but since
             * we are not doing full numerical/value decoding anyway (but only hinting),
             * we only check upon entry.
             */
            if (state->type != JSONSL_T_SPECIAL) {
                int special_flags = extract_special(CUR_CHAR);
                if (!special_flags) {
                    /**
                     * Try to do some heuristics here anyway to figure out what kind of
                     * error this is. The 'special' case is a fallback scenario anyway.
                     */
                    if (CUR_CHAR == '\0') {
                        INVOKE_ERROR(FOUND_NULL_BYTE);
                    } else if (CUR_CHAR < 0x20) {
                        INVOKE_ERROR(WEIRD_WHITESPACE);
                    } else {
                        INVOKE_ERROR(SPECIAL_EXPECTED);
                    }
                }
                ENSURE_HVAL;
                state->nelem++;
                if (!jsn->can_insert) {
                    INVOKE_ERROR(CANT_INSERT);
                }
                STACK_PUSH;
                state->type = JSONSL_T_SPECIAL;
                state->special_flags = special_flags;
                STATE_SPECIAL_LENGTH = 1;

                if (special_flags == JSONSL_SPECIALf_UNSIGNED) {
                    state->nelem = CUR_CHAR - 0x30;
                    STATE_NUM_LAST = '1';
                } else {
                    STATE_NUM_LAST = '-';
                    state->nelem = 0;
                }
                DO_CALLBACK(SPECIAL, PUSH);
                if (special_flags &
                    (JSONSL_SPECIALf_TRUE | JSONSL_SPECIALf_FALSE |
                     JSONSL_SPECIALf_NULL)) {
                    c = jsonsl__skip_literal(state, c, end);
                }
            }
            CONTINUE_NEXT_CHAR();
        }
        /* clang-format off */
    }
    jsn->pos = pos_begin_feed + nbytes;
}
/* clang-format on */
#undef CUR_POS
#undef SYNC_POS
#undef CAN_FAST_TOKENS
#undef FAST_TOKENS

JSONSL_API
const char* jsonsl_strerror(jsonsl_error_t err)
{
    if (err == JSONSL_ERROR_SUCCESS) {
        return "SUCCESS";
    }
#define X(t) \
    if (err == JSONSL_ERROR_##t) \
        return #t;
    JSONSL_XERR;
#undef X
    return "<UNKNOWN_ERROR>";
}

JSONSL_API
const char *jsonsl_strtype(jsonsl_type_t type)
{
#define X(o,c) \
    if (type == JSONSL_T_##o) \
        return #o;
    JSONSL_XTYPE
#undef X
    return "UNKNOWN TYPE";

}

/*
 *
 * JPR/JSONPointer functions
 *
 *
 */
#ifndef JSONSL_NO_JPR
static
jsonsl_jpr_type_t
populate_component(char *in,
                   struct jsonsl_jpr_component_st *component,
                   char **next,
                   jsonsl_error_t *errp)
{
    unsigned long pctval;
    char *c = NULL, *outp = NULL, *end = NULL;
    size_t input_len;
    jsonsl_jpr_type_t ret = JSONSL_PATH_NONE;

    if (*next == NULL || *(*next) == '\0') {
        return JSONSL_PATH_NONE;
    }

    /* Replace the next / with a NULL */
    *next = strstr(in, "/");
    if (*next != NULL) {
        *(*next) = '\0'; /* drop the forward slash */
        input_len = *next - in;
        end = *next;
        *next += 1; /* next character after the '/' */
    } else {
        input_len = strlen(in);
        end = in + input_len + 1;
    }

    component->pstr = in;

    /* Check for special components of interest */
    if (*in == JSONSL_PATH_WILDCARD_CHAR && input_len == 1) {
        /* Lone wildcard */
        ret = JSONSL_PATH_WILDCARD;
        goto GT_RET;
    } else if (isdigit(*in)) {
        /* ASCII Numeric */
        char *endptr;
        component->idx = strtoul(in, &endptr, 10);
        if (endptr && *endptr == '\0') {
            ret = JSONSL_PATH_NUMERIC;
            goto GT_RET;
        }
    }

    /* Default, it's a string */
    ret = JSONSL_PATH_STRING;
    for (c = outp = in; c < end; c++, outp++) {
        char origc;
        if (*c != '%') {
            goto GT_ASSIGN;
        }
        /*
         * c = { [+0] = '%', [+1] = 'b', [+2] = 'e', [+3] = '\0' }
         */

        /* Need %XX */
        if (c+2 >= end) {
            *errp = JSONSL_ERROR_PERCENT_BADHEX;
            return JSONSL_PATH_INVALID;
        }
        if (! (isxdigit(*(c+1)) && isxdigit(*(c+2))) ) {
            *errp = JSONSL_ERROR_PERCENT_BADHEX;
            return JSONSL_PATH_INVALID;
        }

        /* Temporarily null-terminate the characters */
        origc = *(c+3);
        *(c+3) = '\0';
        pctval = strtoul(c+1, NULL, 16);
        *(c+3) = origc;

        *outp = (char) pctval;
        c += 2;
        continue;

        GT_ASSIGN:
        *outp = *c;
    }
    /* Null-terminate the string */
    for (; outp < c; outp++) {
        *outp = '\0';
    }

    GT_RET:
    component->ptype = ret;
    if (ret != JSONSL_PATH_WILDCARD) {
        component->len = strlen(component->pstr);
    }
    return ret;
}

JSONSL_API
jsonsl_jpr_t
jsonsl_jpr_new(const char *path, jsonsl_error_t *errp)
{
    char *my_copy = NULL;
    int count, curidx;
    struct jsonsl_jpr_st *ret = NULL;
    struct jsonsl_jpr_component_st *components = NULL;
    size_t origlen;
    jsonsl_error_t errstacked;

#define JPR_BAIL(err) *errp = err; goto GT_ERROR;

    if (errp == NULL) {
        errp = &errstacked;
    }

    if (path == NULL || *path != '/') {
        JPR_BAIL(JSONSL_ERROR_JPR_NOROOT);
        return NULL;
    }

    count = 1;
    path++;
    {
        const char *c = path;
        for (; *c; c++) {
            if (*c == '/') {
                count++;
                if (*(c+1) == '/') {
                    JPR_BAIL(JSONSL_ERROR_JPR_DUPSLASH);
                }
            }
        }
    }
    if(*path) {
        count++;
    }

    components = (struct jsonsl_jpr_component_st *)
            malloc(sizeof(*components) * count);
    if (!components) {
        JPR_BAIL(JSONSL_ERROR_ENOMEM);
    }

    my_copy = (char *)malloc(strlen(path) + 1);
    if (!my_copy) {
        JPR_BAIL(JSONSL_ERROR_ENOMEM);
    }

    strcpy(my_copy, path);

    components[0].ptype = JSONSL_PATH_ROOT;

    if (*my_copy) {
        char *cur = my_copy;
        int pathret = JSONSL_PATH_STRING;
        curidx = 1;
        while (pathret > 0 && curidx < count) {
            pathret = populate_component(cur, components + curidx, &cur, errp);
            if (pathret > 0) {
                curidx++;
            } else {
                break;
            }
        }

        if (pathret == JSONSL_PATH_INVALID) {
            JPR_BAIL(JSONSL_ERROR_JPR_BADPATH);
        }
    } else {
        curidx = 1;
    }

    path--; /*revert path to leading '/' */
    origlen = strlen(path) + 1;
    ret = (struct jsonsl_jpr_st *)malloc(sizeof(*ret));
    if (!ret) {
        JPR_BAIL(JSONSL_ERROR_ENOMEM);
    }
    ret->orig = (char *)malloc(origlen);
    if (!ret->orig) {
        JPR_BAIL(JSONSL_ERROR_ENOMEM);
    }
    ret->components = components;
    ret->ncomponents = curidx;
    ret->basestr = my_copy;
    ret->norig = origlen-1;
    strcpy(ret->orig, path);

    return ret;

    GT_ERROR:
    free(my_copy);
    free(components);
    if (ret) {
        free(ret->orig);
    }
    free(ret);
    return NULL;
#undef JPR_BAIL
}

void jsonsl_jpr_destroy(jsonsl_jpr_t jpr)
{
    free(jpr->components);
    free(jpr->basestr);
    free(jpr->orig);
    free(jpr);
}

/**
 * Call when there is a possibility of a match, either as a final match or
 * as a path within a match
 * @param jpr The JPR path
 * @param component Component corresponding to the current element
 * @param prlevel The level of the *parent*
 * @param chtype The type of the child
 * @return Match status
 */
static jsonsl_jpr_match_t
jsonsl__match_continue(jsonsl_jpr_t jpr,
                       const struct jsonsl_jpr_component_st *component,
                       unsigned prlevel, unsigned chtype)
{
    const struct jsonsl_jpr_component_st *next_comp = component + 1;
    if (prlevel == jpr->ncomponents - 1) {
        /* This is the match. Check the expected type of the match against
         * the child */
        if (jpr->match_type == 0 || jpr->match_type == chtype) {
            return JSONSL_MATCH_COMPLETE;
        } else {
            return JSONSL_MATCH_TYPE_MISMATCH;
        }
    }
    if (chtype == JSONSL_T_LIST) {
        if (next_comp->ptype == JSONSL_PATH_NUMERIC) {
            return JSONSL_MATCH_POSSIBLE;
        } else {
            return JSONSL_MATCH_TYPE_MISMATCH;
        }
    } else if (chtype == JSONSL_T_OBJECT) {
        if (next_comp->ptype == JSONSL_PATH_NUMERIC) {
            return JSONSL_MATCH_TYPE_MISMATCH;
        } else {
            return JSONSL_MATCH_POSSIBLE;
        }
    } else {
        return JSONSL_MATCH_TYPE_MISMATCH;
    }
}

JSONSL_API
jsonsl_jpr_match_t
jsonsl_path_match(jsonsl_jpr_t jpr,
                  const struct jsonsl_state_st *parent,
                  const struct jsonsl_state_st *child,
                  const char *key, size_t nkey)
{
    const struct jsonsl_jpr_component_st *comp;
    if (!parent) {
        /* No parent. Return immediately since it's always a match */
        return jsonsl__match_continue(jpr, jpr->components, 0, child->type);
    }

    comp = jpr->components + parent->level;

    /* note that we don't need to verify the type of the match, this is
     * always done through the previous call to jsonsl__match_continue.
     * If we are in a POSSIBLE tree then we can be certain the types (at
     * least at this level) are correct */
    if (parent->type == JSONSL_T_OBJECT) {
        if (comp->len != nkey || strncmp(key, comp->pstr, nkey) != 0) {
            return JSONSL_MATCH_NOMATCH;
        }
    } else {
        if (comp->idx != parent->nelem - 1) {
            return JSONSL_MATCH_NOMATCH;
        }
    }
    return jsonsl__match_continue(jpr, comp, parent->level, child->type);
}

JSONSL_API
jsonsl_jpr_match_t
jsonsl_jpr_match(jsonsl_jpr_t jpr,
                   unsigned int parent_type,
                   unsigned int parent_level,
                   const char *key,
                   size_t nkey)
{
    /* find our current component. This is the child level */
    int cmpret;
    struct jsonsl_jpr_component_st *p_component;
    p_component = jpr->components + parent_level;

    if (parent_level >= jpr->ncomponents) {
        return JSONSL_MATCH_NOMATCH;
    }

    /* Lone query for 'root' element. Always matches */
    if (parent_level == 0) {
        if (jpr->ncomponents == 1) {
            return JSONSL_MATCH_COMPLETE;
        } else {
            return JSONSL_MATCH_POSSIBLE;
        }
    }

    /* Wildcard, always matches */
    if (p_component->ptype == JSONSL_PATH_WILDCARD) {
        if (parent_level == jpr->ncomponents-1) {
            return JSONSL_MATCH_COMPLETE;
        } else {
            return JSONSL_MATCH_POSSIBLE;
        }
    }

    /* Check numeric array index. This gets its special block so we can avoid
     * string comparisons */
    if (p_component->ptype == JSONSL_PATH_NUMERIC) {
        if (parent_type == JSONSL_T_LIST) {
            if (p_component->idx != nkey) {
                /* Wrong index */
                return JSONSL_MATCH_NOMATCH;
            } else {
                if (parent_level == jpr->ncomponents-1) {
                    /* This is the last element of the path */
                    return JSONSL_MATCH_COMPLETE;
                } else {
                    /* Intermediate element */
                    return JSONSL_MATCH_POSSIBLE;
                }
            }
        } else if (p_component->is_arridx) {
            /* Numeric and an array index (set explicitly by user). But not
             * a list for a parent */
            return JSONSL_MATCH_TYPE_MISMATCH;
        }
    } else if (parent_type == JSONSL_T_LIST) {
        return JSONSL_MATCH_TYPE_MISMATCH;
    }

    /* Check lengths */
    if (p_component->len != nkey) {
        return JSONSL_MATCH_NOMATCH;
    }

    /* Check string comparison */
    cmpret = strncmp(p_component->pstr, key, nkey);
    if (cmpret == 0) {
        if (parent_level == jpr->ncomponents-1) {
            return JSONSL_MATCH_COMPLETE;
        } else {
            return JSONSL_MATCH_POSSIBLE;
        }
    }

    return JSONSL_MATCH_NOMATCH;
}

JSONSL_API
void jsonsl_jpr_match_state_init(jsonsl_t jsn,
                                 jsonsl_jpr_t *jprs,
                                 size_t njprs)
{
    size_t ii, *firstjmp;
    if (njprs == 0) {
        return;
    }
    jsn->jprs = (jsonsl_jpr_t *)malloc(sizeof(jsonsl_jpr_t) * njprs);
    jsn->jpr_count = njprs;
    jsn->jpr_root = (size_t*)calloc(1, sizeof(size_t) * njprs * jsn->levels_max);
    memcpy(jsn->jprs, jprs, sizeof(jsonsl_jpr_t) * njprs);
    /* Set the initial jump table values */

    firstjmp = jsn->jpr_root;
    for (ii = 0; ii < njprs; ii++) {
        firstjmp[ii] = ii+1;
    }
}

JSONSL_API
void jsonsl_jpr_match_state_cleanup(jsonsl_t jsn)
{
    if (jsn->jpr_count == 0) {
        return;
    }

    free(jsn->jpr_root);
    free(jsn->jprs);
    jsn->jprs = NULL;
    jsn->jpr_root = NULL;
    jsn->jpr_count = 0;
}

/**
 * This function should be called exactly once on each element...
 * This should also be called in recursive order, since we rely
 * on the parent having been initalized for a match.
 *
 * Since the parent is checked for a match as well, we maintain a 'serial' counter.
 * Whenever we traverse an element, we expect the serial to be the same as a global
 * integer. If they do not match, we re-initialize the context, and set the serial.
 *
 * This ensures a type of consistency without having a proactive reset by the
 * main lexer itself.
 *
 */
JSONSL_API
jsonsl_jpr_t jsonsl_jpr_match_state(jsonsl_t jsn,
                                    struct jsonsl_state_st *state,
                                    const char *key,
                                    size_t nkey,
                                    jsonsl_jpr_match_t *out)
{
    struct jsonsl_state_st *parent_state;
    jsonsl_jpr_t ret = NULL;

    /* Jump and JPR tables for our own state and the parent state */
    size_t *jmptable, *pjmptable;
    size_t jmp_cur, ii, ourjmpidx;

    if (!jsn->jpr_root) {
        *out = JSONSL_MATCH_NOMATCH;
        return NULL;
    }

    /* stack[0] isn't a real state (the root is level 1) and has no
     * parent, so there is no parent jmptable to look at */
    if (state->level == 0) {
        *out = JSONSL_MATCH_NOMATCH;
        return NULL;
    }

    pjmptable = jsn->jpr_root + (jsn->jpr_count * (state->level-1));
    jmptable = pjmptable + jsn->jpr_count;

    /* If the parent cannot match, then invalidate it */
    if (*pjmptable == 0) {
        *jmptable = 0;
        *out = JSONSL_MATCH_NOMATCH;
        return NULL;
    }

    parent_state = jsn->stack + state->level - 1;

    if (parent_state->type == JSONSL_T_LIST) {
        /* The parent has already counted this child, so nelem is index + 1 */
        nkey = (size_t) parent_state->nelem - 1;
    }

    ourjmpidx = 0;
    memset(jmptable, 0, sizeof(*jmptable) * jsn->jpr_count);

    for (ii = 0; ii <  jsn->jpr_count; ii++) {
        jmp_cur = pjmptable[ii];
        if (jmp_cur) {
            jsonsl_jpr_t jpr = jsn->jprs[jmp_cur-1];
            *out = jsonsl_jpr_match(jpr,
                                    parent_state->type,
                                    parent_state->level,
                                    key, nkey);
            if (*out == JSONSL_MATCH_COMPLETE) {
                ret = jpr;
                *jmptable = 0;
                return ret;
            } else if (*out == JSONSL_MATCH_POSSIBLE) {
                jmptable[ourjmpidx] = jmp_cur;
                ourjmpidx++;
            }
        } else {
            break;
        }
    }
    if (*jmptable) {
        *out = JSONSL_MATCH_POSSIBLE;
    } else {
        *out = JSONSL_MATCH_NOMATCH;
    }
    return NULL;
}

JSONSL_API
const char *jsonsl_strmatchtype(jsonsl_jpr_match_t match)
{
#define X(T,v) \
    if ( match == JSONSL_MATCH_##T ) \
        return #T;
    JSONSL_XMATCH
#undef X
    return "<UNKNOWN>";
}

#endif /* JSONSL_WITH_JPR */

static char *
jsonsl__writeutf8(uint32_t pt, char *out)
{
    #define ADD_OUTPUT(c) *out = (char)(c); out++;

    if (pt < 0x80) {
        ADD_OUTPUT(pt);
    } else if (pt < 0x800) {
        ADD_OUTPUT((pt >> 6) | 0xC0);
        ADD_OUTPUT((pt & 0x3F) | 0x80);
    } else if (pt < 0x10000) {
        ADD_OUTPUT((pt >> 12) | 0xE0);
        ADD_OUTPUT(((pt >> 6) & 0x3F) | 0x80);
        ADD_OUTPUT((pt & 0x3F) | 0x80);
    } else {
        ADD_OUTPUT((pt >> 18) | 0xF0);
        ADD_OUTPUT(((pt >> 12) & 0x3F) | 0x80);
        ADD_OUTPUT(((pt >> 6) & 0x3F) | 0x80);
        ADD_OUTPUT((pt & 0x3F) | 0x80);
    }
    return out;
    #undef ADD_OUTPUT
}

/* Thanks snej (https://github.com/mnunberg/jsonsl/issues/9) */
static int
jsonsl__digit2int(char ch) {
    int d = ch - '0';
    if ((unsigned) d < 10) {
        return d;
    }
    d = ch - 'a';
    if ((unsigned) d < 6) {
        return d + 10;
    }
    d = ch - 'A';
    if ((unsigned) d < 6) {
        return d + 10;
    }
    return -1;
}

/* Assume 's' is at least 4 bytes long */
static int
jsonsl__get_uescape_16(const char *s)
{
    int ret = 0;
    int cur;

    #define GET_DIGIT(off) \
        cur = jsonsl__digit2int(s[off]); \
        if (cur == -1) { return -1; } \
        ret |= (cur << (12 - (off * 4)));

    GET_DIGIT(0);
    GET_DIGIT(1);
    GET_DIGIT(2);
    GET_DIGIT(3);
    #undef GET_DIGIT
    return ret;
}

/**
 * Utility function to convert escape sequences
 */
JSONSL_API
size_t jsonsl_util_unescape_ex(const char *in,
                               char *out,
                               size_t len,
                               const int toEscape[128],
                               unsigned *oflags,
                               jsonsl_error_t *err,
                               const char **errat)
{
    const unsigned char *c = (const unsigned char*)in;
    char *begin_p = out;
    unsigned oflags_s;
    uint16_t last_codepoint = 0;
    /* Start of the escape holding last_codepoint (for error reporting) */
    const unsigned char* last_codepoint_at = NULL;

    if (!oflags) {
        oflags = &oflags_s;
    }
    *oflags = 0;

    #define UNESCAPE_BAIL(e,offset) \
        *err = JSONSL_ERROR_##e; \
        if (errat) { \
            *errat = (const char*)(c+ (ptrdiff_t)(offset)); \
        } \
        return 0;

    for (; len; len--, c++, out++) {
        int uescval;
        if (*c != '\\') {
            /* Not an escape, so we don't care about this */
            if (last_codepoint) {
                UNESCAPE_BAIL(INVALID_CODEPOINT, 0);
            }
            goto GT_ASSIGN;
        }

        if (len < 2) {
            UNESCAPE_BAIL(ESCAPE_INVALID, 0);
        }
        if (!is_allowed_escape(c[1])) {
            UNESCAPE_BAIL(ESCAPE_INVALID, 1)
        }
        /* A high surrogate must be directly followed by a \u escape (its
         * low surrogate), whether or not this escape is to be unescaped:
         * \ud83d\ude00 is valid, \ud83dx\ude00 and \ud83d\n\ude00 aren't */
        if (last_codepoint && c[1] != 'u') {
            UNESCAPE_BAIL(INVALID_CODEPOINT, 0);
        }
        if ((toEscape && toEscape[(unsigned char)c[1] & 0x7f] == 0 &&
                c[1] != '\\' && c[1] != '"')) {
            /* if we don't want to unescape this string, write the escape sequence to the output */
            *out++ = *c++;
            if (--len == 0)
                break;
            goto GT_ASSIGN;
        }

        if (c[1] != 'u') {
            /* simple skip-and-replace using pre-defined maps.
             * TODO: should the maps actually reflect the desired
             * replacement character in toEscape?
             */
            char esctmp = get_escape_equiv(c[1]);
            if (esctmp) {
                /* Check if there is a corresponding replacement */
                *out = esctmp;
            } else {
                /* Just gobble up the 'reverse-solidus' */
                *out = c[1];
            }
            len--;
            c++;
            /* do not assign, just continue */
            continue;
        }

        /* next == 'u' */
        if (len < 6) {
            /* Need at least six characters. Report the first hex digit,
             * or the 'u' if the input ends right after it */
            UNESCAPE_BAIL(UESCAPE_TOOSHORT, len > 2 ? 2 : 1);
        }

        uescval = jsonsl__get_uescape_16((const char *)c + 2);
        if (uescval == -1) {
            UNESCAPE_BAIL(PERCENT_BADHEX, 2);
        } else if (uescval == 0) {
            UNESCAPE_BAIL(INVALID_CODEPOINT, 2);
        }

        if (last_codepoint) {
            uint16_t w1 = last_codepoint, w2 = (uint16_t)uescval;
            uint32_t cp;

            if (uescval < 0xDC00 || uescval > 0xDFFF) {
                UNESCAPE_BAIL(INVALID_CODEPOINT, 2);
            }

            cp = (w1 & 0x3FF) << 10;
            cp |= (w2 & 0x3FF);
            cp += 0x10000;

            out = jsonsl__writeutf8(cp, out) - 1;
            last_codepoint = 0;

        } else if (uescval < 0xD800 || uescval > 0xDFFF) {
            *oflags |= JSONSL_SPECIALf_NONASCII;
            out = jsonsl__writeutf8(uescval, out) - 1;

        } else if (uescval > 0xD7FF && uescval < 0xDC00) {
            *oflags |= JSONSL_SPECIALf_NONASCII;
            last_codepoint = (uint16_t)uescval;
            last_codepoint_at = c;
            out--;
        } else {
            UNESCAPE_BAIL(INVALID_CODEPOINT, 2);
        }

        /* Post uescape cleanup */
        len -= 5; /* Gobble up 5 chars after 'u' */
        c += 5;
        continue;

        /* Only reached by previous branches */
        GT_ASSIGN:
        *out = *c;
    }

    if (last_codepoint) {
        /* The input ended with an unpaired high surrogate */
        *err = JSONSL_ERROR_INVALID_CODEPOINT;
        if (errat) {
            *errat = (const char*)last_codepoint_at;
        }
        return 0;
    }

    *err = JSONSL_ERROR_SUCCESS;
    return out - begin_p;
}

/**
 * Character Table definitions.
 * These were all generated via srcutil/genchartables.pl
 */

/**
 * This table contains the beginnings of non-string
 * allowable (bareword) values.
 */
static unsigned short Special_Table[0x100] = {
        /* 0x00 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x1f */
        /* 0x20 */ 0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x2c */
        /* 0x2d */ JSONSL_SPECIALf_DASH /* <-> */, /* 0x2d */
        /* 0x2e */ 0,0, /* 0x2f */
        /* 0x30 */ JSONSL_SPECIALf_ZERO /* <0> */, /* 0x30 */
        /* 0x31 */ JSONSL_SPECIALf_UNSIGNED /* <1> */, /* 0x31 */
        /* 0x32 */ JSONSL_SPECIALf_UNSIGNED /* <2> */, /* 0x32 */
        /* 0x33 */ JSONSL_SPECIALf_UNSIGNED /* <3> */, /* 0x33 */
        /* 0x34 */ JSONSL_SPECIALf_UNSIGNED /* <4> */, /* 0x34 */
        /* 0x35 */ JSONSL_SPECIALf_UNSIGNED /* <5> */, /* 0x35 */
        /* 0x36 */ JSONSL_SPECIALf_UNSIGNED /* <6> */, /* 0x36 */
        /* 0x37 */ JSONSL_SPECIALf_UNSIGNED /* <7> */, /* 0x37 */
        /* 0x38 */ JSONSL_SPECIALf_UNSIGNED /* <8> */, /* 0x38 */
        /* 0x39 */ JSONSL_SPECIALf_UNSIGNED /* <9> */, /* 0x39 */
        /* 0x3a */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x59 */
        /* 0x5a */ 0,0,0,0,0,0,0,0,0,0,0,0, /* 0x65 */
        /* 0x66 */ JSONSL_SPECIALf_FALSE /* <f> */, /* 0x66 */
        /* 0x67 */ 0,0,0,0,0,0,0, /* 0x6d */
        /* 0x6e */ JSONSL_SPECIALf_NULL /* <n> */, /* 0x6e */
        /* 0x6f */ 0,0,0,0,0, /* 0x73 */
        /* 0x74 */ JSONSL_SPECIALf_TRUE /* <t> */, /* 0x74 */
        /* 0x75 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x94 */
        /* 0x95 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xb4 */
        /* 0xb5 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xd4 */
        /* 0xd5 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xf4 */
        /* 0xf5 */ 0,0,0,0,0,0,0,0,0,0, /* 0xfe */
};

/**
 * Contains characters which signal the termination of any of the 'special' bareword
 * values.
 */
static int Special_Endings[0x100] = {
        /* 0x00 */ 0,0,0,0,0,0,0,0,0, /* 0x08 */
        /* 0x09 */ 1 /* <TAB> */, /* 0x09 */
        /* 0x0a */ 1 /* <LF> */, /* 0x0a */
        /* 0x0b */ 0,0, /* 0x0c */
        /* 0x0d */ 1 /* <CR> */, /* 0x0d */
        /* 0x0e */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x1f */
        /* 0x20 */ 1 /* <SP> */, /* 0x20 */
        /* 0x21 */ 0, /* 0x21 */
        /* 0x22 */ 1 /* " */, /* 0x22 */
        /* 0x23 */ 0,0,0,0,0,0,0,0,0, /* 0x2b */
        /* 0x2c */ 1 /* , */, /* 0x2c */
        /* 0x2d */ 0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x39 */
        /* 0x3a */ 1 /* : */, /* 0x3a */
        /* 0x3b */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x5a */
        /* 0x5b */ 1 /* [ */, /* 0x5b */
        /* 0x5c */ 1 /* \ */, /* 0x5c */
        /* 0x5d */ 1 /* ] */, /* 0x5d */
        /* 0x5e */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x7a */
        /* 0x7b */ 1 /* { */, /* 0x7b */
        /* 0x7c */ 0, /* 0x7c */
        /* 0x7d */ 1 /* } */, /* 0x7d */
        /* 0x7e */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x9d */
        /* 0x9e */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xbd */
        /* 0xbe */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xdd */
        /* 0xde */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xfd */
        /* 0xfe */ 0 /* 0xfe */
};

/**
 * This table contains entries for the allowed whitespace as per RFC 4627
 */
static int Allowed_Whitespace[0x100] = {
        /* 0x00 */ 0,0,0,0,0,0,0,0,0, /* 0x08 */
        /* 0x09 */ 1 /* <TAB> */, /* 0x09 */
        /* 0x0a */ 1 /* <LF> */, /* 0x0a */
        /* 0x0b */ 0,0, /* 0x0c */
        /* 0x0d */ 1 /* <CR> */, /* 0x0d */
        /* 0x0e */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x1f */
        /* 0x20 */ 1 /* <SP> */, /* 0x20 */
        /* 0x21 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x40 */
        /* 0x41 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x60 */
        /* 0x61 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x80 */
        /* 0x81 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xa0 */
        /* 0xa1 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xc0 */
        /* 0xc1 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xe0 */
        /* 0xe1 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0 /* 0xfe */
};

static const int String_No_Passthrough[0x100] = {
        /* 0x00 */ 1 /* <NUL> */, /* 0x00 */
        /* 0x01 */ 1 /* <SOH> */, /* 0x01 */
        /* 0x02 */ 1 /* <STX> */, /* 0x02 */
        /* 0x03 */ 1 /* <ETX> */, /* 0x03 */
        /* 0x04 */ 1 /* <EOT> */, /* 0x04 */
        /* 0x05 */ 1 /* <ENQ> */, /* 0x05 */
        /* 0x06 */ 1 /* <ACK> */, /* 0x06 */
        /* 0x07 */ 1 /* <BEL> */, /* 0x07 */
        /* 0x08 */ 1 /* <BS> */, /* 0x08 */
        /* 0x09 */ 1 /* <HT> */, /* 0x09 */
        /* 0x0a */ 1 /* <LF> */, /* 0x0a */
        /* 0x0b */ 1 /* <VT> */, /* 0x0b */
        /* 0x0c */ 1 /* <FF> */, /* 0x0c */
        /* 0x0d */ 1 /* <CR> */, /* 0x0d */
        /* 0x0e */ 1 /* <SO> */, /* 0x0e */
        /* 0x0f */ 1 /* <SI> */, /* 0x0f */
        /* 0x10 */ 1 /* <DLE> */, /* 0x10 */
        /* 0x11 */ 1 /* <DC1> */, /* 0x11 */
        /* 0x12 */ 1 /* <DC2> */, /* 0x12 */
        /* 0x13 */ 1 /* <DC3> */, /* 0x13 */
        /* 0x14 */ 1 /* <DC4> */, /* 0x14 */
        /* 0x15 */ 1 /* <NAK> */, /* 0x15 */
        /* 0x16 */ 1 /* <SYN> */, /* 0x16 */
        /* 0x17 */ 1 /* <ETB> */, /* 0x17 */
        /* 0x18 */ 1 /* <CAN> */, /* 0x18 */
        /* 0x19 */ 1 /* <EM> */, /* 0x19 */
        /* 0x1a */ 1 /* <SUB> */, /* 0x1a */
        /* 0x1b */ 1 /* <ESC> */, /* 0x1b */
        /* 0x1c */ 1 /* <FS> */, /* 0x1c */
        /* 0x1d */ 1 /* <GS> */, /* 0x1d */
        /* 0x1e */ 1 /* <RS> */, /* 0x1e */
        /* 0x1f */ 1 /* <US> */, /* 0x1f */
        /* 0x20 */ 0,0, /* 0x21 */
        /* 0x22 */ 1 /* <"> */, /* 0x22 */
        /* 0x23 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x42 */
        /* 0x43 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x5b */
        /* 0x5c */ 1 /* <\> */, /* 0x5c */
        /* 0x5d */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x7c */
        /* 0x7d */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x9c */
        /* 0x9d */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xbc */
        /* 0xbd */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xdc */
        /* 0xdd */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xfc */
        /* 0xfd */ 0,0, /* 0xfe */
};

/**
 * Allowable two-character 'common' escapes:
 */
static int Allowed_Escapes[0x100] = {
        /* 0x00 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x1f */
        /* 0x20 */ 0,0, /* 0x21 */
        /* 0x22 */ 1 /* <"> */, /* 0x22 */
        /* 0x23 */ 0,0,0,0,0,0,0,0,0,0,0,0, /* 0x2e */
        /* 0x2f */ 1 /* </> */, /* 0x2f */
        /* 0x30 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x4f */
        /* 0x50 */ 0,0,0,0,0,0,0,0,0,0,0,0, /* 0x5b */
        /* 0x5c */ 1 /* <\> */, /* 0x5c */
        /* 0x5d */ 0,0,0,0,0, /* 0x61 */
        /* 0x62 */ 1 /* <b> */, /* 0x62 */
        /* 0x63 */ 0,0,0, /* 0x65 */
        /* 0x66 */ 1 /* <f> */, /* 0x66 */
        /* 0x67 */ 0,0,0,0,0,0,0, /* 0x6d */
        /* 0x6e */ 1 /* <n> */, /* 0x6e */
        /* 0x6f */ 0,0,0, /* 0x71 */
        /* 0x72 */ 1 /* <r> */, /* 0x72 */
        /* 0x73 */ 0, /* 0x73 */
        /* 0x74 */ 1 /* <t> */, /* 0x74 */
        /* 0x75 */ 1 /* <u> */, /* 0x75 */
        /* 0x76 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x95 */
        /* 0x96 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xb5 */
        /* 0xb6 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xd5 */
        /* 0xd6 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xf5 */
        /* 0xf6 */ 0,0,0,0,0,0,0,0,0, /* 0xfe */
};

/**
 * This table contains the _values_ for a given (single) escaped character.
 */
static unsigned char Escape_Equivs[0x100] = {
        /* 0x00 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x1f */
        /* 0x20 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x3f */
        /* 0x40 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x5f */
        /* 0x60 */ 0,0, /* 0x61 */
        /* 0x62 */ 8 /* <b> */, /* 0x62 */
        /* 0x63 */ 0,0,0, /* 0x65 */
        /* 0x66 */ 12 /* <f> */, /* 0x66 */
        /* 0x67 */ 0,0,0,0,0,0,0, /* 0x6d */
        /* 0x6e */ 10 /* <n> */, /* 0x6e */
        /* 0x6f */ 0,0,0, /* 0x71 */
        /* 0x72 */ 13 /* <r> */, /* 0x72 */
        /* 0x73 */ 0, /* 0x73 */
        /* 0x74 */ 9 /* <t> */, /* 0x74 */
        /* 0x75 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0x94 */
        /* 0x95 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xb4 */
        /* 0xb5 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xd4 */
        /* 0xd5 */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, /* 0xf4 */
        /* 0xf5 */ 0,0,0,0,0,0,0,0,0,0 /* 0xfe */
};

/* Definitions of above-declared static functions */
static char get_escape_equiv(unsigned c) {
    return Escape_Equivs[c & 0xff];
}
static unsigned extract_special(unsigned c) {
    return Special_Table[c & 0xff];
}
static int is_special_end(unsigned c) {
    return Special_Endings[c & 0xff];
}
static int is_allowed_whitespace(unsigned c) {
    return c == ' ' || Allowed_Whitespace[c & 0xff];
}
static int is_allowed_escape(unsigned c) {
    return Allowed_Escapes[c & 0xff];
}
static int is_hex_digit(unsigned c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}
static int is_simple_char(unsigned c) {
    return !String_No_Passthrough[c & 0xff];
}

/* Clean up all our macros! */
#undef INCR_METRIC
#undef INCR_GENERIC
#undef INCR_STRINGY_CATCH
#undef CASE_DIGITS
#undef INVOKE_ERROR
#undef STACK_PUSH
#undef STACK_POP_NOPOS
#undef STACK_POP
#undef CALLBACK_AND_POP_NOPOS
#undef CALLBACK_AND_POP
#undef SPECIAL_POP
#undef CUR_CHAR
#undef DO_CALLBACK
#undef ENSURE_HVAL
#undef VERIFY_SPECIAL
#undef STATE_SPECIAL_LENGTH
#undef IS_NORMAL_NUMBER
#undef STATE_NUM_LAST
#undef FASTPARSE_EXHAUSTED
#undef FASTPARSE_BREAK
