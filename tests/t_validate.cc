/*
Copyright 2015-Present Couchbase, Inc.

Use of this software is governed by the Business Source License included in
the file licenses/BSL-Couchbase.txt.  As of the Change Date specified in that
file, in accordance with the Business Source License, use of this software will
be governed by the Apache License, Version 2.0, included in the file
licenses/APL2.txt.
*/

#include "subdoc-tests-common.h"
#include "subdoc/validate.h"
#include <array>

using Subdoc::Validator;

class ValidateTest : public testing::Test {};

TEST_F(ValidateTest, testPlain) {
    // We're not testing jsonsl itself, but how we return/report validation
    // errors.
    std::string txt(R"(["Hello"])");
    int rv = Validator::validate(txt, nullptr);
    ASSERT_EQ(0, rv) << "Simple validation works OK";

    txt = "[";
    rv = Validator::validate(txt, nullptr);
    ASSERT_EQ(Validator::EPARTIAL, rv);
}

TEST_F(ValidateTest, testContext) {
    // Tests stuff in various contexts
    std::string txt("null");
    int rv = Validator::validate(txt, nullptr);
    ASSERT_NE(0, rv) << "Basic mode does not accept primitives (should fail)";

    rv = Validator::validate(txt, nullptr, -1, Validator::PARENT_ARRAY);
    ASSERT_EQ(0, rv) << "primitive in context of array (ok)";

    rv = Validator::validate(txt, nullptr, -1, Validator::PARENT_DICT);
    ASSERT_EQ(0, rv) << "primitive in context of dictionary (ok)";

    txt = "null, null";
    rv = Validator::validate(txt, nullptr, -1, Validator::PARENT_ARRAY);
    ASSERT_EQ(0, rv) << "multiple primitives in array (ok)";

    rv = Validator::validate(txt, nullptr, -1, Validator::PARENT_DICT);
    ASSERT_NE(0, rv) << "multiple primitives in dict (fail)";

    rv = Validator::validate(txt,
                             nullptr,
                             -1,
                             Validator::PARENT_ARRAY | Validator::VALUE_SINGLE);
    ASSERT_NE(0, rv) << "multiple primitives in array with VALUE_SINGLE (fail)";

    txt = "[1,2,3]";
    rv = Validator::validate(txt, nullptr, -1, Validator::PARENT_ARRAY);
    ASSERT_EQ(0, rv) << "container in context of list (ok)";

    rv = Validator::validate(txt, nullptr, -1, Validator::PARENT_DICT);
    ASSERT_EQ(0, rv) << "container in context of dict (ok)";

    txt = "[[[]]]";
    rv = Validator::validate(txt, nullptr, -1, Validator::PARENT_DICT);
    ASSERT_EQ(0, rv);

    rv = Validator::validate(
            txt,
            nullptr,
            -1,
            Validator::PARENT_DICT | Validator::VALUE_PRIMITIVE);
    ASSERT_NE(0, rv) << "container with VALUE_PRIMITIVE (fail)";
}

TEST_F(ValidateTest, testDepth) {
    // Tests depth constraints
    std::string txt("[[[]]]");
    int rv;

    rv = Validator::validate(txt, nullptr, 3);
    ASSERT_EQ(0, rv);

    rv = Validator::validate(txt, nullptr, 2);
    ASSERT_EQ(Validator::ETOODEEP, rv);

    rv = Validator::validate(txt, nullptr, 3, Validator::PARENT_DICT);
    ASSERT_EQ(0, rv);

    rv = Validator::validate(txt, nullptr, 2, Validator::PARENT_DICT);
    ASSERT_EQ(Validator::ETOODEEP, rv);
}

TEST_F(ValidateTest, testErrorsAndErrstr) {
    // Multiple elements in PARENT_DICT | VALUE_SINGLE mode
    EXPECT_EQ(Validator::EMULTIELEM,
              Validator::validate(
                      R"(1,"k":2)",
                      nullptr,
                      -1,
                      Validator::PARENT_DICT | Validator::VALUE_SINGLE));

    // Non-primitive in PARENT_ARRAY | VALUE_PRIMITIVE mode
    EXPECT_EQ(Validator::ENOTPRIMITIVE,
              Validator::validate(
                      "[1]",
                      nullptr,
                      -1,
                      Validator::PARENT_ARRAY | Validator::VALUE_PRIMITIVE));

    // Invalid parent mode bits
    EXPECT_EQ(JSONSL_ERROR_GENERIC,
              Validator::validate("1", nullptr, -1, 0x04));

    // Reusing an explicit jsonsl_t parser instance
    auto* parser = Subdoc::Match::jsn_alloc();
    EXPECT_EQ(JSONSL_ERROR_SUCCESS, Validator::validate(R"({"a":1})", parser));
    Subdoc::Match::jsn_free(parser);

    // Error string descriptions for jsonsl and Validator-specific error codes
    EXPECT_NE(nullptr, Validator::errstr(JSONSL_ERROR_SUCCESS));
    EXPECT_NE(nullptr, Validator::errstr(JSONSL_ERROR_GENERIC));
    EXPECT_STREQ("Found multiple elements (single expected)",
                 Validator::errstr(Validator::EMULTIELEM));
    EXPECT_STREQ("Found incomplete JSON",
                 Validator::errstr(Validator::EPARTIAL));
    EXPECT_STREQ("Single primitive expected",
                 Validator::errstr(Validator::ENOTPRIMITIVE));
    EXPECT_STREQ("UNKNOWN", Validator::errstr(999));
}

TEST_F(ValidateTest, testControlCharactersInStrings) {
    // All control characters (0x00-0x1f) must be escaped in strings. Use
    // both a short string and one long enough for the SIMD string scan,
    // with the control character in its first 16-byte block.
    for (int ch = 0; ch < 0x20; ++ch) {
        for (const size_t padding : {size_t{0}, size_t{40}}) {
            std::string txt = R"(["a)";
            txt.push_back(static_cast<char>(ch));
            txt.append(padding, 'b');
            txt.append(R"("])");
            EXPECT_EQ(JSONSL_ERROR_WEIRD_WHITESPACE,
                      Validator::validate(txt, nullptr))
                    << "character 0x" << std::hex << ch << " padding "
                    << std::dec << padding;
        }
    }
    // The first characters which don't need to be escaped
    EXPECT_EQ(0, Validator::validate(R"(["a b"])", nullptr));
    EXPECT_EQ(0, Validator::validate("[\"a\x7f\"]", nullptr));
}

TEST_F(ValidateTest, testUescapeHexDigits) {
    // A \u escape must be followed by four hex digits, in values and keys.
    // Use both a short string and one long enough for the SIMD string scan
    // following the escape.
    for (const std::string escape :
         {"\\uZZZZ", "\\u12", "\\u", "\\u00G1", "\\u123", "\\u 123"}) {
        for (const size_t padding : {size_t{0}, size_t{40}}) {
            const std::string str = "a" + escape + std::string(padding, 'x');
            for (const auto& txt : {R"([")" + str + R"("])",
                                    R"({")" + str + R"(":1})",
                                    R"({"k":")" + str + R"("})"}) {
                EXPECT_EQ(JSONSL_ERROR_UESCAPE_TOOSHORT,
                          Validator::validate(txt, nullptr))
                        << txt;
            }
        }
    }
    for (const std::string txt : {R"(["\u0041\u00e9\uABCD\uabcd"])",
                                  R"(["\ud83d\ude00", "\u12345"])",
                                  R"({"\u0041":"\u0042"})",
                                  R"(["\\u", "\\uZZZZ"])"}) {
        EXPECT_EQ(0, Validator::validate(txt, nullptr)) << txt;
    }
}

TEST_F(ValidateTest, testNumberGrammar) {
    for (const std::string_view number : {"0",
                                          "-0",
                                          "1",
                                          "-1",
                                          "10",
                                          "-10",
                                          "0.5",
                                          "-0.5",
                                          "1.25",
                                          "1e5",
                                          "1E5",
                                          "1e+5",
                                          "1e-5",
                                          "0e5",
                                          "-0e5",
                                          "-0.5e-5",
                                          "1.5E+10"}) {
        const std::string txt = "[" + std::string(number) + "]";
        EXPECT_EQ(0, Validator::validate(txt, nullptr)) << number;
    }

    for (const std::string_view number : {"01",
                                          "00",
                                          "-01",
                                          "-00",
                                          "-01.5",
                                          "1.e5",
                                          "0.e1",
                                          "1.E5",
                                          "-1.e5",
                                          "1e.5",
                                          "1e5.3",
                                          "1e+5.3",
                                          "1.",
                                          "-",
                                          "1e",
                                          "1e+",
                                          "1.5.5",
                                          "1e5e5"}) {
        const std::string txt = "[" + std::string(number) + "]";
        EXPECT_EQ(JSONSL_ERROR_INVALID_NUMBER,
                  Validator::validate(txt, nullptr))
                << number;
    }
}

TEST_F(ValidateTest, testMissingCommaAfterPrimitive) {
    // A value directly following a primitive (without a comma) must be
    // rejected, whether the value is a primitive or a container
    for (const std::string_view txt : {"[1 2]",
                                       "[true false]",
                                       R"(["a" 1])",
                                       "[9[]]",
                                       "[5 {}]",
                                       "[true{}]",
                                       "[null []]",
                                       "[[false {}]]",
                                       R"({"a":1 []})",
                                       R"({"a":1 "b":2})"}) {
        EXPECT_NE(0, Validator::validate(txt.data(), txt.size(), nullptr))
                << txt;
    }
    for (const std::string_view txt :
         {"[1, 2]", "[9,[]]", "[5 , {}]", "[true,{}]", R"({"a":1 ,"b":[]})"}) {
        EXPECT_EQ(0, Validator::validate(txt.data(), txt.size(), nullptr))
                << txt;
    }
    EXPECT_EQ(0,
              Validator::validate(
                      "1, [2], 3", nullptr, -1, Validator::PARENT_ARRAY));
    EXPECT_NE(0,
              Validator::validate(
                      "1 [2], 3", nullptr, -1, Validator::PARENT_ARRAY));
}

TEST_F(ValidateTest, testMissingCommaBeforeString) {
    // A string directly following another value (without a comma) must be
    // rejected
    for (const std::string_view txt : {R"(["a" "b"])",
                                       R"([1 "b"])",
                                       R"([true "b"])",
                                       R"([null "b"])",
                                       R"([[] "b"])",
                                       R"([{} "b"])",
                                       R"([{"a":1} "b"])",
                                       R"([["a" "b"]])"}) {
        EXPECT_EQ(JSONSL_ERROR_CANT_INSERT,
                  Validator::validate(txt.data(), txt.size(), nullptr))
                << txt;
    }
    EXPECT_EQ(0, Validator::validate(R"(["a", "b", [], "c"])", nullptr));
    EXPECT_EQ(0,
              Validator::validate(
                      R"("a", "b")", nullptr, -1, Validator::PARENT_ARRAY));
    EXPECT_EQ(JSONSL_ERROR_CANT_INSERT,
              Validator::validate(
                      R"("a" "b")", nullptr, -1, Validator::PARENT_ARRAY));
}

TEST_F(ValidateTest, testRootMustBeSingleContainer) {
    // Without a parent the value must be a single container, whether or not
    // it's followed by whitespace
    for (const std::string_view txt : {"null",
                                       "null ",
                                       "1",
                                       "1 ",
                                       "-1.5\n",
                                       "true\t",
                                       R"("x")",
                                       R"("x" )"}) {
        EXPECT_EQ(JSONSL_ERROR_STRING_OUTSIDE_CONTAINER,
                  Validator::validate(txt.data(), txt.size(), nullptr))
                << txt;
    }
    for (const std::string_view txt : {"[1],", "{},", "[1] , ", "[],\n"}) {
        EXPECT_EQ(JSONSL_ERROR_TRAILING_COMMA,
                  Validator::validate(txt.data(), txt.size(), nullptr))
                << txt;
    }
    // Input truncated after a comma inside the root isn't a trailing comma
    for (const std::string_view txt : {"[1,", R"({"a":1,)", "[[1],", "[1, "}) {
        EXPECT_EQ(Validator::EPARTIAL,
                  Validator::validate(txt.data(), txt.size(), nullptr))
                << txt;
    }
    EXPECT_EQ(Validator::EMULTIELEM, Validator::validate("[1],[2]", nullptr));
    EXPECT_EQ(0, Validator::validate(" [1] ", nullptr));
    EXPECT_EQ(0, Validator::validate("{}\n", nullptr));

    // The primitives are valid in the context of a parent
    EXPECT_EQ(
            0,
            Validator::validate("null ", nullptr, -1, Validator::PARENT_ARRAY));
    EXPECT_EQ(0,
              Validator::validate("1 ", nullptr, -1, Validator::PARENT_DICT));
}

TEST_F(ValidateTest, testValueFlagsRequireParent) {
    // The VALUE_xxx flags constrain the value within its parent, so they
    // can't be used without one
    const std::array<int, 3> flags{
            Validator::VALUE_SINGLE,
            Validator::VALUE_PRIMITIVE,
            Validator::VALUE_SINGLE | Validator::VALUE_PRIMITIVE};
    for (const auto flag : flags) {
        for (const std::string_view txt : {"[1]", "[1,2]", "[[1]]", "1 "}) {
            EXPECT_EQ(JSONSL_ERROR_GENERIC,
                      Validator::validate(txt.data(),
                                          txt.size(),
                                          nullptr,
                                          -1,
                                          Validator::PARENT_NONE | flag))
                    << txt << " flags " << flag;
        }
    }
}

TEST_F(ValidateTest, testPrimitiveWithDeepContainerPrecedence) {
    // When maxdepth >= 1, VALUE_PRIMITIVE rejects a container at its opening
    // bracket (level 2) with ENOTPRIMITIVE before descending into its nested
    // levels. When maxdepth == 0, level 2 already exceeds maxdepth, so
    // ETOODEEP takes precedence.
    const std::string deepContainer(40, '[');
    const std::string closedDeepContainer =
            deepContainer + "1" + std::string(40, ']');
    const int mode = Validator::PARENT_ARRAY | Validator::VALUE_PRIMITIVE |
                     Validator::VALUE_SINGLE;

    EXPECT_EQ(Validator::ENOTPRIMITIVE,
              Validator::validate(closedDeepContainer, nullptr, 2, mode));
    EXPECT_EQ(Validator::ENOTPRIMITIVE,
              Validator::validate(closedDeepContainer, nullptr, 1, mode));
    EXPECT_EQ(Validator::ETOODEEP,
              Validator::validate(closedDeepContainer, nullptr, 0, mode));
}
