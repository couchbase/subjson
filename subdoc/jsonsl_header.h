/*
 *     Copyright 2015-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

/* header for jsonsl/subdoc interaction. This does the job of stabilizing the
 * fields which we add/modify JSONSL with!.
 *
 * Define INCLUDE_JSONSL_SRC in individual source files (i.e. .c files)
 * to have this header include the C file as well
 */

#pragma once

#include <string_view>

#define JSONSL_STATE_USER_FIELDS \
    int mres;
/* For string components, pstr/len is the (unescaped) key compared with
 * the keys in the document, and escaped/nescaped is the key as written in
 * the path (JSON-escaped), which is what is written to the document.
 *
 * The accessors (which can't have documentation comments inside the macro):
 *
 * - str(): the decoded key (pstr/len), to compare with the keys of the
 *   document (decoded the same way). For the path a\"b this is a"b.
 * - escaped_str(): the key as written in the path (escaped/nescaped),
 *   which is valid inside a JSON string, and what must be written to the
 *   document as a new key. For the path a\"b this is a\"b.
 * - is_numeric(), is_string(), is_root(): the type of the component
 *   (ptype).
 */
#define JSONSL_JPR_COMPONENT_USER_FIELDS                      \
    bool is_neg;                                              \
    const char* escaped;                                      \
    size_t nescaped;                                          \
    std::string_view str() const {                            \
        return {pstr != nullptr ? pstr : "", len};            \
    }                                                         \
    std::string_view escaped_str() const {                    \
        return {escaped != nullptr ? escaped : "", nescaped}; \
    }                                                         \
    bool is_numeric() const {                                 \
        return ptype == JSONSL_PATH_NUMERIC;                  \
    }                                                         \
    bool is_string() const {                                  \
        return ptype == JSONSL_PATH_STRING;                   \
    }                                                         \
    bool is_root() const {                                    \
        return ptype == JSONSL_PATH_ROOT;                     \
    }

#ifdef INCLUDE_JSONSL_SRC
#if defined(__GNUC__) || defined(__clang__)
#define JSONSL_API __attribute__((unused)) static
#elif defined(_MSC_VER)
#define JSONSL_API static
#else
#define JSONSL_API static
#endif
#endif

#include "contrib/jsonsl/jsonsl.h"

/* Don't include the actual source in C++. jsonsl is a bona-fide C file :) */
#ifdef INCLUDE_JSONSL_SRC
#include "contrib/jsonsl/jsonsl.c"
#endif
