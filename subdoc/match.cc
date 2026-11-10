/*
 *     Copyright 2015-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

/* This file does the brunt of iterating through a buffer and determining the
 * offset where a given path may begin or end.. */

#define INCLUDE_JSONSL_SRC
#include "match.h"
#include "array_scan.h"
#include "hkesc.h"
#include "jsonsl_header.h"
#include "util.h"
#include "validate.h"
#include <algorithm>
#include <cstring>
#include <optional>

using namespace Subdoc;

namespace {
struct ParseContext : public HashKey {
    ParseContext(Match* match, Path::CompInfo* jpr, const char* buffer_end)
        : jpr(jpr), match(match), buffer_end(buffer_end) {
    }

    Path::CompInfo* jpr;

    Match *match;

    /** One past the last character of the buffer being parsed */
    const char* buffer_end;

    /**
     * Whether the buffer is fed to the parser in one piece, contiguous in
     * memory up to buffer_end. Set to false when it is fed in pieces, as
     * the scanner (used to locate an array index, or to skip non-matching
     * containers) can only scan contiguous memory and jsonsl can only skip
     * within the buffer it is fed.
     */
    bool buffer_contiguous = true;
};
}

static void push_callback(jsonsl_t jsn,
                          jsonsl_action_t,
                          jsonsl_state_st*,
                          const jsonsl_char_t*);
static void pop_callback(jsonsl_t jsn,
                         jsonsl_action_t,
                         jsonsl_state_st*,
                         const jsonsl_char_t*);
static void next_sibling_push_callback(jsonsl_t jsn,
                                       jsonsl_action_t,
                                       jsonsl_state_st*,
                                       const jsonsl_char_t*);

static ParseContext* get_ctx(const jsonsl_t jsn) {
    return static_cast<ParseContext*>(jsn->data);
}

static int err_callback(jsonsl_t jsn,
                        jsonsl_error_t err,
                        jsonsl_state_st* state,
                        jsonsl_char_t* at) {
    ParseContext *ctx = get_ctx(jsn);
    ctx->match->status = err;
    (void)state; (void)at;
    return 0;
}

/**
 * The maximum nesting depth of the container (which was just pushed) for
 * the scanner, which is the same as jsonsl's: jsonsl needs a stack level
 * for every value, so containers may be nested until the last level, and
 * a container at the last level must be empty (see scan_array()).
 */
static size_t jsonsl_depth_limit(const jsonsl_t jsn,
                                 const jsonsl_state_st* st) {
    return st->level < jsn->levels_max ? jsn->levels_max - st->level : 0;
}

/**
 * Locate the end of the matched array (or object) with scan_array() (or
 * scan_container()) rather than letting jsonsl parse all of its contents,
 * then stop the parser. Sets the same fields in the match as
 * pop_callback() would have when popping the container, and reports the
 * same depth error as jsonsl would have.
 *
 * If Match::ensure_unique is set the array is searched for it, and if
 * Match::match_value is set the elements which aren't removed are
 * collected into Match::filtered_buf (see filter_array()).
 *
 * @param st The state of the matched container
 * @param at Pointer to the opening bracket (or brace) of the matched
 *           container
 */
static void scan_matched_container(jsonsl_t jsn,
                                   ParseContext* ctx,
                                   const jsonsl_state_st* st,
                                   const jsonsl_char_t* at) {
    Match* m = ctx->match;
    jsonsl_stop(jsn);

    const std::string_view array{at, static_cast<size_t>(ctx->buffer_end - at)};
    const size_t max_depth = jsonsl_depth_limit(jsn, st);
    const auto result = [m, at, array, max_depth]() {
        if (*at == '{') {
            return scan_container(array, max_depth);
        }
        if (m->match_value.at) {
            return filter_array(array,
                                {m->match_value.at, m->match_value.length},
                                m->remove_all_matches,
                                *m->filtered_buf,
                                max_depth);
        }
        return scan_array(array,
                          {m->ensure_unique.at, m->ensure_unique.length},
                          max_depth);
    }();

    switch (result.status) {
    case ArrayScanResult::Status::Success:
        m->loc_deepest.at = at;
        m->loc_deepest.length = result.length;
        m->immediate_parent_found = 1;
        // jsonsl counts both the keys and the values in an object
        m->num_children =
                *at == '{' ? result.num_elements * 2 : result.num_elements;
        m->value_removed = result.num_removed != 0;
        return;
    case ArrayScanResult::Status::Found:
        m->unique_item_found = 1;
        m->unique_item_position = result.found_index;
        return;
    case ArrayScanResult::Status::NonPrimitive:
        m->matchres = JSONSL_MATCH_TYPE_MISMATCH;
        return;
    case ArrayScanResult::Status::Malformed:
    case ArrayScanResult::Status::Escaped:
        m->status = JSONSL_ERROR_GENERIC;
        return;
    case ArrayScanResult::Status::TooDeep:
        m->status = JSONSL_ERROR_LEVELS_EXCEEDED;
        return;
    }
}

/**
 * Locate the last element of the matched array with scan_array() rather
 * than letting jsonsl parse all of the array's elements, then stop the
 * parser. Sets the same fields in the match as pop_callback() would have
 * when transposing the match to the last element (Match::get_last),
 * except for the type, flags and number of children of the element which
 * are filled in by Match::describe_scanned_element(). Reports the same
 * depth error as jsonsl would have for the array.
 *
 * @param st The state of the matched array
 * @param at Pointer to the opening bracket of the matched array
 */
static void scan_matched_last_element(jsonsl_t jsn,
                                      ParseContext* ctx,
                                      const jsonsl_state_st* st,
                                      const jsonsl_char_t* at) {
    Match* m = ctx->match;
    jsonsl_stop(jsn);

    const auto result =
            scan_array({at, static_cast<size_t>(ctx->buffer_end - at)},
                       {},
                       jsonsl_depth_limit(jsn, st));
    if (result.status == ArrayScanResult::Status::TooDeep) {
        m->status = JSONSL_ERROR_LEVELS_EXCEEDED;
        return;
    }
    if (result.status != ArrayScanResult::Status::Success) {
        m->status = JSONSL_ERROR_GENERIC;
        return;
    }
    if (result.num_elements == 0) {
        // List is empty
        m->matchres = JSONSL_MATCH_UNKNOWN;
        return;
    }

    m->loc_deepest.assign(at + result.element_offset, result.element_length);
    m->match_level = st->level + 1;
    m->immediate_parent_found = 1;
    m->num_siblings = result.num_elements - 1;
    m->position = m->num_siblings;
    m->loc_key.clear();
    m->element_scanned = true;
}

/**
 * Check if the element at the next level of the path can be located with
 * find_array_element() rather than letting jsonsl parse all of the
 * elements preceding it. This is the case when the array is the immediate
 * parent of the final path component, and that component is a (non
 * negative) index.
 *
 * @param st The state of an array which is a possible match
 */
static bool can_scan_to_index(const ParseContext* ctx,
                              const jsonsl_state_st* st) {
    const Match* m = ctx->match;
    if (!ctx->buffer_contiguous || st->type != JSONSL_T_LIST || m->get_last ||
        m->ensure_unique.at || m->match_value.at ||
        st->level + 1 != ctx->jpr->ncomponents) {
        return false;
    }
    const auto& component = ctx->jpr->components[st->level];
    return component.ptype == JSONSL_PATH_NUMERIC && !component.is_neg;
}

/**
 * Locate the element (with the index given by the final path component)
 * in the array with find_array_element() rather than letting jsonsl parse
 * all of the elements preceding it, then stop the parser. Sets the same
 * fields in the match as push_callback() / pop_callback() (and
 * next_sibling_push_callback()) would have, except for the type, flags
 * and number of children of the element which are filled in by
 * Match::describe_scanned_element().
 *
 * If the array doesn't have that many elements the array itself is the
 * deepest match (the immediate parent), as with jsonsl.
 *
 * @param st The state of the array
 * @param at Pointer to the opening bracket of the array
 */
static void scan_matched_index(jsonsl_t jsn,
                               ParseContext* ctx,
                               const jsonsl_state_st* st,
                               const jsonsl_char_t* at) {
    Match* m = ctx->match;
    jsonsl_stop(jsn);

    const size_t index = ctx->jpr->components[st->level].idx;
    const auto result =
            find_array_element({at, static_cast<size_t>(ctx->buffer_end - at)},
                               index,
                               jsonsl_depth_limit(jsn, st));
    switch (result.status) {
    case ArrayScanResult::Status::Found:
        m->matchres = JSONSL_MATCH_COMPLETE;
        m->loc_deepest.assign(at + result.element_offset,
                              result.element_length);
        m->match_level = st->level + 1;
        m->position = index;
        m->loc_key.clear();
        m->immediate_parent_found = 1;
        if (m->extra_options == Match::GET_FOLLOWING_SIBLINGS) {
            // The number of elements seen until the following sibling (or
            // the end of the array), excluding the match
            m->num_siblings = result.has_next ? index + 1 : index;
        }
        m->element_scanned = true;
        return;
    case ArrayScanResult::Status::Success:
        // The array doesn't have that many elements
        m->loc_deepest.assign(at, result.length);
        m->num_siblings = result.num_elements;
        m->type = JSONSL_T_LIST;
        m->immediate_parent_found = 1;
        return;
    case ArrayScanResult::Status::NonPrimitive:
    case ArrayScanResult::Status::Malformed:
    case ArrayScanResult::Status::Escaped:
        m->status = JSONSL_ERROR_GENERIC;
        return;
    case ArrayScanResult::Status::TooDeep:
        m->status = JSONSL_ERROR_LEVELS_EXCEEDED;
        return;
    }
}

/* Make code a bit more readable */
#define M_POSSIBLE JSONSL_MATCH_POSSIBLE

/**
 * The end of the matched element has been located; stop the parser, or
 * let it continue to the following sibling for
 * Match::GET_FOLLOWING_SIBLINGS.
 */
static void end_of_match(jsonsl_t jsn, const Match* m) {
    // Maybe we need another round to check for siblings?
    if (m->extra_options == Match::GET_FOLLOWING_SIBLINGS) {
        jsn->action_callback_POP = nullptr;
        jsn->action_callback_PUSH = nullptr;

        // We only care for this on push, but in the off chance where
        // this is the final element in the parent *anyway*, the parsing
        // itself should just stop.
        jsn->action_callback = next_sibling_push_callback;
    } else {
        jsonsl_stop(jsn);
    }
}

/**
 * Skip the container (which was just pushed) with scan_container() rather
 * than letting jsonsl parse its contents. jsonsl continues after the
 * closing bracket (or brace) of the container, without calling the POP
 * callback for it. A container which exceeds jsonsl's depth limit isn't
 * skipped, but parsed by jsonsl which reports the error.
 *
 * @param st The state of the container
 * @param at Pointer to the opening bracket (or brace) of the container
 * @return The result of the scan if the container is skipped, or nothing
 *         if jsonsl must parse it (or the container is malformed, in which
 *         case the parser is stopped)
 */
static std::optional<ArrayScanResult> skip_container(jsonsl_t jsn,
                                                     ParseContext* ctx,
                                                     const jsonsl_state_st* st,
                                                     const jsonsl_char_t* at) {
    const auto result =
            scan_container({at, static_cast<size_t>(ctx->buffer_end - at)},
                           jsonsl_depth_limit(jsn, st));
    if (result.status == ArrayScanResult::Status::Success) {
        jsn->skip_bytes = result.length - 1;
        return result;
    }
    if (result.status == ArrayScanResult::Status::Malformed) {
        ctx->match->status = JSONSL_ERROR_GENERIC;
        jsonsl_stop(jsn);
    }
    return {};
}

/**
 * Skip the contents of the string (which was just pushed) with
 * find_string_end() rather than letting jsonsl parse them. jsonsl continues
 * at the closing quote, which pops the string as usual. An unterminated
 * string is left for jsonsl to report.
 *
 * @param at Pointer to the opening quote of the string
 */
static void skip_string(jsonsl_t jsn,
                        const ParseContext* ctx,
                        const jsonsl_char_t* at) {
    const auto end =
            find_string_end({at, static_cast<size_t>(ctx->buffer_end - at)});
    if (end != std::string_view::npos) {
        jsn->skip_bytes = end;
    }
}

/**
 * Skip the members of the object (which was just pushed, and is part of
 * the path) preceding the member with the key of the next path component,
 * with find_object_member() rather than letting jsonsl parse them. jsonsl
 * continues at the comma preceding that member (or at the closing brace if
 * there is no such member) as if it had parsed the members before it.
 *
 * If the scan finds a key with an escape sequence first, the members
 * before it are skipped and jsonsl compares the keys from there.
 *
 * @param st The state of the object
 * @param at Pointer to the opening brace of the object
 */
static void skip_to_member(jsonsl_t jsn,
                           ParseContext* ctx,
                           const jsonsl_state_st* st,
                           const jsonsl_char_t* at) {
    const auto& component = ctx->jpr->components[st->level];
    const auto result =
            find_object_member({at, static_cast<size_t>(ctx->buffer_end - at)},
                               {component.pstr, component.len},
                               jsonsl_depth_limit(jsn, st));
    switch (result.status) {
    case ArrayScanResult::Status::Found:
    case ArrayScanResult::Status::Escaped:
        if (result.found_index != 0) {
            // The comma preceding the member
            size_t comma = result.element_offset - 1;
            while (is_json_ws(at[comma])) {
                --comma;
            }
            jsn->skip_bytes = comma;
            jsn->skip_members = result.found_index;
        }
        return;
    case ArrayScanResult::Status::Success:
        if (result.num_elements != 0) {
            // Continue at the closing brace
            jsn->skip_bytes = result.length - 1;
            jsn->skip_members = result.num_elements;
        }
        return;
    case ArrayScanResult::Status::Malformed:
    case ArrayScanResult::Status::NonPrimitive:
    case ArrayScanResult::Status::TooDeep:
        // Let jsonsl parse the object (and report any errors, for instance
        // in a truncated document, as it would have without the scan)
        return;
    }
}

/**
 * Skip the elements of the array (which was just pushed, and is part of
 * the path) preceding the element with the index of the next path
 * component, with find_array_element() rather than letting jsonsl parse
 * them. jsonsl continues at the comma preceding that element (or at the
 * closing bracket if the array doesn't have that many elements) as if it
 * had parsed the elements before it.
 *
 * @param st The state of the array
 * @param at Pointer to the opening bracket of the array
 */
static void skip_to_element(jsonsl_t jsn,
                            ParseContext* ctx,
                            const jsonsl_state_st* st,
                            const jsonsl_char_t* at) {
    const auto& component = ctx->jpr->components[st->level];
    if (component.ptype != JSONSL_PATH_NUMERIC || component.is_neg ||
        component.idx == 0) {
        return;
    }
    const auto result =
            find_array_element({at, static_cast<size_t>(ctx->buffer_end - at)},
                               component.idx,
                               jsonsl_depth_limit(jsn, st));
    switch (result.status) {
    case ArrayScanResult::Status::Found: {
        // The comma preceding the element
        size_t comma = result.element_offset - 1;
        while (is_json_ws(at[comma])) {
            --comma;
        }
        jsn->skip_bytes = comma;
        jsn->skip_members = component.idx;
        return;
    }
    case ArrayScanResult::Status::Success:
        if (result.num_elements != 0) {
            // Continue at the closing bracket
            jsn->skip_bytes = result.length - 1;
            jsn->skip_members = result.num_elements;
        }
        return;
    case ArrayScanResult::Status::NonPrimitive:
    case ArrayScanResult::Status::Malformed:
    case ArrayScanResult::Status::TooDeep:
    case ArrayScanResult::Status::Escaped:
        // Let jsonsl parse the array (and report any errors as it would
        // have without the scan)
        return;
    }
}

static void push_callback(jsonsl_t jsn,
                          jsonsl_action_t action,
                          jsonsl_state_st* st,
                          const jsonsl_char_t* at) {
    ParseContext *ctx = get_ctx(jsn);
    Match *m = ctx->match;
    jsonsl_state_st* parent = jsonsl_last_state(jsn, st);

    if (st->type == JSONSL_T_HKEY) {
        ctx->set_hk_begin(st, at);
        return;
    }

    // If the parent is a match candidate
    if (parent == nullptr || parent->mres == M_POSSIBLE) {
        unsigned prtype = parent ? parent->type : JSONSL_T_UNKNOWN;
        size_t nkey;
        const char *key;
        key = ctx->get_hk(nkey);
        if (prtype == JSONSL_T_OBJECT && ctx->hk_status().is_malformed()) {
            // A malformed escape: the document isn't JSON. jsonsl rejects
            // a \u escape without four hex digits when it parses the key,
            // so this is only a safeguard.
            m->status = JSONSL_ERROR_ESCAPE_INVALID;
            jsonsl_stop(jsn);
            return;
        }
        if (prtype == JSONSL_T_OBJECT && ctx->hk_error()) {
            // A key which can't be decoded (with an escaped NUL or a lone
            // surrogate, which is valid JSON) can't be written in a path
            // (which can't contain \u escapes), so it doesn't match. Most
            // such keys aren't even decoded, as find_object_member() skips
            // the keys which differ from the path in the first character.
            st->mres = JSONSL_MATCH_NOMATCH;
        } else {
            st->mres = jsonsl_path_match(ctx->jpr, parent, st, key, nkey);
        }

        if (st->mres == JSONSL_MATCH_COMPLETE) {
            m->matchres = JSONSL_MATCH_COMPLETE;
            m->type = st->type;
            m->loc_deepest.at = at;
            m->match_level = st->level;

            if (prtype == JSONSL_T_OBJECT) {
                // The beginning of the key (for "subdoc" purposes) actually
                // _includes_ the opening and closing quotes
                ctx->hk_rawloc(m->loc_key);
                m->position = static_cast<unsigned>(parent->nelem / 2) - 1;

            } else if (prtype == JSONSL_T_LIST) {
                // array[n]
                m->position = static_cast<unsigned>(parent->nelem - 1);
            }

            if (m->get_last && st->type == JSONSL_T_LIST) {
                scan_matched_last_element(jsn, ctx, st, at);
            } else if (m->get_last && st->type == JSONSL_T_OBJECT) {
                // Not a list! Locate the end of the object first, so that
                // a depth error in it is reported as jsonsl would have
                scan_matched_container(jsn, ctx, st, at);
                if (m->status == JSONSL_ERROR_SUCCESS) {
                    m->matchres = JSONSL_MATCH_TYPE_MISMATCH;
                }
            } else if (m->ensure_unique.at) {
                if (st->type != JSONSL_T_LIST) {
                    // Can't check "uniquness" in an array!
                    m->matchres = JSONSL_MATCH_TYPE_MISMATCH;
                    jsonsl_stop(jsn);
                    return;
                }
                scan_matched_container(jsn, ctx, st, at);
            } else if (m->match_value.at) {
                if (st->type != JSONSL_T_LIST) {
                    // Can't remove-by-value from anything but an array!
                    m->matchres = JSONSL_MATCH_TYPE_MISMATCH;
                    jsonsl_stop(jsn);
                    return;
                }
                scan_matched_container(jsn, ctx, st, at);
            } else if (ctx->buffer_contiguous && !m->get_last &&
                       JSONSL_STATE_IS_CONTAINER(st)) {
                // Only the end of the matched container is needed, so skip
                // its contents. jsonsl doesn't pop a skipped container, so
                // record the match here as pop_callback() would have.
                if (const auto result = skip_container(jsn, ctx, st, at)) {
                    m->loc_deepest.length = result->length;
                    m->immediate_parent_found = 1;
                    // jsonsl counts both the keys and the values in an
                    // object
                    m->num_children = st->type == JSONSL_T_OBJECT
                                              ? result->num_elements * 2
                                              : result->num_elements;
                    end_of_match(jsn, m);
                }
            } else if (ctx->buffer_contiguous && st->type == JSONSL_T_STRING) {
                // Only the end of the matched string is needed
                skip_string(jsn, ctx, at);
            }

        } else if (st->mres == JSONSL_MATCH_NOMATCH) {
            // Can't have a match on this tree. Ignore subsequent callbacks here.
            st->ignore_callback = 1;
            if (ctx->buffer_contiguous && JSONSL_STATE_IS_CONTAINER(st)) {
                skip_container(jsn, ctx, st, at);
            } else if (ctx->buffer_contiguous && st->type == JSONSL_T_STRING) {
                skip_string(jsn, ctx, at);
            }

        } else if (st->mres == JSONSL_MATCH_POSSIBLE) {
            // Update our depth thus far
            m->match_level = st->level;
            m->loc_deepest.at = at;
            if (can_scan_to_index(ctx, st)) {
                scan_matched_index(jsn, ctx, st, at);
            } else if (ctx->buffer_contiguous && st->type == JSONSL_T_OBJECT) {
                skip_to_member(jsn, ctx, st, at);
            } else if (ctx->buffer_contiguous && st->type == JSONSL_T_LIST) {
                skip_to_element(jsn, ctx, st, at);
            }
        } else if (st->mres == JSONSL_MATCH_TYPE_MISMATCH) {
            st->ignore_callback = 1;
            m->matchres = JSONSL_MATCH_TYPE_MISMATCH;
        }
    }
    (void)action; /* always push */
}

/*
 * This callback is only invoked if GET_FOLLOWING_SIBLINGS is the option
 * mode.
 */
static void
next_sibling_push_callback(jsonsl_t jsn, jsonsl_action_t action,
    jsonsl_state_st *state, const jsonsl_char_t *)
{
    const jsonsl_state_st *parent;
    ParseContext *ctx = get_ctx(jsn);
    Match *m = ctx->match;

    if (action == JSONSL_ACTION_POP) {
        // We can get a POP callback before a PUSH callback if the match
        // was the last child in the parent. In this case, we are being
        // invoked on a child, not a sibling.
        Expects(state->level == m->match_level - 1U);
        parent = state;

    } else {
        parent = jsonsl_last_state(jsn, state);
    }

    Expects(ctx->match->matchres == JSONSL_MATCH_COMPLETE);
    Expects(ctx->match->extra_options == Match::GET_FOLLOWING_SIBLINGS);

    if (parent != nullptr && parent->mres == JSONSL_MATCH_POSSIBLE) {
        /* Is the immediate parent! */
        if (parent->type == JSONSL_T_OBJECT) {
            unsigned nobj_elem = static_cast<unsigned>(parent->nelem);
            if (action == JSONSL_ACTION_PUSH) {
                Expects(state->type == JSONSL_T_HKEY);
                nobj_elem++;
            }
            m->num_siblings = static_cast<unsigned>(nobj_elem / 2);

        } else if (parent->type == JSONSL_T_LIST) {
            m->num_siblings = static_cast<unsigned>(parent->nelem);
        }
        m->num_siblings--;
    }
    jsonsl_stop(jsn);
}

static void pop_callback(jsonsl_t jsn,
                         jsonsl_action_t,
                         jsonsl_state_st* state,
                         const jsonsl_char_t*) {
    ParseContext *ctx = get_ctx(jsn);
    Match *m = ctx->match;

    if (state->type == JSONSL_T_HKEY) {
        // All we care about is recording the length of the key. We'll use
        // this later on when matching (in the PUSH callback of a new element)
        ctx->set_hk_end(state);
        return;
    }

    if (state->mres == JSONSL_MATCH_COMPLETE) {
        // This is the matched element. Record the end location of the
        // match.
        m->loc_deepest.length = jsn->pos - state->pos_begin;
        m->immediate_parent_found = 1;
        m->num_children = state->nelem;

        if (state->type != JSONSL_T_SPECIAL) {
            m->loc_deepest.length++; /* Include the terminating token */
        } else {
            m->sflags = state->special_flags;
        }

        if (m->get_last) {
            // Arrays and objects are scanned by push_callback(), so this
            // is a primitive which has no last element
            m->matchres = JSONSL_MATCH_TYPE_MISMATCH;
            jsonsl_stop(jsn);

        } else {
            end_of_match(jsn, m);
        }

        return;
    }

    // TODO: Determine if all these checks are necessary, since if everything
    // is correct, parsing should stop as soon as the deepest match is
    // terminated

    // Not a container and not a full match. We can't do anything here.
    if (!JSONSL_STATE_IS_CONTAINER(state)) {
        return;
    }

    // This isn't part of the match tree, so we just ignore it
    if (state->mres != JSONSL_MATCH_POSSIBLE) {
        return;
    }

    // If we haven't bailed out yet, it means this is the deepest most parent
    // match. This can either be the actual parent of the match (if a match
    // is found), or the deepest existing parent which exists in the document.
    // The latter information is needed for MKDIR_P semantics.
    // Record the length of the parent
    m->loc_deepest.length = jsn->pos - state->pos_begin;
    m->loc_deepest.length++; // Always a container. Use trailing token.

    // Record the number of "siblings" in the container. This is used by
    // insertion/removal operations to determine comma placement, if any,
    // before or after the current match.
    if (state->type == JSONSL_T_OBJECT) {
        m->num_siblings = static_cast<unsigned>(state->nelem / 2);
    } else {
        m->num_siblings = static_cast<unsigned>(state->nelem);
    }

    m->type = state->type;

    // Is this the actual parent of the match?
    if (state->level == ctx->jpr->ncomponents-1) {
        m->immediate_parent_found = 1;
    }

    // Since this is the deepest parent we've found, we exit here!
    jsonsl_stop(jsn);
}

/** Set up the parser to run the match described by the context */
static void prepare_parser(jsonsl_t jsn, ParseContext& ctx) {
    jsonsl_enable_all_callbacks(jsn);
    jsn->action_callback_PUSH = push_callback;
    jsn->action_callback_POP = pop_callback;
    jsn->error_callback = err_callback;
    jsn->max_callback_level = ctx.jpr->ncomponents + 1;
    jsn->data = &ctx;
}

int Match::exec_match_simple(const char* value,
                             size_t nvalue,
                             const Path::CompInfo* jpr,
                             jsonsl_t jsn) {
    ParseContext ctx(this, const_cast<Path::CompInfo*>(jpr), value + nvalue);
    status = JSONSL_ERROR_SUCCESS;

    prepare_parser(jsn, ctx);
    jsonsl_feed(jsn, value, nvalue);
    if (status == JSONSL_ERROR_SUCCESS && !jsn->stopfl && jsn->level == 1) {
        if (jsn->stack[1].type == JSONSL_T_SPECIAL) {
            // jsonsl ends (pops) a number, true, false or null when it sees
            // the character following it. When the document is just such a
            // value there's no such character, so supply one to end it.
            jsonsl_feed(jsn, " ", 1);
        } else if (jsn->stack[1].type == JSONSL_T_STRING) {
            // A string is ended (popped) by its closing quote, so a string
            // at the root which hasn't ended is unterminated
            status = JSONSL_ERROR_GENERIC;
        }
    }
    jsonsl_reset(jsn);

    if (status == JSONSL_ERROR_SUCCESS && element_scanned) {
        describe_scanned_element(jsn);
    }
    return 0;
}

/**
 * Check whether the string slice (beginning and ending with `"`, where the
 * closing quote was located by `find_string_end()`) contains only plain
 * unescaped ASCII/UTF-8 characters (>= 0x20) or simple 2-character JSON
 * escapes (`\"`, `\\`, `\/`, `\b`, `\f`, `\n`, `\r`, `\t`). Returns false if
 * the string contains any control character (< 0x20) or `\uXXXX` escape so
 * that `jsonsl` can validate it.
 *
 * @param str The JSON string token including its surrounding quotes
 * @return true if the string is valid without needing jsonsl validation
 */
static bool is_simple_valid_string(std::string_view str) {
    if (str.size() < 2 || str.front() != '"' || str.back() != '"') {
        return false;
    }
    const std::string_view body = str.substr(1, str.size() - 2);
    for (size_t idx = 0; idx < body.size(); ++idx) {
        const auto ch = static_cast<uint8_t>(body[idx]);
        if (ch < 0x20) {
            return false;
        }
        if (ch == '\\') {
            if (idx + 1 >= body.size()) {
                return false;
            }
            const char esc = body[++idx];
            switch (esc) {
            case '"':
            case '\\':
            case '/':
            case 'b':
            case 'f':
            case 'n':
            case 'r':
            case 't':
                break;
            default:
                return false;
            }
        }
    }
    return true;
}

/**
 * Attempt to classify a primitive JSON token (`true`, `false`, `null`, or a
 * base-10 integer without exponent/fraction) directly without invoking
 * `jsonsl`.
 *
 * @param token The trimmed primitive JSON token
 * @return The `jsonsl_special_flags_t` bitmask of the token (which is of the
 *         type `JSONSL_T_SPECIAL`), or `std::nullopt` if jsonsl must parse it
 */
static std::optional<int> classify_special(std::string_view token) {
    if (token.empty()) {
        return std::nullopt;
    }
    const char first = token.front();
    if (first == 't') {
        if (token == "true") {
            return JSONSL_SPECIALf_TRUE;
        }
        return std::nullopt;
    }
    if (first == 'f') {
        if (token == "false") {
            return JSONSL_SPECIALf_FALSE;
        }
        return std::nullopt;
    }
    if (first == 'n') {
        if (token == "null") {
            return JSONSL_SPECIALf_NULL;
        }
        return std::nullopt;
    }
    if (first == '-' || (first >= '0' && first <= '9')) {
        std::string_view digits = token;
        const bool is_neg = (first == '-');
        if (is_neg) {
            digits.remove_prefix(1);
            if (digits.empty()) {
                return std::nullopt;
            }
        }
        if (digits == "0") {
            // As jsonsl: -0 is signed (and 0 unsigned)
            return is_neg ? JSONSL_SPECIALf_SIGNED : JSONSL_SPECIALf_UNSIGNED;
        }
        if (digits.front() < '1' || digits.front() > '9') {
            return std::nullopt;
        }
        for (const char ch : digits) {
            if (ch < '0' || ch > '9') {
                return std::nullopt;
            }
        }
        return is_neg ? JSONSL_SPECIALf_SIGNED : JSONSL_SPECIALf_UNSIGNED;
    }
    return std::nullopt;
}

/**
 * Fill in the type, flags and number of children of the element located
 * by scan_matched_last_element() or scan_matched_index() (in
 * #loc_deepest). The children of a container are counted with
 * scan_container() (its depth was checked when it was located). Common
 * primitives (strings, integers, booleans, null) are classified directly;
 * unusual tokens (floats, `\u` escapes, or malformed primitives) fall back
 * to jsonsl, wrapped in an array (without copying) so that jsonsl can tell
 * where the element ends.
 */
void Match::describe_scanned_element(jsonsl_t jsn) {
    element_scanned = false;
    if (loc_deepest.length == 0) {
        status = JSONSL_ERROR_GENERIC;
        return;
    }

    const char first = *loc_deepest.at;
    if (first == '[' || first == '{') {
        const auto result =
                scan_container({loc_deepest.at, loc_deepest.length});
        if (result.status != ArrayScanResult::Status::Success ||
            result.length != loc_deepest.length) {
            status = JSONSL_ERROR_GENERIC;
            return;
        }
        const bool object = first == '{';
        type = object ? JSONSL_T_OBJECT : JSONSL_T_LIST;
        sflags = 0;
        // jsonsl counts both the keys and the values in an object
        num_children = object ? result.num_elements * 2 : result.num_elements;
        return;
    }

    const std::string_view token{loc_deepest.at, loc_deepest.length};
    if (first == '"') {
        if (find_string_end(token) == token.size() - 1 &&
            is_simple_valid_string(token)) {
            type = JSONSL_T_STRING;
            sflags = 0;
            num_children = 0;
            return;
        }
    } else if (const auto special_flags = classify_special(token)) {
        type = JSONSL_T_SPECIAL;
        sflags = *special_flags;
        num_children = 0;
        return;
    }

    std::array<Path::Component, 2> components{};
    components[0].ptype = JSONSL_PATH_ROOT;
    components[1].ptype = JSONSL_PATH_NUMERIC;
    components[1].is_arridx = 1;
    components[1].idx = 0;
    Path::CompInfo path(components.data(), components.size());

    Match element;
    ParseContext ctx(&element, &path, loc_deepest.at + loc_deepest.length);
    // The wrapping array isn't contiguous with the element in memory
    ctx.buffer_contiguous = false;
    prepare_parser(jsn, ctx);
    jsonsl_feed(jsn, "[", 1);
    if (!jsn->stopfl) {
        jsonsl_feed(jsn, loc_deepest.at, loc_deepest.length);
    }
    if (!jsn->stopfl) {
        jsonsl_feed(jsn, "]", 1);
    }
    jsonsl_reset(jsn);

    if (element.status != JSONSL_ERROR_SUCCESS) {
        status = element.status;
        return;
    }
    if (element.matchres != JSONSL_MATCH_COMPLETE) {
        status = JSONSL_ERROR_GENERIC;
        return;
    }
    type = element.type;
    sflags = element.sflags;
    num_children = element.num_children;
}

/**
 * Advance `ptr` past any JSON insignificant whitespace characters up to `end`.
 *
 * @param ptr Starting pointer
 * @param end One past the end of the buffer
 * @return Pointer to the first non-whitespace byte in `[ptr, end]`, or `end`
 */
static const char* skip_json_ws(const char* ptr, const char* end) noexcept {
    while (ptr < end && is_json_ws(*ptr)) {
        ++ptr;
    }
    return ptr;
}

/**
 * Return true if a nested value starting with `first_char` is the container
 * kind required by the next path component (`'{'` for an object key, `'['` for
 * an array index).
 *
 * @param next_comp The next component in the subdoc path
 * @param first_char The first non-whitespace byte of the current value
 * @return true if `first_char` matches the container type expected by
 *         `next_comp`
 */
static bool matches_next_component_type(const Path::Component& next_comp,
                                        char first_char) noexcept {
    if (next_comp.ptype == JSONSL_PATH_STRING) {
        return first_char == '{';
    }
    if (next_comp.ptype == JSONSL_PATH_NUMERIC) {
        return first_char == '[';
    }
    return false;
}

void Match::reset_match_results() {
    status = JSONSL_ERROR_SUCCESS;
    matchres = 0;
    type = 0;
    sflags = 0;
    match_level = 0;
    position = 0;
    num_siblings = 0;
    num_children = 0;
    immediate_parent_found = 0;
    unique_item_found = 0;
    unique_item_position = 0;
    value_removed = 0;
    element_scanned = false;
    loc_deepest.clear();
    loc_key.clear();
}

Match::DirectMatch Match::record_missing_child(const char* container_begin,
                                               const ArrayScanResult& scan_res,
                                               size_t level,
                                               uint32_t container_type,
                                               bool is_final) {
    status = JSONSL_ERROR_SUCCESS;
    matchres = 0;
    match_level = level;
    loc_deepest.assign(container_begin, scan_res.length);
    num_siblings = scan_res.num_elements;
    type = container_type;
    immediate_parent_found = is_final ? 1 : 0;
    return DirectMatch::Done;
}

/**
 * Complete a direct SIMD match once the starting pointer of the target JSON
 * value (`val_begin`) has been located.
 *
 * @param val_begin Pointer to the first non-whitespace byte of the matched
 *                  value
 * @param buffer_end One past the end of the document buffer
 * @param val_level The 1-based jsonsl nesting level of the matched value
 * @param key Quoted object key (`"..."`) when the parent is a JSON object, or
 *            `std::nullopt` when the value is the root or an array element
 * @param member_pos 0-based position of the member/element within its parent
 * @param jsn The jsonsl parser instance (for depth limits and fallback)
 * @return `DirectMatch::Done` if the match was completed directly, or
 *         `DirectMatch::Fallback` to fall back to jsonsl
 */
Match::DirectMatch Match::complete_direct_value(
        const char* val_begin,
        const char* buffer_end,
        size_t val_level,
        std::optional<std::string_view> key,
        size_t member_pos,
        jsonsl_t jsn) {
    if (val_begin >= buffer_end) {
        return DirectMatch::Fallback;
    }
    const size_t max_depth =
            val_level < jsn->levels_max ? jsn->levels_max - val_level : 0;
    const std::string_view rem{val_begin,
                               static_cast<size_t>(buffer_end - val_begin)};
    const char first = *val_begin;

    if (ensure_unique.at != nullptr || match_value.at != nullptr) {
        if (first != '[') {
            return DirectMatch::Fallback;
        }
        const auto result = [&]() {
            if (match_value.at != nullptr) {
                return filter_array(rem,
                                    {match_value.at, match_value.length},
                                    remove_all_matches,
                                    *filtered_buf,
                                    max_depth);
            }
            return scan_array(
                    rem, {ensure_unique.at, ensure_unique.length}, max_depth);
        }();

        status = JSONSL_ERROR_SUCCESS;
        matchres = JSONSL_MATCH_COMPLETE;
        type = JSONSL_T_LIST;
        loc_deepest.at = val_begin;
        match_level = val_level;
        position = member_pos;
        if (key.has_value()) {
            loc_key.assign(key->data(), key->size());
        } else {
            loc_key.clear();
        }

        switch (result.status) {
        case ArrayScanResult::Status::Success:
            loc_deepest.length = result.length;
            immediate_parent_found = 1;
            num_children = result.num_elements;
            value_removed = result.num_removed != 0;
            return DirectMatch::Done;
        case ArrayScanResult::Status::Found:
            unique_item_found = 1;
            unique_item_position = result.found_index;
            return DirectMatch::Done;
        case ArrayScanResult::Status::NonPrimitive:
            matchres = JSONSL_MATCH_TYPE_MISMATCH;
            return DirectMatch::Done;
        case ArrayScanResult::Status::Malformed:
        case ArrayScanResult::Status::Escaped:
            status = JSONSL_ERROR_GENERIC;
            return DirectMatch::Done;
        case ArrayScanResult::Status::TooDeep:
            status = JSONSL_ERROR_LEVELS_EXCEEDED;
            return DirectMatch::Done;
        }
    }

    size_t val_len = 0;
    uint32_t val_type = 0;
    int val_sflags = 0;
    size_t val_children = 0;

    if (first == '[' || first == '{') {
        const auto scan = scan_container(rem, max_depth);
        if (scan.status != ArrayScanResult::Status::Success) {
            return DirectMatch::Fallback;
        }
        val_len = scan.length;
        val_type = (first == '{') ? JSONSL_T_OBJECT : JSONSL_T_LIST;
        val_children =
                (first == '{') ? scan.num_elements * 2 : scan.num_elements;
    } else if (first == '"') {
        const size_t end_quote = find_string_end(rem);
        if (end_quote == std::string_view::npos) {
            return DirectMatch::Fallback;
        }
        // Like the jsonsl matcher (see skip_string()), only the end of the
        // string is located: its contents aren't validated, as the
        // document must be valid JSON
        val_len = end_quote + 1;
        val_type = JSONSL_T_STRING;
    } else {
        size_t idx = 0;
        while (idx < rem.size()) {
            const char ch = rem[idx];
            if (ch == ',' || ch == '}' || ch == ']' || is_json_ws(ch)) {
                break;
            }
            ++idx;
        }
        if (idx == 0 || idx == rem.size()) {
            return DirectMatch::Fallback;
        }
        const auto special_flags = classify_special(rem.substr(0, idx));
        if (!special_flags) {
            return DirectMatch::Fallback;
        }
        val_type = JSONSL_T_SPECIAL;
        val_sflags = *special_flags;
        val_len = idx;
    }

    if (val_level == 1 && extra_options == Match::GET_FOLLOWING_SIBLINGS &&
        skip_json_ws(val_begin + val_len, buffer_end) != buffer_end) {
        return DirectMatch::Fallback;
    }

    // Verify the delimiter following a non-root object member value, and
    // populate `num_siblings` if `GET_FOLLOWING_SIBLINGS` was requested.
    if (key.has_value()) {
        const char* const after = skip_json_ws(val_begin + val_len, buffer_end);
        if (after >= buffer_end) {
            return DirectMatch::Fallback;
        }
        if (*after == ',') {
            if (extra_options == Match::GET_FOLLOWING_SIBLINGS) {
                const char* const next_key =
                        skip_json_ws(after + 1, buffer_end);
                if (next_key >= buffer_end || *next_key != '"') {
                    return DirectMatch::Fallback;
                }
                num_siblings = member_pos + 1;
            }
        } else if (*after == '}') {
            if (extra_options == Match::GET_FOLLOWING_SIBLINGS) {
                num_siblings = member_pos;
            }
        } else {
            return DirectMatch::Fallback;
        }
    }

    status = JSONSL_ERROR_SUCCESS;
    matchres = JSONSL_MATCH_COMPLETE;
    type = val_type;
    sflags = val_sflags;
    num_children = val_children;
    loc_deepest.assign(val_begin, val_len);
    match_level = val_level;
    position = member_pos;
    immediate_parent_found = 1;
    if (key.has_value()) {
        loc_key.assign(key->data(), key->size());
    } else {
        loc_key.clear();
    }
    return DirectMatch::Done;
}

/**
 * Navigate the path directly using the SIMD structural scanners
 * (`find_object_member`, `find_array_element`, `scan_array`, `scan_container`,
 * and `find_string_end`) without running the byte-by-byte `jsonsl` state
 * machine. Handles positive array indices, negative array indices (`[-1]`),
 * and nested object keys in a single forward pass.
 *
 * Returns `DirectMatch::Fallback` (leaving the caller to fall back to
 * `exec_match_simple` / `exec_match_negix`) if the path or document contains
 * escape sequences in keys, type mismatches on non-leaf components, or
 * malformed JSON tokens.
 *
 * @param value Document buffer pointer
 * @param nvalue Document buffer length
 * @param pth Parsed subdoc path
 * @param jsn The jsonsl parser instance
 * @return `DirectMatch::Done` if the match was fully resolved, or
 *         `DirectMatch::Fallback` to fall back to jsonsl
 */
Match::DirectMatch Match::try_direct_match(const char* value,
                                           size_t nvalue,
                                           const Path* pth,
                                           jsonsl_t jsn) {
    if (!enable_direct_match || nvalue == 0 || pth->size() == 0 ||
        get_last != 0) {
        return DirectMatch::Fallback;
    }

    // The depth checks of the scanners only match the ones of jsonsl when
    // the parser allows at least one level below the deepest path component
    // (jsonsl reports LEVELS_EXCEEDED for some documents the scanners accept
    // when levels_max == pth->size()). This is always the case with the
    // public API, where levels_max is Limits::PARSER_DEPTH and a path has at
    // most Limits::MAX_COMPONENTS components (including the root), but leave
    // lower limits to jsonsl so that the results are identical regardless.
    if (pth->size() >= jsn->levels_max) {
        return DirectMatch::Fallback;
    }

    // The keys of the path are decoded (the path a\"b looks for the key
    // a"b). A key written with escapes in the document is reported as
    // Escaped by find_object_member() (and left to jsonsl), so a decoded
    // key containing a backslash (only matched by a key written with \\)
    // can never be found directly: skip the scans and fall back at once.
    for (size_t idx = 1; idx < pth->size(); ++idx) {
        const auto& comp = (*pth)[idx];
        if (comp.ptype == JSONSL_PATH_STRING &&
            std::memchr(comp.pstr, '\\', comp.len) != nullptr) {
            return DirectMatch::Fallback;
        }
    }

    const char* const buffer_end = value + nvalue;
    const char* cur = skip_json_ws(value, buffer_end);
    if (cur >= buffer_end || (*cur != '{' && *cur != '[')) {
        return DirectMatch::Fallback;
    }

    reset_match_results();

    if (pth->size() == 1) {
        return complete_direct_value(cur, buffer_end, 1, std::nullopt, 0, jsn);
    }

    for (size_t level = 1; level < pth->size(); ++level) {
        const auto& comp = (*pth)[level];
        const bool is_final = (level + 1 == pth->size());
        const size_t max_depth =
                level < jsn->levels_max ? jsn->levels_max - level : 0;
        const std::string_view rem{cur, static_cast<size_t>(buffer_end - cur)};

        if (comp.ptype == JSONSL_PATH_STRING) {
            if (*cur != '{') {
                return DirectMatch::Fallback;
            }
            const auto res =
                    find_object_member(rem, {comp.pstr, comp.len}, max_depth);
            if (res.status == ArrayScanResult::Status::Success) {
                if (pth->has_negix) {
                    return DirectMatch::Fallback;
                }
                return record_missing_child(
                        cur, res, level, JSONSL_T_OBJECT, is_final);
            }
            if (res.status != ArrayScanResult::Status::Found) {
                return DirectMatch::Fallback;
            }

            const char* const key_begin = cur + res.element_offset;
            const size_t key_len = comp.len + 2;
            const char* const after_key =
                    skip_json_ws(key_begin + key_len, buffer_end);
            if (after_key >= buffer_end || *after_key != ':') {
                return DirectMatch::Fallback;
            }
            const char* const val_begin =
                    skip_json_ws(after_key + 1, buffer_end);
            if (val_begin >= buffer_end) {
                return DirectMatch::Fallback;
            }

            if (!is_final) {
                if (!matches_next_component_type((*pth)[level + 1],
                                                 *val_begin)) {
                    return DirectMatch::Fallback;
                }
                cur = val_begin;
                continue;
            }

            return complete_direct_value(val_begin,
                                         buffer_end,
                                         level + 1,
                                         std::string_view{key_begin, key_len},
                                         res.found_index,
                                         jsn);
        }

        if (comp.ptype == JSONSL_PATH_NUMERIC) {
            if (*cur != '[') {
                return DirectMatch::Fallback;
            }
            if (!comp.is_neg) {
                const auto index = static_cast<size_t>(comp.idx);
                const auto res = find_array_element(rem, index, max_depth);
                if (res.status == ArrayScanResult::Status::Success) {
                    if (pth->has_negix) {
                        return DirectMatch::Fallback;
                    }
                    return record_missing_child(
                            cur, res, level, JSONSL_T_LIST, is_final);
                }
                if (res.status != ArrayScanResult::Status::Found ||
                    res.element_length == 0) {
                    return DirectMatch::Fallback;
                }

                const char* const elem_begin = cur + res.element_offset;
                if (!is_final) {
                    if (!matches_next_component_type((*pth)[level + 1],
                                                     *elem_begin)) {
                        return DirectMatch::Fallback;
                    }
                    cur = elem_begin;
                    continue;
                }

                if (ensure_unique.at != nullptr || match_value.at != nullptr) {
                    return complete_direct_value(elem_begin,
                                                 buffer_end,
                                                 level + 1,
                                                 std::nullopt,
                                                 index,
                                                 jsn);
                }

                status = JSONSL_ERROR_SUCCESS;
                matchres = JSONSL_MATCH_COMPLETE;
                loc_deepest.assign(elem_begin, res.element_length);
                match_level = level + 1;
                position = index;
                loc_key.clear();
                immediate_parent_found = 1;
                if (extra_options == Match::GET_FOLLOWING_SIBLINGS) {
                    num_siblings = res.has_next ? index + 1 : index;
                }
                describe_scanned_element(jsn);
                return DirectMatch::Done;
            }

            // Negative array index (`[-1]`): locate the last element with
            // `scan_array`.
            const auto res = scan_array(rem, {}, max_depth);
            if (res.status != ArrayScanResult::Status::Success ||
                res.num_elements == 0 || res.element_length == 0) {
                return DirectMatch::Fallback;
            }

            const char* const elem_begin = cur + res.element_offset;
            const size_t last_idx = res.num_elements - 1;
            if (!is_final) {
                if (!matches_next_component_type((*pth)[level + 1],
                                                 *elem_begin)) {
                    return DirectMatch::Fallback;
                }
                cur = elem_begin;
                continue;
            }

            if (ensure_unique.at != nullptr || match_value.at != nullptr) {
                if (*elem_begin != '[') {
                    return DirectMatch::Fallback;
                }
                num_siblings = last_idx;
                return complete_direct_value(elem_begin,
                                             elem_begin + res.element_length,
                                             level + 1,
                                             std::nullopt,
                                             last_idx,
                                             jsn);
            }

            status = JSONSL_ERROR_SUCCESS;
            matchres = JSONSL_MATCH_COMPLETE;
            loc_deepest.assign(elem_begin, res.element_length);
            match_level = level + 1;
            immediate_parent_found = 1;
            num_siblings = last_idx;
            position = last_idx;
            loc_key.clear();
            describe_scanned_element(jsn);
            return DirectMatch::Done;
        }

        return DirectMatch::Fallback;
    }

    return DirectMatch::Fallback;
}

int
Match::exec_match_negix(const char *value, size_t nvalue, const Path *pth,
    jsonsl_t jsn)
{
    /* First component to scan in next iteration */
    size_t cur_start = 1;

    /* For levels, compensate this much for the match level */
    size_t level_offset = 0;

    const Path::CompInfo& orig = *pth;
    std::array<Path::Component, Limits::PATH_COMPONENTS_ALLOC> comp_s;

    /* Last length of the subdocument */
    size_t last_len = nvalue;
    /* Pointer to the beginning of the current subdocument */
    const char *last_start = value;
    std::ranges::copy(orig, comp_s.begin());

    // The options requested by the caller. They're reset by the clear()
    // of each iteration below, but must be applied when matching the
    // final path component.
    const auto options = extra_options;
    const Loc unique = ensure_unique;
    const Loc remove_value = match_value;
    const bool remove_all = remove_all_matches;
    std::string* const filtered = filtered_buf;

    while (cur_start < orig.size()) {
        size_t ii;
        int rv, is_last_neg = 0;

        for (ii = cur_start; ii < orig.size(); ii++) {
            /* Seek to the next negative index */
            if (orig[ii].is_neg) {
                /* Convert this to the first array index; then switch it
                 * around to extract parent information */
                is_last_neg = 1;
                break;
            }
        }

        // XXX: The next few lines could probably be more concise, but I find
        // it better to explain what's going on.

        // Set the components to use for the current match. These are the
        // components between the termination of the *last* match and the
        // next negative index (or the end!)
        Path::Component *tmpcomps = &comp_s[cur_start];
        size_t ntmpcomp = ii - cur_start;

        // We need the root element here as well, so add one more component
        // at the beginning
        tmpcomps--;
        ntmpcomp++;

        // Declare the component info itself, this is fed as the path
        // to exec_match
        Path::CompInfo tmp(tmpcomps, ntmpcomp);

        tmp[0].ptype = JSONSL_PATH_ROOT;

        /* Clear the match. There's no good way to preserve info here,
         * unfortunately. */
        clear();

        // Transpose array's last element as the match itself
        if (is_last_neg) {
            get_last = 1;
        } else {
            // This iteration matches the remaining path components (up to
            // and including the final one); restore the caller's options
            extra_options = options;
            ensure_unique = unique;
            match_value = remove_value;
            remove_all_matches = remove_all;
            filtered_buf = filtered;
        }

        rv = exec_match_simple(last_start, last_len, &tmp, jsn);
        match_level += level_offset;
        if (level_offset) {
            // 'nth iteration
            match_level--;
        }

        level_offset = match_level;

        if (rv != 0) { /* error */
            return rv;
        }
        if (status != JSONSL_ERROR_SUCCESS) {
            return 0;
        }
        if (matchres != JSONSL_MATCH_COMPLETE) {
            break;
        }

        if (ii + 1 < orig.size() && type != JSONSL_T_LIST &&
            type != JSONSL_T_OBJECT) {
            // There are more path components, but the element located
            // is a primitive so they can't exist (and the primitive can't
            // be matched as a document on its own in the next iteration)
            matchres = JSONSL_MATCH_TYPE_MISMATCH;
            break;
        }

        last_start = loc_deepest.at;
        last_len = loc_deepest.length;

        /* Chomp off the current component */
        cur_start = ii + 1;
    }

    if (status == JSONSL_ERROR_SUCCESS && matchres == JSONSL_MATCH_COMPLETE &&
        get_last && (unique.at || remove_value.at)) {
        // The path ends with a negative index, so the final iteration
        // matched the array and transposed the match to its last element
        // (the options can't be applied in that iteration as they would
        // apply to the array rather than the element). Check the
        // uniqueness (or remove the value) within the element by matching
        // it as the root of a document.
        if (type != JSONSL_T_LIST) {
            // This can only be done within an array (and jsonsl doesn't
            // support parsing a primitive as a document on its own)
            matchres = JSONSL_MATCH_TYPE_MISMATCH;
        } else {
            Path::Component root{};
            root.ptype = JSONSL_PATH_ROOT;
            Path::CompInfo root_path(&root, 1);
            Match element;
            element.ensure_unique = unique;
            element.match_value = remove_value;
            element.remove_all_matches = remove_all;
            element.filtered_buf = filtered;
            element.exec_match_simple(
                    loc_deepest.at, loc_deepest.length, &root_path, jsn);
            status = element.status;
            if (element.matchres != JSONSL_MATCH_COMPLETE) {
                matchres = element.matchres;
            }
            unique_item_found = element.unique_item_found;
            unique_item_position = element.unique_item_position;
            value_removed = element.value_removed;
        }
    }

    // This is currently only used by GET_COUNT, in which an element is
    // artificially added.
    immediate_parent_found = match_level >= pth->ncomponents-1;
    return 0;
}

/**
 * Retrieves a buffer for the designated _path_ in the JSON document. The
 * actual length of the remaining components may be determined by using
 * pointer arithmetic.
 *
 * @param value The value buffer to search
 * @param nvalue Length of the value buffer
 * @param nj The path component to search for
 * @param[out] a result structure for the path
 * @return 0 if found, otherwise an error code
 */
int
Match::exec_match(const char *value, size_t nvalue, const Path *pth, jsonsl_t jsn)
{
    if (try_direct_match(value, nvalue, pth, jsn) == DirectMatch::Done) {
        return 0;
    }
    reset_match_results();
    if (!pth->has_negix) {
        return exec_match_simple(value, nvalue, pth, jsn);
    }
    return exec_match_negix(value, nvalue, pth, jsn);
}

Match::Match() = default;

Match::~Match() = default;

void Match::clear() {
    *this = {};
}

jsonsl_t
Match::jsn_alloc()
{
    return jsonsl_new(Limits::PARSER_DEPTH);
}

void
Match::jsn_free(jsonsl_t jsn)
{
    jsonsl_destroy(jsn);
}

struct validate_ctx {
    int err = 0;
    int rootcount = 0;
    int flags = 0;
    /** The parent (PARENT_xxx) the value is validated in the context of */
    int type = 0;
    int maxdepth = 0;
};

static int
validate_err_callback(jsonsl_t jsn,
    jsonsl_error_t err, jsonsl_state_st *, jsonsl_char_t *)
{
    auto* ctx = static_cast<validate_ctx*>(jsn->data);
    ctx->err = err;
    // printf("ERROR: AT=%s\n", at);
    return 0;
}

static void
validate_callback(jsonsl_t jsn, jsonsl_action_t action,
    jsonsl_state_st *state, const jsonsl_char_t *)
{
    auto* ctx = static_cast<validate_ctx*>(jsn->data);

    if (ctx->maxdepth > -1 &&
            state->level - 1 == static_cast<unsigned>(ctx->maxdepth)) {
        ctx->err = Validator::ETOODEEP;
        jsonsl_stop(jsn);
        return;
    }

    if (state->level == 1) {
        // Root element
        ctx->rootcount++;
        if (ctx->type == Validator::PARENT_NONE &&
            action == JSONSL_ACTION_PUSH && !JSONSL_STATE_IS_CONTAINER(state)) {
            // A value without a parent must be a container. jsonsl accepts
            // a primitive (or a string) at the root, as it's valid JSON.
            ctx->err = JSONSL_ERROR_STRING_OUTSIDE_CONTAINER;
            jsonsl_stop(jsn);
        }

    } else if (state->level == 2 && action == JSONSL_ACTION_PUSH) {
        if (ctx->flags & Validator::VALUE_PRIMITIVE) {
            if (JSONSL_STATE_IS_CONTAINER(state)) {
                ctx->err = Validator::ENOTPRIMITIVE;
                jsonsl_stop(jsn);
            }
        }

        if (ctx->flags & Validator::VALUE_SINGLE) {
            auto* parent = jsonsl_last_state(jsn, state);
            Expects(parent && "Parent should not be null");
            int has_multielem = 0;
            if (parent->type == JSONSL_T_LIST && parent->nelem > 1) {
                has_multielem = 1;
            } else if (parent->type == JSONSL_T_OBJECT && parent->nelem > 2) {
                has_multielem = 1;
            }

            if (has_multielem) {
                ctx->err = Validator::EMULTIELEM;
                jsonsl_stop(jsn);
            }
        }
    }
}

static const Loc validate_ARRAY_PRE("[", 1);
static const Loc validate_ARRAY_POST("]", 1);
static const Loc validate_DICT_PRE("{\"k\":", 5);
static const Loc validate_DICT_POST("}", 1);
static const Loc validate_NOOP(nullptr, 0);

int
Validator::validate(const char *s, size_t n, jsonsl_t jsn, int maxdepth, int mode)
{
    int need_free_jsn = 0;
    int type = mode & PARENT_MASK;
    int flags = mode & VALUE_MASK;
    const Loc *l_pre, *l_post;

    validate_ctx ctx;
    if (jsn == nullptr) {
        jsn = jsonsl_new(Limits::PARSER_DEPTH);
        need_free_jsn = 1;
    }

    jsn->action_callback_POP = nullptr;
    jsn->action_callback_PUSH = nullptr;

    jsn->action_callback = validate_callback;
    jsn->error_callback = validate_err_callback;

    // Set the maximum level. This name is a bit misleading as it's
    // actually the level number (inclusive) beyond which we won't get
    // called. Cutting down on the number of callbacks can significantly
    // benefit CPU, especially for larger JSON documents with many tokens.
    if (maxdepth != -1) {
        if (type != PARENT_NONE) {
            // Don't count the wrapper in the depth
            maxdepth++;
        }
        // Set the callback to be 1 more (i.e. max_level+2) so we can
        // get notified about depth violations
        jsn->max_callback_level = maxdepth + 2;
    } else if (flags) {
        // Set the callback to include the "wrapper" container and our
        // actual value
        jsn->max_callback_level = 3;
    } else {
        // only care about the actual value.
        jsn->max_callback_level = 2;
    }

    ctx.maxdepth = maxdepth;
    ctx.flags = flags;
    ctx.type = type;

    jsn->call_OBJECT = 1;
    jsn->call_LIST = 1;
    jsn->call_STRING = 1;
    jsn->call_SPECIAL = 1;
    jsn->call_HKEY = 0;
    jsn->call_UESCAPE = 0;
    jsn->data = &ctx;

    if (type == PARENT_NONE) {
        if (flags != 0) {
            // The VALUE_xxx flags constrain the value inside the parent
            // wrapper. Without one they'd be applied to the members of the
            // value itself.
            ctx.err = JSONSL_ERROR_GENERIC;
            goto GT_ERR;
        }
        l_pre = l_post = &validate_NOOP;
    } else if (type == PARENT_ARRAY) {
        l_pre = &validate_ARRAY_PRE;
        l_post = &validate_ARRAY_POST;
    } else if (type == PARENT_DICT) {
        l_pre = &validate_DICT_PRE;
        l_post = &validate_DICT_POST;
    } else {
        ctx.err = JSONSL_ERROR_GENERIC;
        goto GT_ERR;
    }

    jsonsl_feed(jsn, l_pre->at, l_pre->length);
    jsonsl_feed(jsn, s, n);

    // jsonsl accepts commas between root values (and so a trailing comma
    // after the root), which the closing bracket in the other modes catches.
    // The root must have ended (level 0), as tok_last is also a comma when
    // the input is truncated after a comma inside the root ("[1,"), which
    // is reported as EPARTIAL.
    if (ctx.err == JSONSL_ERROR_SUCCESS && type == PARENT_NONE &&
        jsn->level == 0 && jsn->tok_last == ',') {
        ctx.err = JSONSL_ERROR_TRAILING_COMMA;
    }

    if (ctx.err == JSONSL_ERROR_SUCCESS) {
        jsonsl_feed(jsn, l_post->at, l_post->length);
    }

    if (ctx.err == JSONSL_ERROR_SUCCESS) {
        if (ctx.rootcount < 2) {
            ctx.err = Validator::EPARTIAL;
        } else if (ctx.rootcount > 2) {
            ctx.err = Validator::EMULTIELEM;
        }
    }

    GT_ERR:
    if (need_free_jsn) {
        jsonsl_destroy(jsn);
    } else {
        jsonsl_reset(jsn);
    }
    return ctx.err;
}

const char *
Validator::errstr(int rv)
{
    if (rv <= JSONSL_ERROR_GENERIC) {
        return jsonsl_strerror(static_cast<jsonsl_error_t>(rv));
    }
    switch (rv) {
    case EMULTIELEM:
        return "Found multiple elements (single expected)";
    case EPARTIAL:
        return "Found incomplete JSON";
    case ENOTPRIMITIVE:
        return "Single primitive expected";
    default:
        return "UNKNOWN";
    }
}
