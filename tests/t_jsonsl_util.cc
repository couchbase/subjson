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
#include <string>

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

} // namespace
