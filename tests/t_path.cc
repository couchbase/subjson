/*
 *     Copyright 2015-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */
#include "subdoc-tests-common.h"
#include <limits>
#include <string>
#include <string_view>
#include <utility>

using namespace Subdoc;

class PathTests : public testing::Test {};

/** True if Path::parse() accepts an argument of type T */
template <typename T>
concept CanParse =
        requires(Path& path, T&& arg) { path.parse(std::forward<T>(arg)); };

/** True if Operation::op_exec() accepts an argument of type T */
template <typename T>
concept CanExec =
        requires(Operation& op, T&& arg) { op.op_exec(std::forward<T>(arg)); };

// The parsed path references the caller's buffer, so temporary strings
// must be rejected while strings which outlive the call are accepted
static_assert(!CanParse<std::string>);
static_assert(CanParse<std::string&>);
static_assert(CanParse<const std::string&>);
static_assert(CanParse<std::string_view>);
static_assert(CanParse<const char*>);
static_assert(!CanExec<std::string>);
static_assert(CanExec<std::string&>);
static_assert(CanExec<const std::string&>);
static_assert(CanExec<std::string_view>);
static_assert(CanExec<const char*>);

/** Get the component as written in the path (JSON-escaped) */
static std::string getComponentString(const Path& nj, int ix) {
    const auto& comp = nj.get_component(ix);
    return {comp.escaped, comp.nescaped};
}

/** Get the (unescaped) component compared with the keys in the document */
static std::string getComponentKey(const Path& nj, int ix) {
    const auto& comp = nj.get_component(ix);
    return {comp.pstr, comp.len};
}

static unsigned long getComponentNumber(const Path& nj, int ix) {
    return nj.get_component(ix).idx;
}

TEST_F(PathTests, testBasic) {
    Path ss;

    std::string pth1("foo.bar.baz");
    ASSERT_EQ(0, ss.parse(pth1));
    ASSERT_EQ(4UL, ss.size());

    ASSERT_EQ(JSONSL_PATH_ROOT, ss[0].ptype);
    ASSERT_EQ(JSONSL_PATH_STRING, ss[1].ptype);
    ASSERT_EQ(JSONSL_PATH_STRING, ss[2].ptype);
    ASSERT_EQ(JSONSL_PATH_STRING, ss[3].ptype);

    ASSERT_EQ("foo", getComponentString(ss, 1));
    ASSERT_EQ("bar", getComponentString(ss, 2));
    ASSERT_EQ("baz", getComponentString(ss, 3));

    ss.clear();
    pth1 = "....";
    ASSERT_NE(0, ss.parse(pth1));
}

TEST_F(PathTests, testNumericIndices) {
    Path ss;
    std::string pth = "array[1].item[9]";

    ASSERT_EQ(0, ss.parse(pth));
    ASSERT_EQ(5UL, ss.size());

    ASSERT_EQ(JSONSL_PATH_STRING, ss[1].ptype);
    ASSERT_EQ("array", getComponentString(ss, 1));

    ASSERT_EQ(JSONSL_PATH_NUMERIC, ss[2].ptype);
    ASSERT_EQ(1UL, getComponentNumber(ss, 2));

    ASSERT_EQ(JSONSL_PATH_STRING, ss[3].ptype);
    ASSERT_EQ("item", getComponentString(ss, 3));

    ASSERT_EQ(JSONSL_PATH_NUMERIC, ss[4].ptype);
    ASSERT_EQ(9UL, getComponentNumber(ss, 4));

    // Try again, using [] syntax
    pth = "foo[0][0][0]";
    ASSERT_EQ(0, ss.parse(pth));
    ASSERT_EQ(5UL, ss.size());

    pth = "[1][2][3]";
    ASSERT_EQ(0, ss.parse(pth));
    ASSERT_EQ(4UL, ss.size());
}

TEST_F(PathTests, testEscapes) {
    Path ss;
    std::string pth = "`simple`.`escaped`.`path`";
    ASSERT_EQ(0, ss.parse(pth));
    ASSERT_EQ("simple", getComponentString(ss, 1));
    ASSERT_EQ("escaped", getComponentString(ss, 2));
    ASSERT_EQ("path", getComponentString(ss, 3));

    // Try something more complex
    ss.clear();
    pth = "escaped.`arr.idx`[9]";
    ASSERT_EQ(0, ss.parse(pth));
    ASSERT_EQ("escaped", getComponentString(ss, 1));
    ASSERT_EQ("arr.idx", getComponentString(ss, 2));
    ASSERT_EQ(9UL, getComponentNumber(ss, 3));

    ss.clear();
    pth = "`BACKTICK``HAPPY`.`CAMPER`";
    ASSERT_EQ(0, ss.parse(pth));
    ASSERT_EQ("BACKTICK`HAPPY", getComponentString(ss, 1));
    ASSERT_EQ("CAMPER", getComponentString(ss, 2));

    // MB-30278: A subsequent parse of a path containing an escaped symbol
    // fails due to incorrect caching.
    ss.clear();
    pth = "trailing``";
    ASSERT_EQ(0, ss.parse(pth));
    ASSERT_EQ("trailing`", getComponentString(ss, 1));

    // Escaped backticks at both the start and end of a component
    ss.clear();
    pth = "``foo``";
    ASSERT_EQ(0, ss.parse(pth));
    ASSERT_EQ("`foo`", getComponentString(ss, 1));

    ss.clear();
    pth = "```foo.bar```";
    ASSERT_EQ(0, ss.parse(pth));
    ASSERT_EQ("`foo.bar`", getComponentString(ss, 1));

    ss.clear();
    pth = "``a`.`b``";
    ASSERT_EQ(0, ss.parse(pth));
    ASSERT_EQ("`a.b`", getComponentString(ss, 1));
}

// A component enclosed in backticks is quoted as a whole when every
// backtick inside is escaped (doubled); a key consisting of backticks only
// is written that way
TEST_F(PathTests, testQuotedBackticks) {
    Path ss;
    ASSERT_EQ(0, ss.parse("````"));
    ASSERT_EQ(2UL, ss.size());
    EXPECT_EQ("`", getComponentString(ss, 1));
    ASSERT_EQ(0, ss.parse("``````"));
    EXPECT_EQ("``", getComponentString(ss, 1));
    ASSERT_EQ(0, ss.parse("a.````.b"));
    ASSERT_EQ(4UL, ss.size());
    EXPECT_EQ("`", getComponentString(ss, 2));
    ASSERT_EQ(0, ss.parse("```a```"));
    EXPECT_EQ("`a`", getComponentString(ss, 1));
    ASSERT_EQ(0, ss.parse("`a````b`"));
    EXPECT_EQ("a``b", getComponentString(ss, 1));

    // Not quoted as a whole: escaped backticks are literal backticks, and
    // single ones (quotes) are removed
    ASSERT_EQ(0, ss.parse("x````"));
    EXPECT_EQ("x``", getComponentString(ss, 1));
    ASSERT_EQ(0, ss.parse("```a`"));
    EXPECT_EQ("`a", getComponentString(ss, 1));
    ASSERT_EQ(0, ss.parse("`a`b"));
    EXPECT_EQ("ab", getComponentString(ss, 1));

    // An empty quoted component
    EXPECT_NE(0, ss.parse("``"));
    EXPECT_NE(0, ss.parse("a.``"));
}

TEST_F(PathTests, testNegativePath) {
    Path ss;
    std::string pth = "foo[-1][-1][-1]";
    ASSERT_EQ(0, ss.parse(pth));
    ASSERT_EQ(5UL, ss.size());
    ASSERT_TRUE(!!ss.components_s[2].is_neg);
    ASSERT_TRUE(!!ss.components_s[3].is_neg);
    ASSERT_TRUE(!!ss.components_s[4].is_neg);
    ASSERT_TRUE(!!ss.has_negix);

    ss.clear();
    pth = "foo[-2]";
    ASSERT_NE(0, ss.parse(pth));
}

TEST_F(PathTests, testIsJsonWs) {
    // is_json_ws() takes a plain (possibly signed) char and must not
    // rely on isspace(), which is undefined behavior for byte values
    // that aren't representable as unsigned char or EOF (e.g. any
    // byte >= 0x80, such as a UTF-8 continuation byte).
    for (int c = 0; c < 256; ++c) {
        bool expected = (c == 0x20 || c == 0x09 || c == 0x0A || c == 0x0D);
        EXPECT_EQ(expected, is_json_ws(static_cast<char>(c)))
                << "byte 0x" << std::hex << c;
    }
}

TEST_F(PathTests, testArrayIndexOverflow) {
    Path ss;

    // An index of exactly LONG_MAX must still be accepted: it's the
    // largest index from_chars() accepts into the long taken by
    // add_array_index().
    auto ok = std::to_string(std::numeric_limits<long>::max());
    std::string pth = "arr[" + ok + "]";
    ASSERT_EQ(0, ss.parse(pth)) << pth;
    ASSERT_EQ(3UL, ss.size());
    EXPECT_EQ(static_cast<unsigned long>(std::numeric_limits<long>::max()),
              ss.components_s[2].idx);
    EXPECT_FALSE(ss.components_s[2].is_neg);

    // One past LONG_MAX is out of range for a long and must be rejected.
    ss.clear();
    auto toobig =
            static_cast<unsigned long long>(std::numeric_limits<long>::max()) +
            1;
    pth = "arr[" + std::to_string(toobig) + "]";
    ASSERT_NE(0, ss.parse(pth)) << pth;

    // 2^64 - 1 is -1 when truncated to a 64-bit long. It must be
    // rejected as out of range, not reinterpreted as
    // add_array_index()'s "last element" sentinel.
    ss.clear();
    pth = "arr[18446744073709551615]";
    ASSERT_NE(0, ss.parse(pth)) << pth;

    // 2^61 * 10 wraps around to 2^62 in a 64-bit size_t, which is
    // larger than 2^61 (so a "result got smaller" check misses it)
    // and fits in a long. It must be rejected rather than parsed as
    // index 2^62.
    ss.clear();
    pth = "arr[23058430092136939520]";
    ASSERT_NE(0, ss.parse(pth)) << pth;
}

TEST_F(PathTests, testArrayIndexSyntax) {
    // An array index may only consist of decimal digits (or be "-1").
    // These are accepted by other number parsers (strtol() and friends
    // skip leading whitespace and accept a '+' sign), but from_chars()
    // must reject them: either it fails to parse, or it doesn't consume
    // the whole index. An empty index, and an index starting with '-'
    // other than "-1", are rejected before from_chars() is called (which
    // would accept a '-' sign).
    for (const std::string index :
         {"+1", "1.5", " 1", "1 ", "0x1", "1e3", "", "-0", "--1", "-01"}) {
        Path ss;
        const std::string pth = "arr[" + index + "]";
        EXPECT_EQ(JSONSL_ERROR_INVALID_NUMBER, ss.parse(pth)) << pth;
    }

    // Leading zeros are accepted (the index is still decimal)
    Path ss;
    ASSERT_EQ(0, ss.parse("arr[01]"));
    ASSERT_EQ(3UL, ss.size());
    EXPECT_EQ(1UL, ss.components_s[2].idx);
}

TEST_F(PathTests, testInvalidSequence) {
    Path ss;
    std::string pth = "hello[0]world";
    ASSERT_NE(0, ss.parse(pth));

    pth = "[not][a][number]";
    ASSERT_NE(0, ss.parse(pth));
}

TEST_F(PathTests, testJsonEscapes) {
    Path ss;

    // Reject any path not considered valid as a JSON string. N1QL escapes
    // are *only* for n1ql syntax tokens (like ., ], [, `)
    std::string pth = "\"invalid.path";
    ASSERT_NE(0, ss.parse(pth));

    pth = "\\"
          "\"quoted.path";
    ASSERT_EQ(0, ss.parse(pth));
}

// A component is kept both as written (for writing it to the document)
// and with its escapes decoded (for comparing it with the document's keys)
TEST_F(PathTests, testDecodedComponents) {
    Path ss;
    ASSERT_EQ(0, ss.parse(R"(a\nb.\"q\".x\/y.\\.`c\td`.plain)"));
    ASSERT_EQ(7UL, ss.size());
    EXPECT_EQ(R"(a\nb)", getComponentString(ss, 1));
    EXPECT_EQ("a\nb", getComponentKey(ss, 1));
    EXPECT_EQ(R"(\"q\")", getComponentString(ss, 2));
    EXPECT_EQ(R"("q")", getComponentKey(ss, 2));
    EXPECT_EQ(R"(x\/y)", getComponentString(ss, 3));
    EXPECT_EQ("x/y", getComponentKey(ss, 3));
    EXPECT_EQ(R"(\\)", getComponentString(ss, 4));
    EXPECT_EQ(R"(\)", getComponentKey(ss, 4));
    EXPECT_EQ(R"(c\td)", getComponentString(ss, 5));
    EXPECT_EQ("c\td", getComponentKey(ss, 5));
    EXPECT_EQ("plain", getComponentString(ss, 6));
    EXPECT_EQ("plain", getComponentKey(ss, 6));
}

TEST_F(PathTests, testUtf8Path) {
    Path ss;
    // \xc3\xba = ú
    std::string pth("F\xC3\xBAtbol");
    ASSERT_EQ(0, ss.parse(pth));
    ASSERT_EQ("F\xC3\xBAtbol", getComponentString(ss, 1));
}

TEST_F(PathTests, testGetRootType) {
    ASSERT_EQ(JSONSL_T_LIST, Util::get_root_type(Command::ARRAY_PREPEND, ""));
    ASSERT_EQ(JSONSL_T_OBJECT,
              Util::get_root_type(Command::ARRAY_PREPEND, "a"));
    ASSERT_EQ(JSONSL_T_UNKNOWN, Util::get_root_type(Command::DICT_UPSERT, ""));
    ASSERT_EQ(JSONSL_T_LIST, Util::get_root_type(Command::ARRAY_APPEND_P, ""));
    ASSERT_EQ(JSONSL_T_LIST, Util::get_root_type(Command::ARRAY_APPEND, "[1]"));
    ASSERT_EQ(JSONSL_T_LIST,
              Util::get_root_type(Command::ARRAY_PREPEND, "[-1]"));
    ASSERT_EQ(JSONSL_T_LIST,
              Util::get_root_type(Command::ARRAY_ADD_UNIQUE, ""));
    ASSERT_EQ(JSONSL_T_LIST,
              Util::get_root_type(Command::ARRAY_ADD_UNIQUE_P, ""));
    // Leading whitespace is part of the first key (see the test below)
    ASSERT_EQ(JSONSL_T_OBJECT,
              Util::get_root_type(Command::DICT_UPSERT, "   [0]"));
    ASSERT_EQ(JSONSL_T_OBJECT,
              Util::get_root_type(Command::DICT_UPSERT, "   foo"));
    ASSERT_EQ(JSONSL_T_OBJECT,
              Util::get_root_type(Command::DICT_UPSERT, "   "));
    ASSERT_EQ(JSONSL_T_OBJECT,
              Util::get_root_type(Command::ARRAY_APPEND_P, " "));
}

// The root type determined from the path must be the type of the root the
// path is parsed to require, so that an operation on a new document with
// that root succeeds
TEST_F(PathTests, testGetRootTypeMatchesPath) {
    for (const std::string path : {" ", "   [0]", " .x", "  [1].a", "[0]"}) {
        Path parsed;
        ASSERT_EQ(0, parsed.parse(path)) << path;
        const auto expected = parsed[1].ptype == JSONSL_PATH_NUMERIC
                                      ? JSONSL_T_LIST
                                      : JSONSL_T_OBJECT;
        EXPECT_EQ(expected, Util::get_root_type(Command::DICT_UPSERT_P, path))
                << path;
    }
}

TEST_F(PathTests, testEdgeCasesAndErrors) {
    Path path;

    // Empty components at start, middle, end, or inside backticks
    EXPECT_NE(0, path.parse(".foo"));
    path.clear();
    EXPECT_NE(0, path.parse("foo."));
    path.clear();
    EXPECT_NE(0, path.parse("foo.bar."));
    path.clear();
    EXPECT_NE(0, path.parse("[0]."));
    path.clear();
    EXPECT_NE(0, path.parse("foo[0]."));
    path.clear();
    EXPECT_NE(0, path.parse("foo..bar"));
    path.clear();
    EXPECT_NE(0, path.parse("``"));
    path.clear();
    EXPECT_NE(0, path.parse("foo.``.bar"));

    // Unclosed backtick
    path.clear();
    EXPECT_NE(0, path.parse("`unclosed"));
    path.clear();
    EXPECT_NE(0, path.parse("foo.`unclosed"));

    // Multiple backtick-escaped components in a single path, plus cache reuse
    path.clear();
    ASSERT_EQ(0, path.parse("`a``1`.`b``2`.`c``3`"));
    ASSERT_EQ(4UL, path.size());
    EXPECT_EQ("a`1", getComponentString(path, 1));
    EXPECT_EQ("b`2", getComponentString(path, 2));
    EXPECT_EQ("c`3", getComponentString(path, 3));

    path.clear();
    ASSERT_EQ(0, path.parse("`d``4`.`e``5`"));
    ASSERT_EQ(3UL, path.size());
    EXPECT_EQ("d`4", getComponentString(path, 1));
    EXPECT_EQ("e`5", getComponentString(path, 2));

    // All valid JSON escapes in a path component
    path.clear();
    ASSERT_EQ(0, path.parse(R"(a\"\\\/\b\f\n\r\t.b)"));
    ASSERT_EQ(3UL, path.size());
    EXPECT_EQ(R"(a\"\\\/\b\f\n\r\t)", getComponentString(path, 1));
    EXPECT_EQ("b", getComponentString(path, 2));

    // Disallowed \uXXXX escape and invalid escape in path
    path.clear();
    EXPECT_NE(0, path.parse(R"(a\u0041)"));
    path.clear();
    EXPECT_NE(0, path.parse(R"(a\x)"));

    // Incomplete escape at end of path or before delimiter
    path.clear();
    EXPECT_NE(0, path.parse("a\\"));
    path.clear();
    EXPECT_NE(0, path.parse("a\\.b"));
    path.clear();
    EXPECT_NE(0, path.parse("a\\[0]"));
    path.clear();
    EXPECT_NE(0, path.parse("`a\\`"));

    // All JSON control characters (0x00..0x1F) are rejected when unescaped,
    // wherever they are in the path (including in quoted components)
    for (int ctrl = 0; ctrl <= 0x1F; ++ctrl) {
        const std::string ch(1, static_cast<char>(ctrl));
        for (const std::string& ctrlPath : {"a" + ch + "b",
                                            ch + "ab",
                                            "ab" + ch,
                                            "`a" + ch + "b`",
                                            "x.a" + ch + "b",
                                            "x.`a" + ch + "b`",
                                            "x[0].a" + ch + "b",
                                            "x.ab" + ch}) {
            path.clear();
            EXPECT_NE(0, path.parse(ctrlPath))
                    << "ctrl=0x" << std::hex << ctrl << " path=" << ctrlPath;
        }
    }
    // A backslash can't escape a path token
    for (const std::string escapedToken : {R"(a\.b)", R"(a\[0])", R"(a\])"}) {
        path.clear();
        EXPECT_NE(0, path.parse(escapedToken)) << escapedToken;
    }

    // 0x20 (space) is accepted, as part of the key
    path.clear();
    ASSERT_EQ(0, path.parse("a b"));
    ASSERT_EQ(2UL, path.size());
    EXPECT_EQ("a b", getComponentString(path, 1));
    path.clear();
    ASSERT_EQ(0, path.parse("x.`a b`"));
    ASSERT_EQ(3UL, path.size());
    EXPECT_EQ("a b", getComponentString(path, 2));

    // Stray closing bracket, unclosed bracket, empty bracket, invalid index
    path.clear();
    EXPECT_NE(0, path.parse("a]b"));
    path.clear();
    EXPECT_NE(0, path.parse("a[0"));
    path.clear();
    EXPECT_NE(0, path.parse("[]"));
    path.clear();
    EXPECT_NE(0, path.parse("a[]"));
    path.clear();
    EXPECT_NE(0, path.parse("a[0][]"));
    path.clear();
    EXPECT_NE(0, path.parse("a[-]"));
    path.clear();
    EXPECT_NE(0, path.parse("a[-10]"));

    // Multiplication overflow in numeric component parsing
    path.clear();
    EXPECT_NE(0, path.parse("arr[999999999999999999999999999999]"));

    // Exceeding Limits::MAX_COMPONENTS with string or numeric components
    std::string deepStrPath;
    std::string deepArrPath;
    for (size_t idx = 0; idx <= Limits::MAX_COMPONENTS; ++idx) {
        if (idx > 0) {
            deepStrPath += ".";
        }
        deepStrPath += "a";
        deepArrPath += "[0]";
    }
    path.clear();
    EXPECT_EQ(JSONSL_ERROR_LEVELS_EXCEEDED, path.parse(deepStrPath));
    path.clear();
    EXPECT_EQ(JSONSL_ERROR_LEVELS_EXCEEDED, path.parse(deepArrPath));
}

TEST_F(PathTests, testLocHelpers) {
    Loc loc;
    EXPECT_TRUE(loc.empty());
    EXPECT_EQ("", loc.to_string());

    const std::string text = "  \t\r\nhello world \n\t ";
    loc.assign(text.data(), text.size());
    EXPECT_FALSE(loc.empty());

    loc.ltrim(5);
    EXPECT_EQ("hello world \n\t ", loc.to_string());

    loc.rtrim(4);
    EXPECT_EQ("hello world", loc.to_string());

    loc.clear();
    EXPECT_TRUE(loc.empty());
    EXPECT_EQ(0U, loc.length);
}

TEST_F(PathTests, testComponentStringViewsAndReusedParsing) {
    Path path;
    const std::string path_str = "items[2].name.`escaped``field`";
    ASSERT_EQ(0, path.parse(std::string_view(path_str)));
    ASSERT_EQ(5UL, path.size());

    EXPECT_TRUE(path[0].is_root());
    EXPECT_FALSE(path[0].is_string());
    EXPECT_FALSE(path[0].is_numeric());

    EXPECT_TRUE(path[1].is_string());
    EXPECT_EQ("items", path[1].str());

    EXPECT_TRUE(path[2].is_numeric());
    EXPECT_EQ(2UL, path[2].idx);

    EXPECT_TRUE(path[3].is_string());
    EXPECT_EQ("name", path[3].str());

    EXPECT_TRUE(path[4].is_string());
    EXPECT_EQ("escaped`field", path[4].str());

    // A null NUL-terminated path is rejected rather than passed to strlen()
    const char* nullPath = nullptr;
    EXPECT_EQ(JSONSL_ERROR_JPR_BADPATH, path.parse(nullPath));

    // Re-parse directly without calling clear()
    ASSERT_EQ(0, path.parse("alpha[0]"));
    ASSERT_EQ(3UL, path.size());
    EXPECT_EQ("alpha", path[1].str());
    EXPECT_EQ(0UL, path[2].idx);

    // Large escaped component (>1024 chars) to verify overflow buffer fallback
    std::string large_escaped = "`" + std::string(1200, 'x') + "``y`";
    ASSERT_EQ(0, path.parse(large_escaped));
    ASSERT_EQ(2UL, path.size());
    std::string expected = std::string(1200, 'x') + "`y";
    EXPECT_EQ(expected, path[1].str());

    // Escaped components (which are unescaped without stripping the
    // backticks around them first, as they contain more than two) using the
    // inline buffer of 1024 bytes, overflowing it, fitting in what is left of
    // it after an overflow, filling it exactly, and overflowing it again. A
    // component is stored inline if its escaped length fits, and uses its
    // unescaped length (3 bytes less) of the buffer.
    // 1005 escaped bytes, 1002 used
    const std::string inline1 = "`" + std::string(1000, 'a') + "``1`";
    // 1002 + 105 > 1024
    const std::string overflow1 = "`" + std::string(100, 'b') + "``2`";
    // 1002 + 6 <= 1024, 1005 used
    const std::string inline2 = "`c``3`";
    // 1005 + 19 == 1024, 1021 used
    const std::string fills = "`" + std::string(14, 'd') + "``4`";
    // 1021 + 6 > 1024
    const std::string overflow2 = "`e``5`";
    const std::string components = inline1 + "." + overflow1 + "." + inline2 +
                                   "." + fills + "." + overflow2;
    ASSERT_EQ(0, path.parse(components));
    ASSERT_EQ(6UL, path.size());
    EXPECT_EQ(std::string(1000, 'a') + "`1", path[1].str());
    EXPECT_EQ(std::string(100, 'b') + "`2", path[2].str());
    EXPECT_EQ("c`3", path[3].str());
    EXPECT_EQ(std::string(14, 'd') + "`4", path[4].str());
    EXPECT_EQ("e`5", path[5].str());

    // Components with JSON escapes are decoded into the same buffer (and
    // keep the component as written in the path), also when it overflows
    const std::string long_key(1100, 'k');
    const std::string decoded = long_key + R"(\n.a\/b.`x``y`\t)";
    ASSERT_EQ(0, path.parse(decoded));
    ASSERT_EQ(4UL, path.size());
    EXPECT_EQ(long_key + "\n", path[1].str());
    EXPECT_EQ(long_key + R"(\n)", path[1].escaped_str());
    EXPECT_EQ("a/b", path[2].str());
    EXPECT_EQ(R"(a\/b)", path[2].escaped_str());
    EXPECT_EQ("x`y\t", path[3].str());
    EXPECT_EQ(R"(x`y\t)", path[3].escaped_str());
}
