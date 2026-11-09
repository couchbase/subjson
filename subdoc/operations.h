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

#include "subdoc-api.h"
#include "loc.h"
#include "path.h"
#include "match.h"

#include <gsl/gsl-lite.hpp>

#include <array>
#include <memory>

namespace JSON_checker {
class Validator;
}

namespace Subdoc {

/**
 * This class acts as a user-allocated buffer region for the Operation
 * object to store results.
 *
 * This will be treated as an "out" param
 */
class Result {
public:
    Result() = default;
    Result(const Result&) = delete;
    Result& operator=(const Result&) = delete;

    /**
     * Returns the segments of the new document. Note that the underlying
     * buffer (the one used in Operation::set_doc()) as well as this object
     * itself (i.e. the Result object) must both still remain valid for
     * the returned buffer's contents to be considered valid. The segments
     * may also refer to the value (Operation::set_value()) and to the path
     * passed to Operation::op_exec(), including the Operation's buffer of
     * decoded keys for the new key of Command::DICT_ADD and
     * Command::DICT_UPSERT, so they are only valid until the next call to
     * Operation::op_exec() or Operation::clear() (see Operation::op_exec()).
     * @return a Buffer object representing the layout of the new document.
     */
    const Buffer<Loc> newdoc() const {
        return Buffer<Loc>(m_newdoc.data(), m_newlen);
    }

    /**
     * For operations which result in a match returned to the user (e.g.
     * Command::GET, Command::COUNTER), the result is returned here.
     *
     * The returned @ref Loc may refer to regions within the input document
     * (Operation::set_doc()), and thus should be considered invalid when the
     * buffer passed to Operation::set_doc() has been modified.
     *
     * @return The location of the match.
     */
    const Loc& matchloc() const { return m_match; }

    /**
     * For operations that are non-subjson, this method provides a way to
     * pass around results within the existing infrastructure.
     *
     * Care should be taken with this method to ensure that match is a valid Loc
     *
     * @param match The match location
     */
    void set_matchloc(Loc match) {
        m_match = match;
    }

    bool push_newdoc(Loc newLoc) {
        if (m_newlen >= m_newdoc.size()) {
            return false;
        }
        m_newdoc[m_newlen++] = newLoc;
        return true;
    }

    void clear() {
        m_bkbuf.clear();
        m_numbuf.clear();
        m_match.length = 0;
        m_newlen = 0;
    }
private:
    friend class Operation;
    std::string m_bkbuf;
    std::string m_numbuf;
    std::array<Loc, 8> m_newdoc;
    size_t m_newlen = 0; // The number of Locs used in m_newdoc
    Loc m_match;
};

class Operation {
public:
    Operation();
    void clear();
    ~Operation();
    /**
     * Execute the operation on a path, storing the outcome in the result
     * buffer (set_result_buf()).
     *
     * The result may refer to the document (set_doc()), the value
     * (set_value()), the path and the Operation's buffer of decoded path
     * keys (for the new key of Command::DICT_ADD and Command::DICT_UPSERT).
     * Parsing the path of the next call resets that buffer, so the result
     * must be consumed (or copied) before the next call to op_exec() or
     * clear(), and while the document, the value and the path are
     * unchanged.
     *
     * @param pth the path
     * @param npth the length of the path
     * @return the status of the operation
     */
    Error op_exec(const char *pth, size_t npth);
    /**
     * Execute the operation on a NUL-terminated path.
     *
     * @param path the path, or nullptr (which is rejected)
     * @return Error::PATH_EINVAL if path is nullptr, otherwise the result
     *         of the operation
     */
    Error op_exec(const char* path) {
        if (path == nullptr) {
            return Error::PATH_EINVAL;
        }
        return op_exec(path, strlen(path));
    }
    Error op_exec(std::string_view path) {
        return op_exec(path.data(), path.size());
    }
    /**
     * Reject temporaries: the components of the parsed path (and the new
     * key of DICT_ADD and DICT_UPSERT in the result) reference the path's
     * buffer, so a temporary std::string would leave them dangling once
     * this call returns.
     */
    Error op_exec(std::string&&) = delete;

    void set_value(const char *s, size_t n) { m_userval.assign(s, n); }
    void set_value(const std::string& s) { set_value(s.c_str(), s.size()); }
    // Reject temporaries: the assigned Loc only references the buffer, so
    // a std::string prvalue/xvalue would leave it dangling once this call
    // returns.
    void set_value(std::string&&) = delete;
    // Convenience for string literals (and other NUL-terminated char
    // arrays with static storage duration), which safely outlive the
    // Operation: set_value("foo") instead of set_value("foo", 3).
    template <size_t N>
    // NOLINTNEXTLINE(modernize-avoid-c-arrays)
    void set_value(const char (&s)[N]) {
        Expects(s[N - 1] == '\0');
        set_value(s, N - 1);
    }
    void set_result_buf(Result *res) { m_result = res; }
    /**
     * Set the document to operate on. The document must be valid JSON; it
     * is only parsed as far as needed to locate the path, so operations on
     * an invalid (e.g. truncated) document may succeed with a partial or
     * incorrect result rather than failing with Error::DOC_NOTJSON.
     * Validate the document first (e.g. with Subdoc::Validator) if it isn't
     * known to be valid.
     *
     * The buffer is referenced (not copied), and must outlive the operation
     * and its result.
     */
    void set_doc(const char *s, size_t n) { m_doc.assign(s, n); }
    void set_doc(const std::string& s) { set_doc(s.c_str(), s.size()); }
    // Reject temporaries: see set_value(std::string&&) above.
    void set_doc(std::string&&) = delete;
    // Convenience for string literals; see set_value(const char (&)[N]).
    template <size_t N>
    // NOLINTNEXTLINE(modernize-avoid-c-arrays)
    void set_doc(const char (&s)[N]) {
        Expects(s[N - 1] == '\0');
        set_doc(s, N - 1);
    }
    void set_code(uint8_t code) { m_optype = code; }

    const Match& match() const { return m_match; }
    const Path& path() const { return *m_path; }
    jsonsl_t parser() const { return m_jsn; }

private:
    /* malloc'd because this block is pretty big (several k) */
    Path *m_path;
    /* cached JSON parser */
    jsonsl_t m_jsn;

    /**
     * Strict JSON validator used (in addition to jsonsl) to validate the
     * user's value, as jsonsl accepts some invalid JSON
     */
    std::unique_ptr<JSON_checker::Validator> m_checker;

    Match m_match;

    /* opcode */
    Command m_optype;

    /* Location of original document */
    Loc m_doc;

    /* Location of the user's "Value" (if applicable) */
    Loc m_userval;

    //! Pointer to result given by user
    Result *m_result;

    Error do_match_common(Match::SearchOptions options);
    Error do_get() const;
    Error do_store_dict();
    Error do_remove();

    enum MkdirPMode {
        MKDIR_P_ARRAY, //!< Insert ... "key": [ value ]
        MKDIR_P_DICT //!< Insert ... "key":value
    };
    Error do_mkdir_p(MkdirPMode mode);
    Error insert_singleton_element();
    Error do_list_append();
    Error do_empty_append();
    Error do_list_prepend();
    Error do_array_remove_value(bool removeAll);
    Error do_array_index_of();
    Error do_arith_op();
    Error do_insert();
    Error do_container_size();

    // Wrapper around Validator::validate(), this omits the
    // passing of arguments we already have (for example, the new object)
    // and also wraps the error code
    Error validate(int mode, size_t depth) const;
    bool is_strictly_valid(int mode) const;
    bool is_valid_key(const Path::Component& component) const;

    enum DepthMode {
        /// Last component of the path is the key for the new item
        PATH_HAS_NEWKEY,
        /// Path consists only of parent elements
        PATH_IS_PARENT
    };
    inline size_t get_maxdepth(DepthMode mode) const;

    //! Equivalent to m_newdoc[n]. This is here so our frequent access
    //! can occupy less line space.
    Loc& newdoc_at(size_t n) {
        Expects(n < m_result->m_newdoc.size());
        return m_result->m_newdoc[n];
    }
};
} // namespace Subdoc
