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

// Template class for dealing with escaped hash keys.
// This is required for comparison: the same key may be written with
// different escapes (e.g. "\/" and "/", or "\n" and "\u000a"), so keys with
// escapes are decoded before they're compared with the (decoded) path
// component.
// Implemented as a template because we might 'customize' the ABI for jsonsl
// depending on the parsing mode.
#include "uescape.h"
#include "loc.h"

namespace Subdoc {
class HashKey {
public:
    template <typename StateType>
    void set_hk_begin(const StateType *, const char *at) {
        m_strvalid = false;
        m_hkstatus = UescapeConverter::Status::SUCCESS;
        m_hkbuf = at + 1;
    }

    template <typename StateType>
    void set_hk_end(const StateType *state) {
        m_hklen = state->pos_cur - (state->pos_begin + 1);
        if (!state->nescapes) {
            m_hkesc = false;
        } else {
            m_hkesc = true;
        }
    }

    const char *get_hk(size_t &nkey) {
        if (!m_hkesc) {
            nkey = m_hklen;
            return m_hkbuf;
        }

        if (m_strvalid) {
            nkey = m_hkstr.size();
            return m_hkstr.c_str();
        }

        m_hkstr.clear();

        m_hkstatus = UescapeConverter::convert(m_hkbuf, m_hklen, m_hkstr);
        m_strvalid = true;
        return get_hk(nkey);
    }

    /**
     * Check if the most recent get_hk() call couldn't decode the key. See
     * hk_status() for why.
     */
    bool hk_error() const {
        return !m_hkstatus;
    }

    /**
     * Get the status of decoding the key in the most recent get_hk() call.
     * A key which isn't valid JSON (Status::is_malformed()) can't be
     * decoded, nor can some keys which are valid JSON (with an escaped NUL
     * or a lone surrogate).
     */
    UescapeConverter::Status hk_status() const {
        return m_hkstatus;
    }

    void hk_rawloc(Loc &loc) const {
        loc.at = m_hkbuf - 1;
        loc.length = m_hklen + 2;
    }

private:
    const char* m_hkbuf = nullptr;
    size_t m_hklen = 0;
    bool m_hkesc = false;
    bool m_strvalid = false;
    UescapeConverter::Status m_hkstatus = UescapeConverter::Status::SUCCESS;
    std::string m_hkstr;
};
}
