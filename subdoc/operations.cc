/*
 *     Copyright 2015-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

#include "operations.h"
#include "array_scan.h"
#include "util.h"
#include "validate.h"
#include <JSON_checker.h>
#include <gsl/gsl-lite.hpp>
#include <algorithm>
#include <charconv>
#include <cinttypes>
#include <limits>
#include <string>
#include <string_view>

using Subdoc::Loc;
using Subdoc::Error;
using Subdoc::Operation;
using Subdoc::Path;
using Subdoc::Match;
using Subdoc::Command;
using Subdoc::is_json_ws;

static Loc loc_COMMA(",", 1);
static Loc loc_QUOTE("\"", 1);
static Loc loc_COMMA_QUOTE(",\"", 2);
static Loc loc_QUOTE_COLON("\":", 2);

/**
 * Get the value without any whitespace around it. The elements in an
 * array are compared without the whitespace around them, so the same must
 * be done for the value they're compared with (the validation of the
 * value accepts whitespace around it).
 */
static Loc trim_value(const Loc& value) {
    const auto trimmed = Subdoc::trim_json_ws(value.to_view());
    return {trimmed.data(), trimmed.size()};
}

/**
 * Performs common matching using the currently designated path. Note that
 * unlike do_get(), a missing match is not an error. This is the reason do_get()
 * and do_match_common() are separate functions, as do_get() (i.e. a simple get
 * operation) considers a non-complete match as a failure.
 *
 * @return success if no parse error or mismatch happened, failure otherwise.
 */
Error
Operation::do_match_common(Match::SearchOptions options)
{
    m_match.extra_options = options;
    m_match.exec_match(m_doc, m_path, m_jsn);

    if (m_match.matchres == JSONSL_MATCH_TYPE_MISMATCH) {
        return Error::PATH_MISMATCH;
    }
    if (m_match.status != JSONSL_ERROR_SUCCESS) {
        if (m_match.status == JSONSL_ERROR_LEVELS_EXCEEDED) {
            return Error::DOC_ETOODEEP;
        }
        return Error::DOC_NOTJSON;
    }
    return Error::SUCCESS;
}

Error Operation::do_get() const {
    if (m_match.matchres != JSONSL_MATCH_COMPLETE) {
        return Error::PATH_ENOENT;
    }

    m_result->m_match = m_match.loc_deepest;
    return Error::SUCCESS;
}

/* Start at the beginning of the buffer, stripping first comma */
#define STRIP_FIRST_COMMA 1

/* Start at the end of the buffer, stripping last comma */
#define STRIP_LAST_COMMA 2

static void strip_comma(Loc* loc, int mode) {
    if (mode == STRIP_FIRST_COMMA) {
        for (size_t ii = 0; ii < loc->length; ii++) {
            if (loc->at[ii] == ',') {
                loc->at += (ii + 1);
                loc->length -= (ii + 1);
                return;
            }
        }
    } else {
        for (auto ii = loc->length; ii; ii--) {
            if (loc->at[ii-1] == ',') {
                loc->length = ii-1;
                return;
            }
        }
    }
}

Error
Operation::do_remove()
{
    Error rv = do_match_common(Match::GET_FOLLOWING_SIBLINGS);

    if (!rv.success()) {
        return rv;
    }
    if (m_match.matchres != JSONSL_MATCH_COMPLETE) {
        return Error::PATH_ENOENT;
    }

    // Deepest is the actual match
    const Loc& match_loc = m_match.loc_deepest;
    /*
     * If match is the _last_ item, we need to strip the _last_ comma from
     * doc[0] (since doc[1] will never have a trailing comma); e.g.
     *  NEWDOC[0] = { ..., ..., ... (---> , <---)
     *  [deleted]
     *  NEWDOC[1] = } // Never any commas here!
     *
     * If match is the _first_ item, we need to strip the _first_ comma
     * from newdoc[1]:
     *
     *  NEWDOC[0] = { // never any commas here!
     *  [deleted]
     *  NEWDOC[1] = (---> , <---) ... , ... }
     *
     *
     *
     * If match is any other item, we need to strip the _last_ comma from
     * doc[0], which is the comma that preceded this item.
     */

    /* Remove the matches, starting from the beginning of the key */
    if (!m_match.loc_key.empty()) {
        newdoc_at(0).end_at_begin(m_doc, m_match.loc_key, Loc::NO_OVERLAP);
    } else {
        newdoc_at(0).end_at_begin(m_doc, match_loc, Loc::NO_OVERLAP);
    }

    newdoc_at(1).begin_at_end(m_doc, match_loc, Loc::NO_OVERLAP);

    if (m_match.num_siblings) {
        if (m_match.is_last()) {
            /*
             * NEWDOC[0] = [a,b,c, <-- Strip here
             * MATCH     = d
             * NEWDOC[1] = ]
             */
            strip_comma(&newdoc_at(0), STRIP_LAST_COMMA);
        } else {
            /*
             * NEWDOC[0] = [a,b,
             * MATCH     = c
             * NEWDOC[1] = Strip here -->, d]
             */
            strip_comma(&newdoc_at(1), STRIP_FIRST_COMMA);
        }
    }

    m_result->m_newlen = 2;
    return Error::SUCCESS;
}

Error
Operation::do_store_dict()
{
    // Check that the last element is not an array first.
    if (m_optype != Command::REPLACE &&
            path()[path().size()-1].ptype == JSONSL_PATH_NUMERIC) {
        return Error::PATH_EINVAL;
    }
    if (m_match.matchres != JSONSL_MATCH_COMPLETE) {
        if (m_optype == Command::REPLACE) {
            // Nothing to replace
            return Error::PATH_ENOENT;
        }
        if (!m_match.immediate_parent_found) {
            if (m_optype.is_mkdir_p()) {
                return do_mkdir_p(MKDIR_P_DICT);
            }
            return Error::PATH_ENOENT;
        }
        // Otherwise, the immediate parent is found, and we can
        // continue to add/upsert
    } else if (m_match.matchres == JSONSL_MATCH_COMPLETE) {
        if (m_optype.base() == Command::DICT_ADD) {
            return Error::DOC_EEXISTS;
        }
    }

    if (m_match.matchres == JSONSL_MATCH_COMPLETE) {
        const Loc& match_loc = m_match.loc_deepest;
        /* 1. Remove the old value from the first segment */
        newdoc_at(0).end_at_begin(m_doc, match_loc, Loc::NO_OVERLAP);

        /* 2. Insert the new value */
        newdoc_at(1) = m_userval;

        /* 3. Insert the rest of the document */
        newdoc_at(2).begin_at_end(m_doc, match_loc, Loc::NO_OVERLAP);
        m_result->m_newlen = 3;

    } else if (m_match.immediate_parent_found) {
        // Deepest is parent
        const Loc& parent_loc = m_match.loc_deepest;

        newdoc_at(0).end_at_end(m_doc, parent_loc, Loc::NO_OVERLAP);
        if (m_match.num_siblings) {
            newdoc_at(1) = loc_COMMA_QUOTE; /* ," */
        } else {
            newdoc_at(1) = loc_QUOTE /* " */;
        }

        /* Create the actual key: */
        auto& comp = m_path->back();
        if (!is_valid_key(comp)) {
            return Error::PATH_EINVAL;
        }
        newdoc_at(2).at = comp.escaped;
        newdoc_at(2).length = comp.nescaped;

        /* Close the quote and add the dictionary key */
        newdoc_at(3) = loc_QUOTE_COLON; /* ": */
        /* new value */
        newdoc_at(4) = m_userval;
        /* Closing tokens */
        newdoc_at(5).begin_at_end(m_doc, parent_loc, Loc::OVERLAP);
        m_result->m_newlen = 6;
    }
    return Error::SUCCESS;
}

/**
 * This function will inspect the match to find the deepest most parent
 * and add missing entries in the document from the path. It will then
 * insert the given value (either as a value to the dictionary key, or
 * as an array with a single element (being the value) as the value for
 * the dictionary key.
 *
 * In all cases, intermediate non-existing path elements must all refer
 * to dictionary keys, not array elements (since array elements are in
 * sequence there is no course of action if the array is empty and the
 * path refers to a middle element).
 *
 * @param mode How to insert the value
 * @return status
 */
Error Operation::do_mkdir_p(MkdirPMode mode) {
    const Loc& parent_loc = m_match.loc_deepest;
    newdoc_at(0).end_at_end(m_doc, parent_loc, Loc::NO_OVERLAP);

    // All of the missing components are written to the document as keys
    for (auto level = m_match.match_level; level < m_path->size(); level++) {
        const auto& missing = m_path->get_component(level);
        if (missing.ptype == JSONSL_PATH_STRING && !is_valid_key(missing)) {
            return Error::PATH_EINVAL;
        }
    }

    /* doc_new LAYOUT:
     *
     * [0] = HEADER
     * [1] = _P header (bkbuf_extra)
     * [2] = USER TEXT
     * [3] = _P trailer (bkbuf_extra)
     * [4] = TRAILER
     */

    /* figure out the components missing */
    /* THIS IS RESERVED FOR doc_new[1]! */
    if (m_match.num_siblings) {
        m_result->m_bkbuf += ',';
    }

    /* Insert the first item. This is a dictionary key without any object
     * wrapper: */
    const Path::Component* comp = &m_path->get_component(m_match.match_level);
    if (comp->ptype == JSONSL_PATH_NUMERIC) {
        // If it's *not* a dictionary key, don't insert it!
        return Error::PATH_ENOENT;
    }
    m_result->m_bkbuf += '"';
    m_result->m_bkbuf.append(comp->escaped, comp->nescaped);
    m_result->m_bkbuf += "\":";

    /* The next set of components must be created as entries within the
     * newly created key */
    for (auto ii = m_match.match_level + 1; ii < m_path->size(); ii++) {
        comp = &m_path->get_component(ii);
        if (comp->ptype != JSONSL_PATH_STRING) {
            return Error::PATH_ENOENT;
        }
        m_result->m_bkbuf += "{\"";
        m_result->m_bkbuf.append(comp->escaped, comp->nescaped);
        m_result->m_bkbuf += "\":";
    }
    if (mode == MKDIR_P_ARRAY) {
        m_result->m_bkbuf += '[';
    }

    newdoc_at(1).length = m_result->m_bkbuf.size();

    if (mode == MKDIR_P_ARRAY) {
        m_result->m_bkbuf += ']';
    }

    for (auto ii = m_match.match_level + 1; ii < m_path->size(); ii++) {
        m_result->m_bkbuf += '}';
    }
    newdoc_at(3).length = m_result->m_bkbuf.size() - newdoc_at(1).length;

    /* Set the buffers */
    newdoc_at(1).at = m_result->m_bkbuf.data();
    newdoc_at(3).at = m_result->m_bkbuf.data() + newdoc_at(1).length;
    newdoc_at(2) = m_userval;

    newdoc_at(4).begin_at_end(m_doc, parent_loc, Loc::OVERLAP);
    m_result->m_newlen = 5;

    return Error::SUCCESS;
}

/* Inserts a single element into an empty array */
Error
Operation::insert_singleton_element()
{
    const Loc& array_loc = m_match.loc_deepest;
    /* First segment is ... [ */
    newdoc_at(0).end_at_begin(m_doc, array_loc, Loc::OVERLAP);
    /* User: */
    newdoc_at(1) = m_userval;
    /* Last segment is ... ] */
    newdoc_at(2).begin_at_end(m_doc, array_loc, Loc::OVERLAP);

    m_result->m_newlen = 3;
    return Error::SUCCESS;
}

Error
Operation::do_list_prepend()
{
    Error rv;

    // Search for first element, perform the search, then pop it
    if (m_path->add_array_index(0) != JSONSL_ERROR_SUCCESS) {
        return Error::PATH_E2BIG;
    }

    rv = do_match_common(Match::GET_MATCH_ONLY);
    m_path->pop();

    if (!rv.success()) {
        return rv;
    }

    if (m_match.matchres != JSONSL_MATCH_COMPLETE) {
        if (m_match.immediate_parent_found) {
            return insert_singleton_element();
        }
        if (m_optype.is_mkdir_p()) {
            return do_mkdir_p(MKDIR_P_ARRAY);
        }
        return Error::PATH_ENOENT;
    }

    /* LAYOUT:
     * NEWDOC[0] [....
     * NEWDOC[1] = USER
     * NEWDOC[2] = ,
     * NEWDOC[3] = REST
     */

    const Loc& orig_firstloc = m_match.loc_deepest;
    newdoc_at(0).end_at_begin(m_doc, orig_firstloc, Loc::NO_OVERLAP);
    newdoc_at(1) = m_userval;
    newdoc_at(2) = loc_COMMA;
    newdoc_at(3).begin_at_begin(m_doc, orig_firstloc);

    m_result->m_newlen = 4;
    return Error::SUCCESS;
}

/**
 * Implements Command::ARRAY_REMOVE_FIRST / Command::ARRAY_REMOVE_ALL.
 *
 * Locates the array named by the path, then scans its children for
 * element(s) whose raw text equals m_userval, removing the first (or
 * all, if removeAll) such element(s). The array's surviving children
 * are collected verbatim into m_result->m_bkbuf by filter_array()
 * (via match.cc) (this keeps the number
 * of Result output segments constant regardless of how many elements
 * are removed, unlike a REMOVE-style splice per removed element).
 */
Error
Operation::do_array_remove_value(bool removeAll)
{
    m_match.match_value = trim_value(m_userval);
    m_match.remove_all_matches = removeAll;
    // filter_array() relies on filtered_buf starting out empty to
    // decide when to emit a separating comma.
    m_result->m_bkbuf.clear();
    m_match.filtered_buf = &m_result->m_bkbuf;
    // The surviving elements collected into filtered_buf can never
    // exceed the size of the document they came from; reserving that
    // upfront keeps the scan to at most one allocation instead of
    // reallocating (and recopying already-collected bytes) as it grows.
    m_result->m_bkbuf.reserve(m_doc.length);

    Error rv = do_match_common(Match::GET_MATCH_ONLY);
    if (!rv.success()) {
        return rv;
    }

    if (m_match.matchres != JSONSL_MATCH_COMPLETE) {
        return Error::PATH_ENOENT;
    }

    if (m_match.type != JSONSL_T_LIST) {
        return Error::PATH_MISMATCH;
    }

    if (!m_match.value_removed) {
        // Array exists, but doesn't contain the requested value.
        return Error::VALUE_ENOENT;
    }

    const Loc& array_loc = m_match.loc_deepest;
    newdoc_at(0).end_at_begin(m_doc, array_loc, Loc::OVERLAP);
    newdoc_at(1).assign(m_result->m_bkbuf.data(), m_result->m_bkbuf.size());
    newdoc_at(2).begin_at_end(m_doc, array_loc, Loc::OVERLAP);

    m_result->m_newlen = 3;
    return Error::SUCCESS;
}

/**
 * Implements Command::ARRAY_INDEX_OF.
 *
 * Locates the array named by the path, then scans its children (using the
 * same machinery as ARRAY_ADD_UNIQUE's uniqueness check) for the first
 * element whose raw text equals m_userval. The zero-based index of that
 * element is returned as the match, or VALUE_ENOENT if there is no such
 * element.
 */
Error Operation::do_array_index_of() {
    m_match.ensure_unique = trim_value(m_userval);

    Error rv = do_match_common(Match::GET_MATCH_ONLY);
    if (!rv.success()) {
        return rv;
    }

    if (m_match.matchres != JSONSL_MATCH_COMPLETE) {
        return Error::PATH_ENOENT;
    }

    if (m_match.type != JSONSL_T_LIST) {
        return Error::PATH_MISMATCH;
    }

    if (!m_match.unique_item_found) {
        // Array exists, but doesn't contain the requested value.
        return Error::VALUE_ENOENT;
    }

    m_result->m_numbuf = std::to_string(m_match.unique_item_position);
    m_result->m_match.assign(m_result->m_numbuf.c_str(),
                             m_result->m_numbuf.size());

    return Error::SUCCESS;
}

Error
Operation::do_container_size()
{
    Error rv = do_match_common(Match::GET_MATCH_ONLY);
    if (rv != Error::SUCCESS) {
        return rv;
    }
    if (m_match.matchres != JSONSL_MATCH_COMPLETE) {
        return Error::PATH_ENOENT;
    }

    size_t size = m_match.num_children;
    if (m_match.type == JSONSL_T_OBJECT) {
        size /= 2;
    } else if (m_match.type != JSONSL_T_LIST) {
        return Error::PATH_MISMATCH;
    }

    m_result->m_numbuf = std::to_string(size);
    m_result->m_match.assign(
        m_result->m_numbuf.c_str(), m_result->m_numbuf.size());

    return Error::SUCCESS;
}

/**
 * Append the value to the root of the document (ARRAY_APPEND with an empty
 * path), which must be an array. Rather than parsing the document, the
 * value is inserted before the closing bracket at the end of it. Examples
 * (document -> result):
 *
 *     [1]        SUCCESS
 *     {}         PATH_MISMATCH (an object)
 *     123, "x"   PATH_MISMATCH (a primitive or a string)
 *     [1         DOC_NOTJSON
 *     " "        DOC_NOTJSON (whitespace only)
 *
 * @return The status of the operation
 */
Error
Operation::do_empty_append()
{
    if (m_doc.length == 0) {
        // Nothing to scan backward from; an empty buffer is never a
        // valid JSON array.
        return Error::DOC_NOTJSON;
    }

    // Empty path. Do a custom parse/insertion
    const char *a_end = (m_doc.at + m_doc.length) - 1;

    // Find terminating bracket
    for (; a_end != m_doc.at && is_json_ws(*a_end); --a_end) {
    }

    if (is_json_ws(*a_end)) {
        // The document is whitespace only (which the validation below
        // would accept, as it's wrapped in an array)
        return Error::DOC_NOTJSON;
    }

    if (a_end == m_doc.at || *a_end != ']') {
        if (*a_end == ']' || *a_end == '}') {
            return Error::PATH_MISMATCH;
        }
        if (Validator::validate(m_doc,
                                m_jsn,
                                -1,
                                Validator::PARENT_ARRAY |
                                        Validator::VALUE_SINGLE |
                                        Validator::VALUE_PRIMITIVE) ==
            JSONSL_ERROR_SUCCESS) {
            // The root value is a primitive (or a string)
            return Error::PATH_MISMATCH;
        }
        return Error::DOC_NOTJSON;
    }

    // Find last comma, element, or beginning of the array.
    // Rather than fully parse json, simply seek to the last significant
    // JSON character
    const char *e_comma = a_end - 1;
    for (; e_comma != m_doc.at && is_json_ws(*e_comma); --e_comma) {
    }

    newdoc_at(0).assign(m_doc.at, (e_comma - m_doc.at) + 1);

    if (*e_comma == '[' || *e_comma == ',') {
        newdoc_at(1) = m_userval;
        newdoc_at(2).assign(a_end, 1);
        m_result->m_newlen = 3;
    } else if (!is_json_ws(*e_comma)) {
        newdoc_at(1) = loc_COMMA;
        newdoc_at(2) = m_userval;
        newdoc_at(3).assign(a_end, 1);
        m_result->m_newlen = 4;
    } else {
        // Couldn't find a non-space, ',' or '[' character
        return Error::DOC_NOTJSON;
    }
    return Error::SUCCESS;
}

Error
Operation::do_list_append()
{

    if (m_path->size() == 1 && m_optype.base() == Command::ARRAY_APPEND) {
        // i.e. only the root element
        return do_empty_append();
    }

    Error rv;

    // Find the match itself, no magic needed!
    bool is_unique = m_optype.base() == Command::ARRAY_ADD_UNIQUE;
    if (is_unique) {
        m_match.ensure_unique = trim_value(m_userval);
    }
    rv = do_match_common(Match::GET_MATCH_ONLY);
    if (!rv.success()) {
        // Parse error (ENOENT excluded)
        return rv;
    }

    if (m_match.matchres != JSONSL_MATCH_COMPLETE) {
        // Not complete. Determine if mkdir_p should be used
        if (m_optype.is_mkdir_p()) {
            return do_mkdir_p(MKDIR_P_ARRAY);
        }
        return Error::PATH_ENOENT;
    }

    // All other errors should be handled above
    Expects(m_match.matchres == JSONSL_MATCH_COMPLETE);

    // Incorrect terminal type!
    if (m_match.type != JSONSL_T_LIST) {
        return Error::PATH_MISMATCH;
    }

    if (is_unique && m_match.unique_item_found) {
        // Unique item already exists
        return Error::DOC_EEXISTS;
    }
    const Loc& array_loc = m_match.loc_deepest;

    if (m_match.num_children == 0) {
        // Special case, no children; append and prepend are the same here!
        return insert_singleton_element();
    }

    /* Last element */
    newdoc_at(0).end_at_end(m_doc, array_loc, Loc::NO_OVERLAP);
    /* Insert comma */
    newdoc_at(1) = loc_COMMA;
    /* User */
    newdoc_at(2) = m_userval;
    /* Parent end */
    newdoc_at(3).begin_at_end(m_doc, array_loc, Loc::OVERLAP);

    m_result->m_newlen = 4;
    return Error::SUCCESS;
}

Error
Operation::do_insert()
{
    auto& lastcomp = m_path->get_component(m_path->size()-1);
    if (lastcomp.ptype != JSONSL_PATH_NUMERIC) {
        return Error::PATH_EINVAL;
    }
    if (lastcomp.is_neg) {
        // Negative paths are invalid for insert operations
        return Error::PATH_EINVAL;
    }

    Error status = do_match_common(Match::GET_MATCH_ONLY);
    if (!status.success()) {
        return status;
    }

    if (m_match.matchres == JSONSL_MATCH_COMPLETE) {
        const Loc& match_loc = m_match.loc_deepest;

        /*
         * DOCNEW[0] = ... [
         * DOCNEW[1] = USER
         * DOCNEW[2] = ,
         * DOCNEW[3] = MATCH
         */
        m_result->m_newlen = 4;
        newdoc_at(0).end_at_begin(m_doc, match_loc, Loc::NO_OVERLAP);
        newdoc_at(1) = m_userval;
        newdoc_at(2) = loc_COMMA;
        newdoc_at(3).begin_at_begin(m_doc, match_loc);
        return Error::SUCCESS;
    }
    if (m_match.immediate_parent_found) {
        const Loc& array_loc = m_match.loc_deepest;
        if (m_match.num_siblings == 0 && lastcomp.idx == 0) {
            // Equivalent to prepend/push_first
            /*
             * DOCNEW[0] = ... [
             * DOCNEW[1] = USER
             * DOCNEW[2] = ] ...
             */
            m_result->m_newlen = 3;
            newdoc_at(0).end_at_begin(m_doc, array_loc, Loc::OVERLAP);
            newdoc_at(1) = m_userval;
            newdoc_at(2).begin_at_end(m_doc, array_loc, Loc::OVERLAP);
            return Error::SUCCESS;
        }
        if (lastcomp.idx == m_match.num_siblings) {
            // Equivalent to append/push_last
            /*
             * (assume DOC = [a,b,c,d,e]
             * DOCNEW[0] = e (last char before ']')
             * DOCNEW[1] = , (since there are items in the list)
             * DOCNEW[2] = USER
             * DOCNEW[3] = ]
             */
            m_result->m_newlen = 4;
            newdoc_at(0).end_at_end(m_doc, array_loc, Loc::NO_OVERLAP);
            newdoc_at(1) = loc_COMMA;
            newdoc_at(2) = m_userval;
            newdoc_at(3).begin_at_end(m_doc, array_loc, Loc::OVERLAP);
            return Error::SUCCESS;
        }
        return Error::PATH_ENOENT;
    }
    return Error::PATH_ENOENT;
}

static Error
parse_int64(const Loc& orig, int64_t& outval)
{
    if (!orig.length) {
        // Empty value isn't allowed
        return Error::VALUE_EMPTY;
    }

    auto view = std::string_view{orig.at, orig.length};
    if (view.front() == '-') {
        view.remove_prefix(1);
    }
    if (!view.empty() && view.front() == '0') {
        // Leading zero's is not allowed in the number
        return Error::DELTA_EINVAL;
    }

    auto [ptr, ec] = std::from_chars(orig.at, orig.at + orig.length, outval);
    if (ec == std::errc() && ptr == (orig.at + orig.length) && outval) {
        return Error::SUCCESS;
    }

    // The string contained invalid characters
    // or a value of 0 which isn't allowed for the counter
    return Error::DELTA_EINVAL;
}

Error
Operation::do_arith_op()
{
    Error status;
    int64_t delta;
    int64_t numres = 0;
    // Verify the digit first

    status = parse_int64(m_userval, delta);
    if (!status.success()) {
        return status;
    }

    /* Find the number first */
    status = do_match_common(m_optype.is_mkdir_p() ?
            Match::GET_FOLLOWING_SIBLINGS : Match::GET_MATCH_ONLY);

    if (status != Error::SUCCESS) {
        return status;
    }

    if (m_match.matchres == JSONSL_MATCH_COMPLETE) {
        const Loc& num_loc = m_match.loc_deepest;
        if (m_match.type != JSONSL_T_SPECIAL) {
            return Error::PATH_MISMATCH;
        }
        if (m_match.sflags & ~(JSONSL_SPECIALf_NUMERIC)) {
            return Error::PATH_MISMATCH;
        }
        // Bound the scan to num_loc.length rather than using strtoll(),
        // which would scan past it looking for a non-digit terminator
        // if the matched token sits at the end of a caller-supplied,
        // non-NUL-terminated buffer.
        auto [ptr, ec] = std::from_chars(
                num_loc.at, num_loc.at + num_loc.length, numres);
        if (ec == std::errc::result_out_of_range) {
            return Error::NUM_E2BIG;
        }
        if (ec != std::errc() || ptr != num_loc.at + num_loc.length) {
            // sflags being purely JSONSL_SPECIALf_NUMERIC normally means
            // num_loc is a clean digit sequence, but a truncated/
            // incomplete document fed to jsonsl (e.g. one missing its
            // closing bracket) can surface a degenerate match here.
            // Reject it rather than trusting content we couldn't
            // actually parse.
            return Error::PATH_MISMATCH;
        }

        /* Calculate what to place inside the buffer. We want to be gentle
         * here and not force 64 bit C arithmetic to confuse users, so use
         * proper integer overflow/underflow with a 64 (or rather, 63) bit
         * limit. */
        if (delta >= 0 && numres >= 0) {
            if (std::numeric_limits<int64_t>::max() - delta < numres) {
                return Error::DELTA_OVERFLOW;
            }
        } else if (delta < 0 && numres < 0) {
            if (delta < std::numeric_limits<int64_t>::min() - numres) {
                return Error::DELTA_OVERFLOW;
            }
        }

        numres += delta;
        m_result->m_numbuf = std::to_string(numres);
    } else {
        if (!m_optype.is_mkdir_p() && !m_match.immediate_parent_found) {
            return Error::PATH_ENOENT;
        }

        if (m_match.type != JSONSL_T_OBJECT) {
            return Error::PATH_ENOENT;
        }

        m_result->m_numbuf = std::to_string(delta);
        m_userval.at = m_result->m_numbuf.data();
        m_userval.length = m_result->m_numbuf.size();
        m_optype = Command::DICT_ADD_P;
        if ((status = do_store_dict()) != Error::SUCCESS) {
            return status;
        }
        m_result->m_match = m_match.loc_deepest = m_userval;
        return Error::SUCCESS;
    }

    // Unlike other ops, we modify the match value itself, as this is an
    // in/out parameter

    /* Preamble */
    newdoc_at(0).end_at_begin(m_doc, m_match.loc_deepest, Loc::NO_OVERLAP);

    /* New number */
    newdoc_at(1).at = m_result->m_numbuf.data();
    newdoc_at(1).length = m_result->m_numbuf.size();

    /* Postamble */
    newdoc_at(2).begin_at_end(m_doc, m_match.loc_deepest, Loc::NO_OVERLAP);
    m_result->m_newlen = 3;

    m_match.loc_deepest.at = m_result->m_numbuf.data();
    m_match.loc_deepest.length = m_result->m_numbuf.size();
    m_result->m_match = m_match.loc_deepest;
    return Error::SUCCESS;
}

/** How a user value must be validated (see precheck_value()) */
enum class ValuePrecheck {
    /** The value must be validated with `Validator::validate()` */
    NeedsJsonsl,
    /** Validating the syntax with `is_strictly_valid()` is sufficient */
    SyntaxOnly,
    /** The value is invalid (a container where a primitive is required) */
    Rejected,
};

/**
 * Check whether the byte-by-byte `Validator::validate()` pass can be bypassed
 * for a non-empty, whitespace-trimmed user value:
 *
 * - Values without a `[` or `{` anywhere (with `VALUE_SINGLE`) can't contain
 *   a container, so they have a nesting depth of 1 and strict JSON syntax
 *   validation (`is_strictly_valid()`, which also rejects multiple values)
 *   is both necessary and sufficient. Looking for the brackets anywhere is
 *   cheap and conservative: a string containing one (`"a[b"`) or malformed
 *   input (`1[2]`) is left to jsonsl.
 * - Single container values (`VALUE_SINGLE` starting with `[` or `{`) are
 *   rejected immediately when `VALUE_PRIMITIVE` is required, or verified in
 *   place with the SIMD structural scanner (`scan_container(trimmed, depth)`).
 * - Multi-element array payloads (exactly `Validator::PARENT_ARRAY`, without
 *   any `VALUE_*` flag) without a `[` or `{` anywhere, or consisting of a
 *   single container that passes `scan_container(trimmed, depth)`, also only
 *   require strict syntax validation.
 *
 * Any malformed or overly-deep container returns `NeedsJsonsl` so that
 * `Validator::validate()` runs and preserves `jsonsl`'s exact error precedence
 * (`VALUE_ETOODEEP` vs `VALUE_CANTINSERT`). Examples (mode, value -> result):
 *
 *     PARENT_DICT|VALUE_SINGLE, 42           SyntaxOnly
 *     PARENT_DICT|VALUE_SINGLE, "a[b"        NeedsJsonsl (contains a '[')
 *     PARENT_DICT|VALUE_SINGLE, {"a":[1]}    SyntaxOnly (if within depth)
 *     PARENT_ARRAY|VALUE_SINGLE|VALUE_PRIMITIVE, [1]    Rejected
 *     PARENT_ARRAY, 1,2,"x"                  SyntaxOnly
 *     PARENT_ARRAY, 1,[2]                    NeedsJsonsl
 *
 * @param trimmed User value with leading and trailing JSON whitespace removed
 * @param mode Validator mode flags (`PARENT_*` and `VALUE_*`)
 * @param depth Maximum allowed nesting depth for the value
 * @return How the value must be validated
 */
static ValuePrecheck precheck_value(std::string_view trimmed,
                                    int mode,
                                    size_t depth) {
    if (depth < 1) {
        // With a depth limit of 0 even a primitive is too deep: jsonsl
        // reports VALUE_ETOODEEP for every value, before any other error
        // (see testPrimitiveWithDeepContainerPrecedence)
        return ValuePrecheck::NeedsJsonsl;
    }
    const auto syntax_only_if = [](bool condition) {
        return condition ? ValuePrecheck::SyntaxOnly
                         : ValuePrecheck::NeedsJsonsl;
    };
    const auto is_scanned_container = [trimmed, depth]() {
        const auto scan = Subdoc::scan_container(trimmed, depth);
        return scan.status == Subdoc::ArrayScanResult::Status::Success &&
               scan.length == trimmed.size();
    };
    const char first = trimmed.front();
    const bool starts_container = (first == '[' || first == '{');
    if ((mode & Subdoc::Validator::VALUE_SINGLE) != 0) {
        if (!starts_container) {
            return syntax_only_if(trimmed.find_first_of("[{") ==
                                  std::string_view::npos);
        }
        if ((mode & Subdoc::Validator::VALUE_PRIMITIVE) != 0) {
            return ValuePrecheck::Rejected;
        }
        return syntax_only_if(is_scanned_container());
    }
    if (mode == Subdoc::Validator::PARENT_ARRAY) {
        if (!starts_container) {
            return syntax_only_if(trimmed.find_first_of("[{") ==
                                  std::string_view::npos);
        }
        return syntax_only_if(is_scanned_container());
    }
    return ValuePrecheck::NeedsJsonsl;
}

Error Operation::validate(int mode, size_t depth) const {
    if (m_userval.empty()) {
        return Error::VALUE_EMPTY;
    }

    // A value consisting of only whitespace doesn't contain any JSON
    // value. It must be rejected explicitly as it would otherwise pass
    // the validation of array values ("[ ]" is a valid, empty, array),
    // and be inserted as an empty element (e.g. [1, ] or [ ,1]).
    const std::string_view trimmed = trim_json_ws(m_userval.to_view());
    if (trimmed.empty()) {
        return Error::VALUE_CANTINSERT;
    }

    switch (precheck_value(trimmed, mode, depth)) {
    case ValuePrecheck::Rejected:
        return Error::VALUE_CANTINSERT;
    case ValuePrecheck::SyntaxOnly:
        if (!is_strictly_valid(mode)) {
            return Error::VALUE_CANTINSERT;
        }
        return Error::SUCCESS;
    case ValuePrecheck::NeedsJsonsl:
        break;
    }

    int rv = Validator::validate(m_userval, m_jsn, depth, mode);
    switch (rv) {
    case JSONSL_ERROR_SUCCESS:
        // jsonsl checks the depth and the shape of the value, but it
        // doesn't detect all invalid JSON; verify the syntax strictly
        // as well so that the value can't produce an invalid document
        if (!is_strictly_valid(mode)) {
            return Error::VALUE_CANTINSERT;
        }
        return Error::SUCCESS;
    case JSONSL_ERROR_LEVELS_EXCEEDED:
        return Error::VALUE_ETOODEEP;
    default:
        return Error::VALUE_CANTINSERT;
    }
}

/**
 * Check that the user's value is valid JSON in the context it's inserted in
 * with a strict JSON validator. jsonsl (used by Validator::validate())
 * accepts some invalid JSON, such as invalid UTF-8, which would otherwise be
 * inserted verbatim into the document.
 *
 * @param mode The Validator mode the value was validated with
 * @return true if the value is valid
 */
bool Operation::is_strictly_valid(int mode) const {
    const std::string_view value{m_userval.at, m_userval.length};
    if ((mode & ~Validator::VALUE_PRIMITIVE) == Validator::PARENT_ARRAY) {
        // The value may be a series of array elements (1,2), which is only
        // valid JSON as the content of an array. Validate it in place
        // (without copying it) as such.
        return m_checker->validateChunks({"[", value, "]"});
    }
    // Otherwise the value must be a single JSON value, which is valid JSON
    // on its own (surrounding whitespace is permitted)
    return m_checker->validate(value);
}

/**
 * Check that a path component may be written to the document as a
 * dictionary key. The component is copied verbatim between the quotes of
 * the key, so it must be valid JSON string content (for instance it can't
 * contain an unescaped '"', control characters, invalid escape sequences or
 * invalid UTF-8).
 *
 * @param component The path component to check
 * @return true if the component is a valid key
 */
bool Operation::is_valid_key(const Path::Component& component) const {
    return m_checker->validateChunks(
            {"\"",
             std::string_view{component.escaped, component.nescaped},
             "\""});
}

size_t Operation::get_maxdepth(DepthMode mode) const {
    if (mode == DepthMode::PATH_HAS_NEWKEY) {
        Expects(m_path->size() <= (Limits::MAX_COMPONENTS + 1));
        return (Limits::MAX_COMPONENTS + 1) - m_path->size();
    }
    Expects(m_path->size() <= (Limits::MAX_COMPONENTS));
    return Limits::MAX_COMPONENTS - m_path->size();
}

Error
Operation::op_exec(const char *pth, size_t npth)
{
    int rv = m_path->parse(pth, npth);
    Error status;

    if (rv != 0) {
        if (rv == JSONSL_ERROR_LEVELS_EXCEEDED) {
            return Error::PATH_E2BIG;
        }
        return Error::PATH_EINVAL;
    }

    switch (m_optype) {
    case Command::GET:
    case Command::EXISTS:
        status = do_match_common(Match::GET_MATCH_ONLY);
        if (status != Error::SUCCESS) {
            return status;
        }
        return do_get();

    case Command::DICT_ADD:
    case Command::DICT_ADD_P:
    case Command::DICT_UPSERT:
    case Command::DICT_UPSERT_P:
    case Command::REPLACE:
        if (m_path->size() == 1) {
            /* Can't perform these operations on the root element since they
             * will invalidate the JSON or are otherwise meaningless. */
            return Error::VALUE_CANTINSERT;
        }

        // The value replaces (or is stored under) a single entry, so it must
        // be a single JSON value. Validating it as the value of a dictionary
        // entry alone would accept for instance 1,"key":2 (which would add
        // another key to an object, or produce invalid JSON in an array).
        status = validate(Validator::PARENT_DICT | Validator::VALUE_SINGLE,
                          get_maxdepth(PATH_HAS_NEWKEY));
        if (!status.success()) {
            return status;
        }
        status = do_match_common(Match::GET_MATCH_ONLY);
        if (!status.success()) {
            return status;
        }
        return do_store_dict();

    case Command::REMOVE:
        if (m_path->size() == 1) {
            // Can't remove root element!
            return Error::VALUE_CANTINSERT;
        }
        return do_remove();

    case Command::ARRAY_PREPEND:
    case Command::ARRAY_PREPEND_P:
        status = validate(Validator::PARENT_ARRAY, get_maxdepth(PATH_IS_PARENT));
        if (!status.success()) {
            return status;
        }
        return do_list_prepend();

    case Command::ARRAY_APPEND:
    case Command::ARRAY_APPEND_P:
    case Command::ARRAY_ADD_UNIQUE:
    case Command::ARRAY_ADD_UNIQUE_P: {
        int validmode = Validator::PARENT_ARRAY;
        if (m_optype.base() == Command::ARRAY_ADD_UNIQUE) {
            // Uniqueness must contain a single, primitive value.
            validmode |= Validator::VALUE_PRIMITIVE | Validator::VALUE_SINGLE;
        }

        status = validate(validmode, get_maxdepth(PATH_IS_PARENT));
        if (!status.success()) {
            return status;
        }
        return do_list_append();
    }

    case Command::ARRAY_INSERT:
        status = validate(Validator::PARENT_ARRAY, get_maxdepth(PATH_HAS_NEWKEY));
        if (!status.success()) {
            return status;
        }
        return do_insert();

    case Command::ARRAY_REMOVE_FIRST:
    case Command::ARRAY_REMOVE_ALL:
        // Value to remove must be a single, primitive value - same as
        // ARRAY_ADD_UNIQUE.
        status = validate(Validator::PARENT_ARRAY |
                                   Validator::VALUE_PRIMITIVE |
                                   Validator::VALUE_SINGLE,
                           get_maxdepth(PATH_IS_PARENT));
        if (!status.success()) {
            return status;
        }
        return do_array_remove_value(m_optype.base() ==
                                      Command::ARRAY_REMOVE_ALL);

    case Command::ARRAY_INDEX_OF:
        // Value to look for must be a single, primitive value - same as
        // ARRAY_ADD_UNIQUE.
        status = validate(Validator::PARENT_ARRAY | Validator::VALUE_PRIMITIVE |
                                  Validator::VALUE_SINGLE,
                          get_maxdepth(PATH_IS_PARENT));
        if (!status.success()) {
            return status;
        }
        return do_array_index_of();

    case Command::COUNTER:
    case Command::COUNTER_P:
        // no need to check for depth here, since if the path itself is too
        // big, it will fail during path parse-time
        return do_arith_op();

    case Command::GET_COUNT:
        return do_container_size();

    default:
        return Error::GLOBAL_ENOSUPPORT;

    }
}

Operation::Operation()
    : m_path(new Path()),
      m_jsn(Match::jsn_alloc()),
      // The vectorized implementation is as strict as the scalar one, and
      // a lot faster for values with long strings
      m_checker(std::make_unique<JSON_checker::Validator>(true)),
      m_optype(Command::GET),
      m_result(nullptr) {
}

Operation::~Operation()
{
    clear();
    delete m_path;
    Match::jsn_free(m_jsn);
}

void
Operation::clear()
{
    m_path->clear();
    m_match.clear();
    m_userval.length = 0;
    m_userval.at = nullptr;
    m_result = nullptr;
    m_optype = Command::GET;
}

/* Misc */
const char *
Error::description() const
{
    switch (m_code) {
    case Error::SUCCESS:
        return "Success";
    case Error::PATH_ENOENT:
        return "Requested path does not exist in document";
    case Error::PATH_MISMATCH:
        return "The path specified treats an existing document entry as the wrong type";
    case Error::PATH_EINVAL:
        return "Path syntax error";
    case Error::DOC_NOTJSON:
        return "The document is not JSON";
    case Error::DOC_EEXISTS:
        return "The requested path already exists";
    case Error::PATH_E2BIG:
        return "The path is too big";
    case Error::NUM_E2BIG:
        return "The number specified by the path is too big";
    case Error::DELTA_EINVAL:
        return "Invalid delta: Either not a number, 0, or not within int64 range";
    case Error::DELTA_OVERFLOW:
        return "Performing the counter operation would result in an underflow or overflow";
    case Error::VALUE_CANTINSERT:
        return "The new value cannot be inserted in the context of the path, as it would invalidate the JSON";
    case Error::VALUE_EMPTY:
        return "Expected non-empty value for command";
    case Error::VALUE_ETOODEEP:
        return "Adding this value would make the document too deep";
    case Error::VALUE_ENOENT:
        return "The requested value does not exist in the array";
    case Error::GLOBAL_ENOSUPPORT:
        return "Operation not implemented";
    case Error::DOC_ETOODEEP:
        return "Document is too deep to parse";
    }

    return "Unknown error code";
}
