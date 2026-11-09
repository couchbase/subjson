/*
 *     Copyright 2015-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

#define INCLUDE_JSONSL_SRC
#include "path.h"
#include "uescape.h"
#include <charconv>
#include <cstring>

using namespace Subdoc;

/**
 * Get a buffer of len bytes, which remains valid until the path is cleared.
 * It is taken from m_unescaped_buf when there is room, which avoids any
 * dynamic allocations for all normal paths.
 */
char* Path::alloc_buffer(size_t len) {
    if (m_unescaped_len + len <= m_unescaped_buf.size()) {
        char* dst = m_unescaped_buf.data() + m_unescaped_len;
        m_unescaped_len += len;
        return dst;
    }
    m_overflow.emplace_back(std::make_unique<std::string>(len, '\0'));
    return m_overflow.back()->data();
}

const char* Path::convert_escaped(const char* src, size_t& len) {
    // The result is at most as long as the component
    char* const dst = alloc_buffer(len);
    size_t out_len = 0;
    for (size_t ii = 0; ii < len; ii++) {
        if (src[ii] != '`') {
            dst[out_len++] = src[ii];
        } else if (src[ii] == '`' && ii + 1 < len && src[ii + 1] == '`') {
            dst[out_len++] = src[ii++];
        }
    }
    // Give back the unused end of the buffer
    if (dst + len == m_unescaped_buf.data() + m_unescaped_len) {
        m_unescaped_len -= len - out_len;
    } else {
        m_overflow.back()->resize(out_len);
    }
    len = out_len;
    return dst;
}

/**
 * Decode the escape sequences in a (JSON-escaped) path component, so that
 * it can be compared with the (decoded) keys in the document.
 *
 * @param src The component
 * @param len The length of the component; set to the length of the decoded
 *            component
 * @return The decoded component, or nullptr if it can't be decoded
 */
const char* Path::unescape_json(const char* src, size_t& len) {
    m_decoded.clear();
    if (!UescapeConverter::convert(src, len, m_decoded)) {
        return nullptr;
    }
    len = m_decoded.size();
    char* const dst = alloc_buffer(len);
    std::memcpy(dst, m_decoded.data(), len);
    return dst;
}

/**
 * Add an array index component (the contents of the brackets). Examples
 * (component -> index):
 *
 *     0                      0
 *     01                     1
 *     -1                     the last element
 *     9223372036854775807    9223372036854775807 (LONG_MAX on 64 bit)
 *     -2, +1, 1.5            invalid
 *     9223372036854775808    invalid (out of range)
 *
 * @param component The index as written in the path
 * @param len The length of the index
 * @return 0 on success, or the error (JSONSL_ERROR_xxx)
 */
int
Path::add_num_component(const char *component, size_t len)
{
    if (len == 0) {
        return JSONSL_ERROR_INVALID_NUMBER;
    }

    if (component[0] == '-') {
        if (len != 2 || component[1] != '1') {
            return JSONSL_ERROR_INVALID_NUMBER;
        }
        return add_array_index(-1);
    }

    // add_array_index() takes a signed 'long' and reserves -1 as a
    // sentinel for "last element". Parsing directly into a long makes
    // from_chars() reject any index larger than LONG_MAX (rather than
    // wrapping around or being narrowed into the sentinel). A leading
    // '-' was handled above, so only digits are accepted here, and
    // all of them must be consumed.
    long numval = 0;
    const auto* end = component + len;
    auto [ptr, ec] = std::from_chars(component, end, numval);
    if (ec != std::errc() || ptr != end) {
        return JSONSL_ERROR_INVALID_NUMBER;
    }
    return add_array_index(numval);
}

/**
 * Check if the component is quoted as a whole: enclosed in backticks, with
 * every backtick inside them escaped (doubled).
 *
 * The path syntax (see "Path" in kv_engine/docs/SubDocument.md) escapes
 * path meta-characters (. [ ]) by enclosing them in backticks, and a
 * literal backtick is written as two backticks.
 *
 * For a quoted component the enclosing backticks are removed and the
 * escaped ones unescaped. Other components are left to convert_escaped(),
 * where an escaped (doubled) backtick is a literal backtick and a single
 * one is removed. Examples (component -> is_quoted -> resulting key):
 *
 *     `users`               true   users
 *     `dot.ted`             true   dot.ted
 *     `back``tick``field`   true   back`tick`field
 *     ````                  true   `   (the only way to write that key)
 *     ```a`                 true   `a
 *     ``                    true   (empty, rejected with BADPATH)
 *     ``foo``               false  `foo`  (escaped backticks at both ends)
 *     `a`b                  false  ab     (quoted part joined to b)
 *
 * A component which isn't quoted contains a character other than a
 * backtick (as it has an even number of backticks), which
 * convert_escaped() keeps, so it can't become empty.
 */
static bool is_quoted(const char* component, size_t len) {
    if (len < 2 || component[0] != '`' || component[len - 1] != '`') {
        return false;
    }
    size_t run = 0;
    for (size_t ii = 1; ii < len - 1; ++ii) {
        if (component[ii] == '`') {
            ++run;
        } else if (run % 2 != 0) {
            return false;
        } else {
            run = 0;
        }
    }
    return run % 2 == 0;
}

/**
 * Add a (dictionary key) component to the path.
 *
 * The component is kept in two forms: the key as written in the path
 * (JSON-escaped, with the backtick quoting removed) is what is written to
 * the document when a new key is created (`escaped`), and the decoded key
 * is what is compared with the (decoded) keys in the document (`pstr`).
 * \u escapes aren't allowed in a path (Path::parse_string() rejects them),
 * but the keys in the document may use them. Examples (component ->
 * escaped -> pstr):
 *
 *     a           a           a
 *     a\n         a\n         a<newline>     (also matches "a\u000a")
 *     a\/b        a\/b        a/b            (also matches "a\u002fb")
 *     \"q\"       \"q\"       "q"
 *     a\\u0041    a\\u0041    a\u0041        (a, backslash, u0041)
 *     `a.b`       a.b         a.b
 *
 * See "Path" in kv_engine/docs/SubDocument.md for the path syntax.
 *
 * @param component The component as written in the path
 * @param len The length of the component
 * @param n_backtick The number of backticks in the component
 * @return 0 on success, or the error (JSONSL_ERROR_xxx)
 */
int
Path::add_str_component(const char *component, size_t len, int n_backtick)
{
    /* Allocate first component: */
    if (is_quoted(component, len)) {
        component++;
        n_backtick -= 2;
        len -= 2;
    }

    if (size() == Limits::MAX_COMPONENTS) {
        return JSONSL_ERROR_LEVELS_EXCEEDED;
    }
    if (len == 0) {
        return JSONSL_ERROR_JPR_BADPATH;
    }

    if (n_backtick) {
        /* OHNOEZ! Slow path */
        component = convert_escaped(component, len);
    }

    const char* key = component;
    size_t nkey = len;
    if (std::memchr(component, '\\', len) != nullptr) {
        key = unescape_json(component, nkey);
        if (key == nullptr) {
            return JSONSL_ERROR_JPR_BADPATH;
        }
    }

    Component& jpr_comp = add(JSONSL_PATH_STRING);
    jpr_comp.pstr = const_cast<char*>(key);
    jpr_comp.len = nkey;
    jpr_comp.escaped = component;
    jpr_comp.nescaped = len;
    jpr_comp.is_neg = false;
    return 0;
}

jsonsl_error_t
Path::add_array_index(long ixnum)
{
    if (size() == Limits::MAX_COMPONENTS) {
        return JSONSL_ERROR_LEVELS_EXCEEDED;
    }

    Component& comp = add(JSONSL_PATH_NUMERIC);
    comp.len = 0;
    comp.idx = ixnum;
    comp.pstr = nullptr;
    comp.escaped = nullptr;
    comp.nescaped = 0;
    if (ixnum == -1) {
        has_negix = true;
        comp.is_neg = true;
    } else {
        comp.is_neg = false;
    }
    return JSONSL_ERROR_SUCCESS;
}

int
Path::parse_bracket(const char *path, size_t len, size_t *n_consumed)
{
    // Check if 0 before decreasing! */
    if (len == 0) {
        return JSONSL_ERROR_JPR_BADPATH;
    }

    // Adjust positions so we don't parse the first '[':
    len--, path++, *n_consumed = 1;

    for (size_t ii = 0; ii < len; ii++) {
        if (path[ii] == ']') {
            *n_consumed += (ii + 1);
            return add_num_component(path, ii);
        }
    }

    // Didn't find the closing ']'
    return JSONSL_ERROR_JPR_BADPATH;
}

// Generated from the table in jsonsl.c (Allowed_Escapes).
bool isAllowedJsonEscapes(uint8_t code) {
    switch (code) {
    case 0x22:
    case 0x2f:
    case 0x5c:
    case 0x62:
    case 0x66:
    case 0x6e:
    case 0x72:
    case 0x74:
    case 0x75:
        return true;
    default:;
    }
    return false;
}

int
Path::parse_string(const char *path, size_t len, size_t *n_consumed)
{
    bool in_n1ql_escape = false;
    bool in_json_escape = false;
    int n_backticks = 0;

    if (len == 0) {
        return JSONSL_ERROR_JPR_BADPATH;
    }

    for (size_t ii = 0; ii < len; ii++) {
        const auto cur_c = static_cast<uint8_t>(path[ii]);
        // Escape handling
        if (in_json_escape) {
            if (!isAllowedJsonEscapes(cur_c)) {
                return JSONSL_ERROR_JPR_BADPATH;
            }
            if (cur_c == 'u') {
                /* We can't handle \u-escapes in paths now! */
                return JSONSL_ERROR_JPR_BADPATH;
            }
            in_json_escape = false;
        } else if (cur_c == '\\') {
            in_json_escape = true;
        } else if (cur_c == '"' || cur_c <= 0x1F) {
            // Needs escape!
            return JSONSL_ERROR_JPR_BADPATH;
        }

        if (cur_c == '`') {
            n_backticks++;
            in_n1ql_escape = !in_n1ql_escape;
        }
        if (in_n1ql_escape) {
            continue;
        }

        // Token handling
        if (cur_c == ']') {
            return JSONSL_ERROR_JPR_BADPATH;
        }
        if (cur_c == '[' || cur_c == '.') {
            *n_consumed = ii;
            if (cur_c == '.') {
                if (ii + 1 == len) {
                    return JSONSL_ERROR_JPR_BADPATH;
                }
                *n_consumed += 1;
            }

            // An escape can't end here: '.' and '[' aren't valid escapes,
            // and were rejected above
            return add_str_component(path, ii, n_backticks);
        }
    }

    if (in_n1ql_escape || in_json_escape) {
        return JSONSL_ERROR_JPR_BADPATH;
    }

    *n_consumed = len;
    return add_str_component(path, len, n_backticks);
}

/* So this should somehow give us a 'JPR' object.. */
int
Path::parse(const char *path, size_t len)
{
    /* Reset previous path components and buffer state */
    clear();
    add(JSONSL_PATH_ROOT);

    size_t ii = 0;

    while (ii < len) {
        size_t to_adv = 0;
        int rv;

        if (path[ii] == '[') {
            rv = parse_bracket(path + ii, len-ii, &to_adv);
            if (rv == 0) {
                ii += to_adv;
                if (ii == len) {
                    // Last character. Will implicitly break

                } else if (path[ii] == '[') {
                    // Parse it on the next iteration

                } else if (path[ii] == '.') {
                    // Skip another character. Ignore the '.'
                    ii++;
                    if (ii == len) {
                        return JSONSL_ERROR_JPR_BADPATH;
                    }
                } else {
                    return JSONSL_ERROR_JPR_BADPATH;
                }
            }
        } else {
            rv = parse_string(path + ii, len - ii, &to_adv);
            ii += to_adv;
        }

        if (rv != 0) {
            return rv;
        }
    }
    return JSONSL_ERROR_SUCCESS;
}

Path::Path() {
    components = components_s.data();
    ncomponents = 0;
}

void
Path::clear() {
    for (size_t ii = 1; ii < size(); ii++) {
        Component& comp = get_component(ii);
        comp.pstr = nullptr;
        comp.escaped = nullptr;
        comp.nescaped = 0;
        comp.ptype = JSONSL_PATH_NONE;
        comp.is_neg = false;
        comp.len = 0;
        comp.idx = 0;
    }
    ncomponents = 0;
    has_negix = false;
    m_unescaped_len = 0;
    m_overflow.clear();
}
