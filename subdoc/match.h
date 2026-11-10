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

#include "loc.h"
#include "path.h"
#include <optional>
#include <string>
#include <string_view>

namespace Subdoc {

struct ArrayScanResult;

/** Structure describing a match for an item */
class Match {
public:
    /**The JSON type for the result (i.e. jsonsl_type_t). If the match itself
     * is not found, this will contain the innermost _parent_ type. */
    uint32_t type = 0;

    /**Error status (jsonsl_error_t) (defined as enum) */
    int status = 0;

    /** result of the match. jsonsl_jpr_match_t */
    int16_t matchres = 0;

    /** Flags, if #type is JSONSL_TYPE_SPECIAL (defined as enum) */
    int sflags = 0;

    /**
     * The deepest level at which a possible match was found.
     * In jsonsl, the imaginary root level is 0, the top level container
     * is 1, etc.
     */
    size_t match_level = 0;

    /**
     * The current position of the match. This value is 0-based and works
     * in conjunction with #num_siblings to determine how to handle
     * surrounding items for various modification items.
     */
    size_t position = 0;

    /**The number of children in the last parent. Note this may not necessarily
     * be the immediate parent; but rather indicates whether any kind of special
     * comma handling is required.
     *
     * This is used by insertion/deletion operations to determine if any
     * trailing tokens from surrounding items should be stripped.
     * If a match is found, then this _excludes_ the match (in other words,
     * this is not the size of the container, but rather how many elements
     * in the container are not the match)
     */
    size_t num_siblings = 0;

    /** For array matches, contains the number of children in the array */
    size_t num_children = 0;

    /**
     * Check if match is the first of many
     * @return true iff match is the first of multiple siblings
     */
    bool is_first() const {
        return num_siblings && position == 0;
    }

    /**
     * Check if match is the last of many
     * @return true iff match is the last of multiple siblings
     */
    bool is_last() const {
        return num_siblings && position == num_siblings;
    }

    /**
     * Check if the match is alone in the container
     * @return true iff match is the only element in the container
     */
    bool is_only() const {
        return num_siblings == 0;
    }

    bool has_key() const {
        return !loc_key.empty();
    }

    /**
     * Response flag indicating that the match's immediate parent was found,
     * and its location is in #loc_parent.
     *
     * This flag is implied to be true if #matchres is JSONSL_MATCH_COMPLETE
     */
    unsigned char immediate_parent_found = 0;

    /**Request flag; indicating whether the last child position should be
     * returned inside the `loc_key` member. Note that the position will
     * be indicated in the `loc_key`'s _length_ field, and its `at` field
     * will be set to NULL
     *
     * This requires that the last child be an array element, and thus the
     * parent match object be an array.
     *
     * This also changes some of the match semantics. Here most of the
     * information will be adapted to suit the last child; this includes
     * things like the value type and such.
     */
    unsigned char get_last = 0;

    enum SearchOptions {
        GET_MATCH_ONLY = 0,
        GET_FOLLOWING_SIBLINGS
    };

    SearchOptions extra_options = GET_MATCH_ONLY;

    /**If 'ensure_unique' is true, set to true if the value of #ensure_unique
     * already exists */
    unsigned char unique_item_found = 0;

    /**If #unique_item_found is set, the zero-based position within the
     * matched array of the (first) element equal to #ensure_unique */
    size_t unique_item_position = 0;

    /**
     * Deepest match found. If the match was completely found, then this
     * points to the actual match. Otherwise, this is one of the parents.
     */
    Loc loc_deepest;

    /**Location desribing the key for the item. Valid only if #has_key is true*/
    Loc loc_key;

    /**If set to true, will also descend each child element to ensure that
     * the contents here are unique. Will set an error code accordingly, if
     * types are mismatched. */
    Loc ensure_unique;

    /**
     * If set (non-null `at`), scan the matched array's children for
     * element(s) whose raw JSON text equals this value, removing the
     * first (or all, if #remove_all_matches) such element(s) from the
     * document. Used by Command::ARRAY_REMOVE_FIRST /
     * Command::ARRAY_REMOVE_ALL. The caller must also set
     * #filtered_buf. Mutually exclusive with #ensure_unique.
     */
    Loc match_value;

    /**Request flag; if true (with #match_value set), remove every
     * matching child rather than stopping after the first. */
    bool remove_all_matches = false;

    /**Output: set to true if at least one array child matching
     * #match_value was found (and thus removed). */
    unsigned char value_removed = 0;

    /**
     * Output scratch buffer used to accumulate the surviving (i.e. not
     * removed) array children, comma-separated, while scanning for
     * #match_value. Must be supplied (non-null) by the caller before
     * calling exec_match() with #match_value set; appended to (not
     * cleared) during the scan.
     */
    std::string* filtered_buf = nullptr;

    /**
     * Request flag (enabled by default); when false, bypasses the direct SIMD
     * path matcher (`try_direct_match()`) and forces the `jsonsl` matcher
     * (`exec_match_simple()` / `exec_match_negix()`). Used by differential
     * tests to verify that both matchers produce identical results.
     */
    bool enable_direct_match = true;

    /**
     * Internal flag; set when the matched element (the last element in an
     * array for #get_last, or an element at a given index) was located with
     * the array scanner, in which case the details about the element (type,
     * flags and number of children) must be filled in by parsing the
     * element.
     */
    bool element_scanned = false;

    int exec_match(const char *value, size_t nvalue, const Path *path, jsonsl_t jsn);
    int exec_match(const Loc& loc, const Path* path, jsonsl_t jsn) {
        return exec_match(loc.at, loc.length, path, jsn);
    }
    int exec_match(const std::string& s, const Path& path, jsonsl_t jsn) {
        return exec_match(s.c_str(), s.size(), &path, jsn);
    }

    Match();
    ~Match();
    void clear();

    static jsonsl_t jsn_alloc();
    static void jsn_free(jsonsl_t jsn);
private:
    inline int exec_match_simple(const char *value, size_t nvalue, const Path::CompInfo *jpr, jsonsl_t jsn);
    inline int exec_match_negix(const char *value, size_t nvalue, const Path *pth, jsonsl_t jsn);

    /**
     * Outcome of the direct SIMD path matcher (`try_direct_match()` and
     * `complete_direct_value()`):
     * - `Done`: the match (or a definitive error recorded in `#status` /
     *   `#matchres`) has been fully resolved in this `Match` instance.
     * - `Fallback`: the direct matcher could not handle the input (e.g. due to
     *   escape sequences, type mismatches, or malformed tokens) and the caller
     *   must fall back to `exec_match_simple()` / `exec_match_negix()`.
     */
    enum class DirectMatch { Done, Fallback };

    /**
     * Reset all output fields of the match before starting a new search, while
     * preserving caller-specified request options (`get_last`, `extra_options`,
     * `ensure_unique`, `match_value`, `remove_all_matches`, `filtered_buf`).
     */
    void reset_match_results();

    /**
     * Record a missing object member or out-of-bounds array index by saving the
     * enclosing container as the deepest existing parent (for DICT_ADD /
     * MKDIR_P / ENOENT), and return `DirectMatch::Done`.
     */
    DirectMatch record_missing_child(const char* container_begin,
                                     const ArrayScanResult& scan_res,
                                     size_t level,
                                     uint32_t container_type,
                                     bool is_final);

    /**
     * Attempt to resolve the path directly using the SIMD structural scanners
     * without invoking the byte-by-byte `jsonsl` state machine.
     */
    DirectMatch try_direct_match(const char* value,
                                 size_t nvalue,
                                 const Path* pth,
                                 jsonsl_t jsn);

    /**
     * Populate the match output fields once `try_direct_match()` has located
     * the starting byte of the target JSON value (`val_begin`).
     */
    DirectMatch complete_direct_value(const char* val_begin,
                                      const char* buffer_end,
                                      size_t val_level,
                                      std::optional<std::string_view> key,
                                      size_t member_pos,
                                      jsonsl_t jsn);

    /**
     * Fill in the type, flags, and child count of an array element located via
     * the SIMD scanner (`#loc_deepest`).
     */
    void describe_scanned_element(jsonsl_t jsn);
};
} // namespace Subdoc
