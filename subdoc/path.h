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

#include "jsonsl_header.h"
#include "subdoc-api.h"
#include <array>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

typedef jsonsl_jpr_component_st PathComponent;

class PathComponentInfo : public jsonsl_jpr_st {
public:
    PathComponentInfo(PathComponent* comps = nullptr, size_t n = 0) {
        components = comps;
        ncomponents = n;
        basestr = nullptr;
        orig = nullptr;
        norig = 0;
        match_type = 0;
    }

    size_t size() const { return ncomponents; }

    bool empty() const { return size() == 0; }

    PathComponent& operator[](size_t ix) const { return get_component(ix); }
    PathComponent& get_component(size_t ix) const { return components[ix]; }
    PathComponent& back() const { return get_component(size()-1); }

    /**Adds a component (without bounds checking)
     * @return the newly added component*/
    PathComponent& add(jsonsl_jpr_type_t ptype) {
        PathComponent& ret = get_component(size());
        ret.ptype = ptype;
        ncomponents++;
        return ret;
    }

    void pop() {
        ncomponents--;
    }

    using iterator = PathComponent*;
    iterator begin() const {
        return components;
    }
    iterator end() const {
        return components + size();
    }
};

namespace Subdoc {
/**
 * Path limits:
 *
 * Path limits are designed to avoid abuse of the server by making paths too
 * deep. The jsonsl parser has a fixed limit of depth (adjustable at runtime,
 * but it is still fixed when allocating it).
 *
 * In the context of JSONSL, each JSON document contains an ephemeral "root"
 * object which is at level 0. The actual top-level object (the list or object)
 * is considered to be at level 1, and any of its children are considered to be
 * level 2 and so on. Thus for example
 *
 * @code
 * L0
 *    L1
 *    {
 *       L2
 *       "foo"
 *       :
 *       "bar"
 *    }
 * @endcode
 *
 * and so on.
 *
 * It also follows that a maximum depth of 1 only allows a top level (empty)
 * object.
 *
 */
class Limits {
public:
    static const size_t MAX_COMPONENTS = 32;
    static const size_t PARSER_DEPTH = MAX_COMPONENTS + 1;
    static const size_t PATH_COMPONENTS_ALLOC = MAX_COMPONENTS + 1;
};

class Path : public PathComponentInfo {
public:
    typedef PathComponent Component;
    typedef PathComponentInfo CompInfo;

    Path();
    ~Path() = default;

    Path(const Path&) = delete;
    Path& operator=(const Path&) = delete;
    Path(Path&&) = delete;
    Path& operator=(Path&&) = delete;

    void clear();
    int parse(const char *, size_t);
    /**
     * Parse a NUL-terminated path.
     *
     * @param path the path, or nullptr (which is rejected)
     * @return JSONSL_ERROR_JPR_BADPATH if path is nullptr, otherwise the
     *         result of parse(const char*, size_t)
     */
    int parse(const char* path) {
        if (path == nullptr) {
            return JSONSL_ERROR_JPR_BADPATH;
        }
        return parse(path, strlen(path));
    }
    int parse(std::string_view path) {
        return parse(path.data(), path.size());
    }
    /**
     * Reject temporaries: the components of the parsed path reference the
     * path's buffer, so a temporary std::string would leave them dangling
     * once this call returns.
     */
    int parse(std::string&&) = delete;

    std::array<Component, Limits::PATH_COMPONENTS_ALLOC> components_s{};
    jsonsl_error_t add_array_index(long ixnum);
    /** True if there is a negative array index in the path */
    bool has_negix{false};

private:
    char* alloc_buffer(size_t len);
    const char* convert_escaped(const char* src, size_t& len);
    const char* unescape_json(const char* src, size_t& len);
    int add_num_component(const char* component, size_t len);
    int add_str_component(const char* component, size_t len, int n_backtick);
    int parse_bracket(const char* path, size_t len, size_t* n_comsumed);
    int parse_string(const char* path, size_t len, size_t* n_consumed);

    /**
     * Buffer holding the unescaped backtick components and the decoded
     * components (see alloc_buffer()), which avoids any dynamic
     * allocations for all normal paths.
     */
    std::array<char, 1024> m_unescaped_buf;
    /** Number of bytes of m_unescaped_buf in use */
    size_t m_unescaped_len{0};
    /** Unescaped components which don't fit in m_unescaped_buf */
    std::vector<std::unique_ptr<std::string>> m_overflow;
    /** Scratch space for decoding a component (reused between parses) */
    std::string m_decoded;
};
} // namespace Subdoc
