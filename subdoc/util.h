/*
 *     Copyright 2015-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */
#pragma once

#include "operations.h"
#include <cstdint>
#include <iostream>
#include <string_view>

namespace Subdoc {

/// True if c is JSON insignificant whitespace (RFC 7159 section 2):
/// space, tab, LF or CR. Unlike isspace(), this takes a plain char
/// (not restricted to values representable as unsigned char or EOF)
/// and never depends on locale.
inline bool is_json_ws(char c) {
    switch (c) {
    case 0x20:
    case 0x09:
    case 0x0A:
    case 0x0D:
        return true;
    default:
        return false;
    }
}

/**
 * Return `value` with leading and trailing JSON whitespace removed.
 *
 * Uses a fast guard for the common case of compact JSON tokens where neither
 * the first nor the last byte is `<= 0x20`, avoiding loop setup and 64-bit
 * bitmask materialization in hot element-scanning loops.
 *
 * @param value The string view to trim
 * @return Subview of `value` without leading or trailing JSON whitespace
 */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((always_inline))
#endif
inline std::string_view trim_json_ws(std::string_view value) {
    if (!value.empty() && (static_cast<uint8_t>(value.front()) <= 0x20 ||
                           static_cast<uint8_t>(value.back()) <= 0x20))
            [[unlikely]] {
        while (!value.empty() && is_json_ws(value.front())) {
            value.remove_prefix(1);
        }
        while (!value.empty() && is_json_ws(value.back())) {
            value.remove_suffix(1);
        }
    }
    return value;
}

/// This class contains various utilities, mainly useful for testing/debugging
class Util {
public:
    /// Gets the actual match string
    static std::string match_match(const Match&);

    /// Gets the string of the match's parent container
    static std::string match_parent(const Match&);

    /// Gets the string of the match's key
    static std::string match_key(const Match&);

    /// Prints a representation of the various segments of the new document
    static void dump_newdoc(const Result&, std::ostream& = std::cerr);

    static const char *jsonerr(jsonsl_error_t err);

    /**
     * Determine the type of the root of a new document, when one is
     * created for the path (e.g. by kv_engine for the Mkdoc and Add doc
     * flags). The root is an array if the path starts with an array index,
     * or if the path is empty and the command operates on an array.
     * Whitespace is part of the first key (as in Path::parse()), so it isn't
     * skipped. Examples (command, path -> root):
     *
     *     ARRAY_APPEND   ""         array
     *     DICT_UPSERT    ""         unknown (the path can't be empty)
     *     any            "[0].x"    array
     *     any            " [0].x"   object (the first key is " ")
     *     ARRAY_APPEND   "a"        object (the array is under the key a)
     *     any            "`[0]`"    object (the first key is [0])
     *
     * See "Creating missing documents" in kv_engine/docs/SubDocument.md.
     *
     * @param command The command associated with this path
     * @param path The path
     * @param len The length of the path
     * @return JSONSL_T_LIST or JSONSL_T_OBJECT if the root should be an
     *         array or an object, or JSONSL_T_UNKNOWN if it can't be
     *         determined
     */
    static jsonsl_type_t get_root_type(Command command, const char *path, size_t len);

    static jsonsl_type_t get_root_type(Command command, const std::string& s) {
        return get_root_type(command, s.c_str(), s.size());
    }
private:
    Util();
};
} // namespace

namespace std {
ostream& operator<<(ostream&, const Subdoc::Error::Code&);
inline ostream& operator<<(ostream& os, const Subdoc::Error& err) {
    return os << err.code();
}
} // namespace std
