/*
 *     Copyright 2026-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

/**
 * Tests of the jsonsl utility APIs (JPR matching and string unescaping)
 * which aren't covered through the subjson APIs.
 */

#define INCLUDE_JSONSL_SRC
#include "subdoc/jsonsl_header.h"
#include <gtest/gtest.h>
#include <array>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace {

class JsonslUtilTest : public ::testing::Test {
protected:
    void SetUp() override {
        jsn = jsonsl_new(24);
    }

    void TearDown() override {
        jsonsl_destroy(jsn);
    }

    jsonsl_t jsn = nullptr;
};

TEST_F(JsonslUtilTest, JprMatchStateWithMultipleJprs) {
    jsonsl_error_t jprErr = JSONSL_ERROR_SUCCESS;
    jsonsl_jpr_t jpr = jsonsl_jpr_new("/foo/0/bar", &jprErr);
    ASSERT_NE(nullptr, jpr);
    EXPECT_EQ(JSONSL_ERROR_SUCCESS, jprErr);
    jsonsl_jpr_t jpr2 = jsonsl_jpr_new("/other/only1", &jprErr);
    ASSERT_NE(nullptr, jpr2);
    std::array<jsonsl_jpr_t, 2> jprs = {jpr2, jpr};

    jsonsl_jpr_match_t matchResult = JSONSL_MATCH_NOMATCH;
    jsonsl_reset(jsn);
    jsonsl_jpr_match_state_init(jsn, jprs.data(), jprs.size());
    const std::string jprDoc = R"({"foo":[{"bar":123}]})";
    // Feed up to "123" so stack[1]=OBJECT, stack[2]=LIST, stack[3]=OBJECT,
    // stack[4]=SPECIAL
    jsonsl_feed(jsn, jprDoc.data(), 16);
    // Level 1 (root object): both jprs[0] and jprs[1] are possible matches,
    // populating both slots of level 1's jmptable
    EXPECT_EQ(nullptr,
              jsonsl_jpr_match_state(
                      jsn, &jsn->stack[1], nullptr, 0, &matchResult));
    EXPECT_EQ(JSONSL_MATCH_POSSIBLE, matchResult);

    // Put a stale entry in level 2's jmptable[1], then test a key at level 2
    // ("other") that only matches jprs[0]. Level 2's second slot
    // (jmptable[1]) must be zeroed by memset so a subsequent level 4 check
    // for "bar" (which belongs to jprs[1]) is not falsely considered active
    // under "other".
    jsn->jpr_root[(jsn->jpr_count * 2) + 1] = 2;
    EXPECT_EQ(nullptr,
              jsonsl_jpr_match_state(
                      jsn, &jsn->stack[2], "other", 5, &matchResult));
    EXPECT_EQ(JSONSL_MATCH_POSSIBLE, matchResult);
    EXPECT_EQ(0U, jsn->jpr_root[(jsn->jpr_count * 2) + 1]);

    // Level 2 ("foo" -> array): possible match for jprs[1]
    EXPECT_EQ(nullptr,
              jsonsl_jpr_match_state(
                      jsn, &jsn->stack[2], "foo", 3, &matchResult));
    EXPECT_EQ(JSONSL_MATCH_POSSIBLE, matchResult);
    // Level 3 (element 0 -> object): possible match
    EXPECT_EQ(nullptr,
              jsonsl_jpr_match_state(
                      jsn, &jsn->stack[3], nullptr, 0, &matchResult));
    EXPECT_EQ(JSONSL_MATCH_POSSIBLE, matchResult);
    // Level 4 ("bar" -> 123): complete match returns jpr
    EXPECT_EQ(jpr,
              jsonsl_jpr_match_state(
                      jsn, &jsn->stack[4], "bar", 3, &matchResult));
    EXPECT_EQ(JSONSL_MATCH_COMPLETE, matchResult);
    jsonsl_jpr_match_state_cleanup(jsn);
    jsonsl_jpr_destroy(jpr2);
    jsonsl_jpr_destroy(jpr);
}

TEST_F(JsonslUtilTest, JprMatchStateLevelZero) {
    jsonsl_error_t jprErr = JSONSL_ERROR_SUCCESS;
    jsonsl_jpr_t jpr = jsonsl_jpr_new("/foo", &jprErr);
    ASSERT_NE(nullptr, jpr);
    std::array<jsonsl_jpr_t, 1> jprs = {jpr};

    jsonsl_reset(jsn);
    jsonsl_jpr_match_state_init(jsn, jprs.data(), jprs.size());
    // stack[0] has no parent (the root is level 1), so it can't match and
    // must not look at the jmptable of the (non-existent) level -1
    jsonsl_jpr_match_t matchResult = JSONSL_MATCH_POSSIBLE;
    EXPECT_EQ(nullptr,
              jsonsl_jpr_match_state(
                      jsn, &jsn->stack[0], "foo", 3, &matchResult));
    EXPECT_EQ(JSONSL_MATCH_NOMATCH, matchResult);
    jsonsl_jpr_match_state_cleanup(jsn);
    jsonsl_jpr_destroy(jpr);
}

/**
 * Error callback recording the error and its position, and stopping the
 * parser.
 */
int recordError(jsonsl_t jsn,
                jsonsl_error_t err,
                jsonsl_state_st*,
                jsonsl_char_t*) {
    auto* result = static_cast<std::pair<jsonsl_error_t, size_t>*>(jsn->data);
    *result = {err, jsn->pos};
    return 0;
}

TEST_F(JsonslUtilTest, LiteralFollowedByNul) {
    // A NUL byte after true/false/null used to match the terminating NUL of
    // the literal being verified, and the next byte was then compared
    // against memory beyond its end. It must be rejected right away.
    using namespace std::string_literals;
    for (const auto& literal : {"true"s, "false"s, "null"s}) {
        const std::string doc = "[" + literal + "\0\0\0\0]"s;
        std::pair<jsonsl_error_t, size_t> result{JSONSL_ERROR_SUCCESS, 0};
        jsonsl_reset(jsn);
        jsn->data = &result;
        jsn->error_callback = recordError;
        jsonsl_feed(jsn, doc.data(), doc.size());
        EXPECT_EQ(JSONSL_ERROR_SPECIAL_EXPECTED, result.first) << literal;
        EXPECT_EQ(literal.size() + 1, result.second) << literal;
    }
}

TEST_F(JsonslUtilTest, UescapeHexDigitsAcrossFeeds) {
    // The hex digits of a \u escape are checked when the document is fed
    // to the parser in pieces, split anywhere within the escape
    for (const std::string doc : {R"(["a\u004G"])", R"(["a\u0041"])"}) {
        const bool valid = doc.find('G') == std::string::npos;
        for (size_t split = 1; split < doc.size(); ++split) {
            std::pair<jsonsl_error_t, size_t> result{JSONSL_ERROR_SUCCESS, 0};
            jsonsl_reset(jsn);
            jsn->data = &result;
            jsn->error_callback = recordError;
            jsonsl_feed(jsn, doc.data(), split);
            if (result.first == JSONSL_ERROR_SUCCESS) {
                jsonsl_feed(jsn, doc.data() + split, doc.size() - split);
            }
            if (valid) {
                EXPECT_EQ(JSONSL_ERROR_SUCCESS, result.first)
                        << doc << " split " << split;
            } else {
                EXPECT_EQ(JSONSL_ERROR_UESCAPE_TOOSHORT, result.first)
                        << doc << " split " << split;
                EXPECT_EQ(doc.find('G'), result.second)
                        << doc << " split " << split;
            }
        }
    }
}

TEST_F(JsonslUtilTest, ReturnUescapeResumes) {
    // With return_UESCAPE, jsonsl_feed() returns after the callback for the
    // 'u' of each \u escape, with pos following the 'u', and parsing
    // continues when the rest of the input is fed from pos. Feed the
    // documents whole and split anywhere (also within the escapes).
    struct Uescapes {
        std::vector<size_t> positions;
        std::pair<jsonsl_error_t, size_t> error{JSONSL_ERROR_SUCCESS, 0};
    };
    const std::string invalid = R"(["a\u00e9", "\uZZZZ"])";
    for (const auto& doc :
         {std::string(R"(["a\u00e9", {"\u0041":"\uABCDx"}])"), invalid}) {
        // The positions of the 'u' of the escapes
        std::vector<size_t> expected;
        for (size_t pos = doc.find("\\u"); pos != std::string::npos;
             pos = doc.find("\\u", pos + 1)) {
            expected.push_back(pos + 1);
        }
        for (size_t split = 1; split <= doc.size(); ++split) {
            Uescapes uescapes;
            jsonsl_reset(jsn);
            jsn->data = &uescapes;
            jsn->error_callback = [](jsonsl_t jsn,
                                     jsonsl_error_t err,
                                     jsonsl_state_st*,
                                     jsonsl_char_t*) {
                static_cast<Uescapes*>(jsn->data)->error = {err, jsn->pos};
                return 0;
            };
            jsn->action_callback_UESCAPE = [](jsonsl_t jsn,
                                              jsonsl_action_t,
                                              jsonsl_state_st*,
                                              const jsonsl_char_t* at) {
                EXPECT_EQ('u', *at);
                static_cast<Uescapes*>(jsn->data)->positions.push_back(
                        jsn->pos);
            };
            jsn->call_UESCAPE = 1;
            jsn->return_UESCAPE = 1;
            jsn->max_callback_level = 64;
            // Feed the first piece and then the rest, each until all of it
            // has been parsed (resuming from pos)
            for (const auto end : {split, doc.size()}) {
                while (jsn->pos < end &&
                       uescapes.error.first == JSONSL_ERROR_SUCCESS) {
                    const size_t pos = jsn->pos;
                    jsonsl_feed(jsn, doc.data() + pos, end - pos);
                    if (uescapes.error.first == JSONSL_ERROR_SUCCESS) {
                        ASSERT_GT(jsn->pos, pos) << doc << " split " << split;
                    }
                }
            }
            if (doc == invalid) {
                EXPECT_EQ(JSONSL_ERROR_UESCAPE_TOOSHORT, uescapes.error.first)
                        << "split " << split;
                EXPECT_EQ(doc.find('Z'), uescapes.error.second)
                        << "split " << split;
            } else {
                EXPECT_EQ(JSONSL_ERROR_SUCCESS, uescapes.error.first)
                        << doc << " split " << split;
                EXPECT_EQ(doc.size(), jsn->pos) << doc << " split " << split;
                EXPECT_EQ(expected, uescapes.positions)
                        << doc << " split " << split;
            }
        }
    }
}

TEST(JsonslUnescapeTest, InvalidCodepoints) {
    std::array<char, 64> outBuf{};
    jsonsl_error_t err = JSONSL_ERROR_SUCCESS;
    const char* errAt = nullptr;

    // Embedded NUL (\u0000), lone high surrogate, lone low surrogate, bad
    // second surrogate, and high surrogate interrupted by literal text or a
    // non-\u escape -> INVALID_CODEPOINT
    for (const std::string badCp : {"\\u0000",
                                    "\\uD800",
                                    "\\uDC00",
                                    "\\uD800\\u0041",
                                    "\\uD800junk\\uDC00",
                                    R"(\uD800\n\uDC00)"}) {
        err = JSONSL_ERROR_SUCCESS;
        jsonsl_util_unescape_ex(badCp.data(),
                                outBuf.data(),
                                badCp.size(),
                                nullptr,
                                nullptr,
                                &err,
                                &errAt);
        EXPECT_EQ(JSONSL_ERROR_INVALID_CODEPOINT, err) << badCp;
    }

    // The same with a table which only unescapes \u escapes (as recommended
    // in jsonsl.h), so the other escapes are left as they are
    std::array<int, 128> uOnly{};
    uOnly['u'] = 1;
    for (const std::string badCp : {R"(\uD800\n\uDC00)",
                                    R"(\uD800\t\uDC00)",
                                    R"(\uD800\/\uDC00)",
                                    R"(\uD800\"\uDC00)",
                                    R"(\uD800\\\uDC00)",
                                    R"(\uD800junk\uDC00)",
                                    R"(\uD800)"}) {
        err = JSONSL_ERROR_SUCCESS;
        jsonsl_util_unescape_ex(badCp.data(),
                                outBuf.data(),
                                badCp.size(),
                                uOnly.data(),
                                nullptr,
                                &err,
                                &errAt);
        EXPECT_EQ(JSONSL_ERROR_INVALID_CODEPOINT, err) << badCp;
    }

    // A valid surrogate pair, and the other escapes left as they are
    const std::string valid = R"(\uD834\uDD1E\n)";
    err = JSONSL_ERROR_SUCCESS;
    const auto len = jsonsl_util_unescape_ex(valid.data(),
                                             outBuf.data(),
                                             valid.size(),
                                             uOnly.data(),
                                             nullptr,
                                             &err,
                                             &errAt);
    EXPECT_EQ(JSONSL_ERROR_SUCCESS, err);
    EXPECT_EQ("\xf0\x9d\x84\x9e\\n", std::string(outBuf.data(), len));
}

TEST(JsonslUnescapeTest, ErrorPosition) {
    struct TestCase {
        std::string input;
        jsonsl_error_t error;
        std::ptrdiff_t offset;
    };
    // The reported position must be within the input: at the hex digits of
    // a bad \u escape (or at the 'u' if the input ends right after it), or
    // at the start of an unpaired high surrogate when the input ends
    // without its low surrogate
    const std::array<TestCase, 9> testCases = {{
            {"\\u12G4", JSONSL_ERROR_PERCENT_BADHEX, 2},
            {"x\\u12G4", JSONSL_ERROR_PERCENT_BADHEX, 3},
            {"\\uD800\\u0041", JSONSL_ERROR_INVALID_CODEPOINT, 8},
            {"\\uD800junk", JSONSL_ERROR_INVALID_CODEPOINT, 6},
            {"\\uD800", JSONSL_ERROR_INVALID_CODEPOINT, 0},
            {"ab\\uD800", JSONSL_ERROR_INVALID_CODEPOINT, 2},
            {"\\u", JSONSL_ERROR_UESCAPE_TOOSHORT, 1},
            {"x\\u", JSONSL_ERROR_UESCAPE_TOOSHORT, 2},
            {"\\u12", JSONSL_ERROR_UESCAPE_TOOSHORT, 2},
    }};

    std::array<char, 64> outBuf{};
    for (const auto& testCase : testCases) {
        jsonsl_error_t err = JSONSL_ERROR_SUCCESS;
        const char* errAt = nullptr;
        jsonsl_util_unescape_ex(testCase.input.data(),
                                outBuf.data(),
                                testCase.input.size(),
                                nullptr,
                                nullptr,
                                &err,
                                &errAt);
        EXPECT_EQ(testCase.error, err) << testCase.input;
        ASSERT_NE(nullptr, errAt) << testCase.input;
        EXPECT_EQ(testCase.offset, errAt - testCase.input.data())
                << testCase.input;
    }
}

} // namespace
