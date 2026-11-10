/*
 *     Copyright 2026-Present Couchbase, Inc.
 *
 *   Use of this software is governed by the Business Source License included
 *   in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
 *   in that file, in accordance with the Business Source License, use of this
 *   software will be governed by the Apache License, Version 2.0, included in
 *   the file licenses/APL2.txt.
 */

#include "subdoc/array_scan.h"
#include "subdoc/match.h"
#include "subdoc/path.h"
#include <gtest/gtest.h>
#include <random>
#include <string>
#include <utility>
#include <vector>

using Subdoc::ArrayScanResult;
using Subdoc::Match;
using Subdoc::Path;
using Subdoc::scan_array;
using ScanStatus = ArrayScanResult::Status;

namespace {

/**
 * Scan the array at the beginning of the document (with trailing data to
 * verify that the scan stops at the right place) and verify that the
 * located array is the expected one.
 */
void expectArray(std::string_view array, size_t elements) {
    const std::string doc = std::string(array) + R"(,"next":[1,2]})";
    const auto result = scan_array(doc, {});
    ASSERT_EQ(ScanStatus::Success, result.status) << array;
    EXPECT_EQ(array.size(), result.length) << array;
    EXPECT_EQ(elements, result.num_elements) << array;
}

} // namespace

TEST(ArrayScanTest, Empty) {
    expectArray("[]", 0);
    expectArray("[ \t\r\n ]", 0);
}

TEST(ArrayScanTest, Primitives) {
    expectArray("[1]", 1);
    expectArray("[1,2,3]", 3);
    expectArray(R"([ 1 , "two" , true , null , -1.5e10 ])", 5);
}

TEST(ArrayScanTest, Strings) {
    // Brackets, braces and commas inside strings must be ignored
    expectArray(R"(["]","[","}","{",","])", 5);
    // Escaped quotes
    expectArray(R"(["\"]", "a\"b\"c"])", 2);
    // Escaped backslash immediately before the closing quote
    expectArray(R"(["\\", "\\\\", "\\\"]"])", 3);
    // Unicode escapes
    expectArray(R"(["\u005d", "\u0022"])", 2);
}

TEST(ArrayScanTest, Nested) {
    expectArray(R"([[1,2],[3,[4,[5]]],{"a":[1,{"b":"]"}]}])", 3);
    expectArray(R"([{}, [], {"k":"v"}])", 3);
}

TEST(ArrayScanTest, Malformed) {
    EXPECT_EQ(ScanStatus::Malformed, scan_array("", {}).status);
    EXPECT_EQ(ScanStatus::Malformed, scan_array("{}", {}).status);
    EXPECT_EQ(ScanStatus::Malformed, scan_array("[", {}).status);
    EXPECT_EQ(ScanStatus::Malformed, scan_array("[1,2", {}).status);
    EXPECT_EQ(ScanStatus::Malformed, scan_array(R"(["abc])", {}).status);
    EXPECT_EQ(ScanStatus::Malformed, scan_array("[\"abc\\\"]", {}).status);
    EXPECT_EQ(ScanStatus::Malformed, scan_array("[[1,2]", {}).status);
    EXPECT_EQ(ScanStatus::Malformed, scan_array("[1}", {}).status);
}

TEST(ArrayScanTest, NeedleFound) {
    EXPECT_EQ(ScanStatus::Found, scan_array("[1,2,3]", "1").status);
    EXPECT_EQ(ScanStatus::Found, scan_array("[1,2,3]", "3").status);
    EXPECT_EQ(ScanStatus::Found, scan_array("[ 1 , 2 , 3 ]", "2").status);
    EXPECT_EQ(ScanStatus::Found, scan_array(R"(["a","b"])", R"("b")").status);
    EXPECT_EQ(ScanStatus::Found,
              scan_array("[1,\"a\\\"b\"]", "\"a\\\"b\"").status);
    EXPECT_EQ(ScanStatus::Found, scan_array("[null,true]", "true").status);
    // Found before the container
    EXPECT_EQ(ScanStatus::Found, scan_array("[1,[2]]", "1").status);
}

TEST(ArrayScanTest, NeedleNotFound) {
    auto result = scan_array("[1,2,3]", "4");
    EXPECT_EQ(ScanStatus::Success, result.status);
    EXPECT_EQ(7, result.length);
    EXPECT_EQ(3, result.num_elements);

    // Prefix/suffix of an element is not a match
    EXPECT_EQ(ScanStatus::Success, scan_array("[12,21]", "1").status);
    // The string and the number differ
    EXPECT_EQ(ScanStatus::Success, scan_array("[1]", R"("1")").status);
    EXPECT_EQ(ScanStatus::Success, scan_array(R"(["1"])", "1").status);
    // Same length, but the number is not the content of the string
    EXPECT_EQ(ScanStatus::Success, scan_array(R"(["23"])", "1234").status);
    // The needle inside a nested string doesn't count
    EXPECT_EQ(ScanStatus::Success,
              scan_array("[\"x,\\\"a\\\"\"]", R"("a")").status);
    EXPECT_EQ(ScanStatus::Success, scan_array("[]", "1").status);
}

TEST(ArrayScanTest, NeedleNonPrimitive) {
    EXPECT_EQ(ScanStatus::NonPrimitive, scan_array("[[1]]", "1").status);
    EXPECT_EQ(ScanStatus::NonPrimitive,
              scan_array(R"([0,{"a":1},1])", "1").status);
}

TEST(ArrayScanTest, BlockBoundaries) {
    // Place strings with escapes, brackets and the end of the array at
    // every offset relative to the 64 byte blocks used by the scanner
    const std::string escaped = R"("a\\\"],\\\\")";
    for (size_t pad = 0; pad < 130; ++pad) {
        const std::string array = "[" + std::string(pad, ' ') + "3," + escaped +
                                  ",\"" + std::string(pad, 'x') +
                                  R"(",{"b":"]"},"\\",[1,[2]]])";
        expectArray(array, 6);
        EXPECT_EQ(ScanStatus::Found, scan_array(array, "3").status) << array;
        EXPECT_EQ(ScanStatus::Found, scan_array(array, escaped).status)
                << array;
        EXPECT_EQ(ScanStatus::NonPrimitive, scan_array(array, "4").status)
                << array;
        EXPECT_EQ(ScanStatus::NonPrimitive,
                  scan_array(array, "\"\\\\\"").status)
                << array;
    }
}

namespace {

/**
 * Scan the array at the beginning of the document (with trailing data)
 * and return the last element as located by the scanner.
 */
std::string lastElement(std::string_view array) {
    const std::string doc = std::string(array) + R"(,"next":[1,2]})";
    const auto result = scan_array(doc, {});
    EXPECT_EQ(ScanStatus::Success, result.status) << array;
    return doc.substr(result.element_offset, result.element_length);
}

} // namespace

TEST(ArrayScanTest, LastElement) {
    EXPECT_EQ("1", lastElement("[1]"));
    EXPECT_EQ("3", lastElement("[1,2,3]"));
    // Surrounding whitespace isn't part of the element
    EXPECT_EQ("-1.5e10", lastElement("[ 1 , true ,\t-1.5e10 \n]"));
    EXPECT_EQ("null", lastElement("[ null ]"));
    // Commas and brackets inside strings and containers are ignored
    EXPECT_EQ("\"a,\\\"],b\"", lastElement("[1,\"a,\\\"],b\"]"));
    EXPECT_EQ(R"({"a":[4,5],"b":","})",
              lastElement(R"([1,[2,3],{"a":[4,5],"b":","}])"));
    EXPECT_EQ("[1,2]", lastElement("[[1,2]]"));
    EXPECT_EQ("[]", lastElement("[1,[]]"));

    // The last comma and the end of the array in different 64 byte blocks
    const std::string escaped = R"("a\\\"],\\\\")";
    for (size_t pad = 0; pad < 130; ++pad) {
        const std::string last = "\"" + std::string(pad, 'x') + "\"";
        EXPECT_EQ(last,
                  lastElement("[" + escaped + "," + std::string(pad, ' ') +
                              last + " ]"))
                << pad;
        EXPECT_EQ(escaped,
                  lastElement("[" + last + "," + std::string(pad, ' ') +
                              escaped + "]"))
                << pad;
    }
}

namespace {

/** Generate a random JSON value (biased towards nasty strings) */
void randomScanValue(std::mt19937& gen, std::string& out, int depth) {
    std::uniform_int_distribution<int> kind(0, depth > 3 ? 3 : 5);
    std::uniform_int_distribution<int> len(0, 80);
    static const std::string_view alphabet = R"(ab[]{},:" \)";
    switch (kind(gen)) {
    case 0:
        out.append(std::to_string(gen() % 100000));
        return;
    case 1:
        out.append(gen() % 2 ? "true" : "null");
        return;
    case 2:
    case 3: {
        out.push_back('"');
        const int n = len(gen);
        for (int ii = 0; ii < n; ++ii) {
            const char ch = alphabet[gen() % alphabet.size()];
            if (ch == '"' || ch == '\\') {
                out.push_back('\\');
            }
            out.push_back(ch);
        }
        out.push_back('"');
        return;
    }
    case 4: {
        out.push_back('[');
        const int n = len(gen) % 6;
        for (int ii = 0; ii < n; ++ii) {
            if (ii) {
                out.append(gen() % 4 ? "," : " , ");
            }
            randomScanValue(gen, out, depth + 1);
        }
        out.push_back(']');
        return;
    }
    default: {
        out.push_back('{');
        const int n = len(gen) % 6;
        for (int ii = 0; ii < n; ++ii) {
            if (ii) {
                out.push_back(',');
            }
            out.append("\"k" + std::to_string(ii) + "\":");
            randomScanValue(gen, out, depth + 1);
        }
        out.push_back('}');
        return;
    }
    }
}

} // namespace

/**
 * Verify that matching a container (which is located with the scanner)
 * gives the container and the number of children in the generated
 * document, with random values before, in and after it.
 */
TEST(ArrayScanTest, RandomDocumentsMatchContainer) {
    std::mt19937 gen(0xc0ffee);
    auto* jsn = Match::jsn_alloc();
    Path path;
    ASSERT_EQ(0, path.parse("container"));
    for (int iteration = 0; iteration < 4000; ++iteration) {
        // Every other document has an object rather than an array
        const bool object = iteration % 2;
        std::string doc = R"({"before":)";
        randomScanValue(gen, doc, 0);
        doc.append(R"(,"container":)");
        const size_t begin = doc.size();
        doc.push_back(object ? '{' : '[');
        const int elements = int(gen() % 40);
        for (int ii = 0; ii < elements; ++ii) {
            if (ii) {
                doc.push_back(',');
            }
            if (object) {
                doc.append("\"k" + std::to_string(ii) + "\":");
            }
            randomScanValue(gen, doc, 1);
        }
        doc.push_back(object ? '}' : ']');
        const std::string container = doc.substr(begin);
        doc.append(R"(,"after":)");
        randomScanValue(gen, doc, 0);
        doc.push_back('}');

        Match match;
        match.exec_match(doc, path, jsn);
        ASSERT_EQ(JSONSL_ERROR_SUCCESS, match.status) << doc;
        ASSERT_EQ(JSONSL_MATCH_COMPLETE, match.matchres) << doc;
        ASSERT_EQ(object ? JSONSL_T_OBJECT : JSONSL_T_LIST, match.type) << doc;
        ASSERT_EQ(container, match.loc_deepest.to_string()) << doc;
        // jsonsl counts both the keys and the values in an object
        ASSERT_EQ(object ? 2 * elements : elements, int(match.num_children))
                << doc;
        ASSERT_TRUE(match.immediate_parent_found) << doc;
    }
    Match::jsn_free(jsn);
}

TEST(ArrayScanTest, Objects) {
    auto expectObject = [](std::string_view object, size_t members) {
        const std::string doc = std::string(object) + R"(,"next":{"a":1}})";
        const auto result = Subdoc::scan_container(doc);
        ASSERT_EQ(ScanStatus::Success, result.status) << object;
        EXPECT_EQ(object.size(), result.length) << object;
        EXPECT_EQ(members, result.num_elements) << object;
    };
    expectObject("{}", 0);
    expectObject("{ \n }", 0);
    expectObject(R"({"a":1})", 1);
    expectObject(R"({"a":1,"b":[1,2],"c":{"d":"}","e":","}})", 3);
    expectObject(R"({"}":"{", "a\"b":"\\"})", 2);

    // Arrays work as well
    EXPECT_EQ(3, Subdoc::scan_container("[1,[2,3],4]").num_elements);

    EXPECT_EQ(ScanStatus::Malformed,
              Subdoc::scan_container(R"({"a":1)").status);
    EXPECT_EQ(ScanStatus::Malformed,
              Subdoc::scan_container(R"({"a":1])").status);
    EXPECT_EQ(ScanStatus::Malformed, Subdoc::scan_container("1").status);
    // Only arrays may be searched / filtered
    EXPECT_EQ(ScanStatus::Malformed, scan_array(R"({"a":1})", "1").status);
    EXPECT_EQ(ScanStatus::Malformed, scan_array(R"({"a":1})", {}).status);
}

namespace {

/** Run filter_array() and return the status and the survivors */
std::pair<ScanStatus, std::string> filter(std::string_view array,
                                          std::string_view needle,
                                          bool remove_all) {
    std::string survivors;
    const auto result =
            Subdoc::filter_array(array, needle, remove_all, survivors);
    return {result.status, survivors};
}

} // namespace

TEST(ArrayScanTest, FilterFirst) {
    EXPECT_EQ(std::make_pair(ScanStatus::Success, std::string("1,3")),
              filter("[1,2,3]", "2", false));
    EXPECT_EQ(
            std::make_pair(ScanStatus::Success, std::string(R"("a",1,"a",1)")),
            filter(R"([1,"a",1,"a",1])", "1", false));
    EXPECT_EQ(std::make_pair(ScanStatus::Success, std::string()),
              filter(R"(["only"])", R"("only")", false));
    EXPECT_EQ(std::make_pair(ScanStatus::Success, std::string("1,2,3")),
              filter("[1,2,3]", "99", false));
    EXPECT_EQ(std::make_pair(ScanStatus::Success, std::string()),
              filter("[]", "1", false));
}

TEST(ArrayScanTest, FilterAll) {
    EXPECT_EQ(std::make_pair(ScanStatus::Success, std::string(R"("a","a")")),
              filter(R"([1,"a",1,"a",1])", "1", true));
    EXPECT_EQ(std::make_pair(ScanStatus::Success, std::string()),
              filter("[5,5,5]", "5", true));
    EXPECT_EQ(std::make_pair(ScanStatus::Success, std::string("2,3,4")),
              filter("[1,2,3,1,4,1]", "1", true));
}

TEST(ArrayScanTest, FilterCountsRemoved) {
    std::string survivors;
    auto result = Subdoc::filter_array("[1,2,1,3,1]", "1", true, survivors);
    EXPECT_EQ(ScanStatus::Success, result.status);
    EXPECT_EQ(3, result.num_removed);
    EXPECT_EQ(5, result.num_elements);
    EXPECT_EQ(11, result.length);

    survivors.clear();
    result = Subdoc::filter_array("[1,2,1,3,1]", "1", false, survivors);
    EXPECT_EQ(1, result.num_removed);

    survivors.clear();
    result = Subdoc::filter_array("[1,2,1,3,1]", "4", true, survivors);
    EXPECT_EQ(0, result.num_removed);
}

TEST(ArrayScanTest, FilterWhitespace) {
    // Whitespace around the removed elements is dropped, and whitespace
    // between consecutive survivors is kept
    EXPECT_EQ(std::make_pair(ScanStatus::Success, std::string("1 , 2,3 ,\n4")),
              filter("[ 1 , 2 , 9 , 3 ,\n4 ]", "9", false));
}

TEST(ArrayScanTest, FilterStrings) {
    EXPECT_EQ(std::make_pair(ScanStatus::Success,
                             std::string("\"]\",\"a\\\"b\",\",\"")),
              filter("[\"]\",\"x\",\"a\\\"b\",\"x\",\",\"]", R"("x")", true));
    // The full text of the element is compared
    EXPECT_EQ(std::make_pair(ScanStatus::Success, std::string(R"("23")")),
              filter(R"(["23"])", "1234", true));
}

TEST(ArrayScanTest, FilterNonPrimitive) {
    // A container anywhere in the array is an error, even after the
    // element to remove is found
    EXPECT_EQ(ScanStatus::NonPrimitive, filter("[1,[2],3]", "1", false).first);
    EXPECT_EQ(ScanStatus::NonPrimitive, filter("[1,2,{}]", "1", false).first);
    EXPECT_EQ(ScanStatus::NonPrimitive, filter("[[1],1]", "9", true).first);
}

TEST(ArrayScanTest, FilterMalformed) {
    EXPECT_EQ(ScanStatus::Malformed, filter("[1,2", "1", false).first);
    EXPECT_EQ(ScanStatus::Malformed, filter(R"([1,"2])", "1", true).first);
}

/**
 * Verify filter_array() against a trivial implementation on random arrays
 * of primitives (which also cross the 64 byte block boundaries)
 */
TEST(ArrayScanTest, FilterRandom) {
    std::mt19937 gen(0xfeed);
    for (int iteration = 0; iteration < 2000; ++iteration) {
        std::vector<std::string> elements;
        const int count = int(gen() % 60);
        for (int ii = 0; ii < count; ++ii) {
            // A small value space ensures plenty of duplicates
            switch (gen() % 4) {
            case 0:
                elements.emplace_back(std::to_string(gen() % 5));
                break;
            case 1:
                elements.emplace_back(R"("x\"],\\)" +
                                      std::to_string(gen() % 5) + "\"");
                break;
            case 2:
                elements.emplace_back(gen() % 70, 'y');
                elements.back() = "\"" + elements.back() + "\"";
                break;
            default:
                elements.emplace_back(gen() % 2 ? "true" : "null");
                break;
            }
        }
        auto join = [](const std::vector<std::string>& values) {
            std::string ret;
            for (const auto& value : values) {
                if (!ret.empty()) {
                    ret.push_back(',');
                }
                ret.append(value);
            }
            return ret;
        };
        const std::string array = "[" + join(elements) + "]";
        const std::string needle = elements.empty()
                                           ? std::string("0")
                                           : elements[gen() % elements.size()];

        for (const bool remove_all : {false, true}) {
            std::vector<std::string> expected;
            bool removed = false;
            for (const auto& element : elements) {
                if (element == needle && (remove_all || !removed)) {
                    removed = true;
                } else {
                    expected.emplace_back(element);
                }
            }
            ASSERT_EQ(std::make_pair(ScanStatus::Success, join(expected)),
                      filter(array + R"(,{"a":[1]}])", needle, remove_all))
                    << array << " needle:" << needle;
        }
    }
}

TEST(ArrayScanTest, FindElement) {
    const std::string array = R"([ 1 , "a\"],b" ,[2,[3]],{"x":"]"}, null ])";
    auto element = [&array](size_t index) {
        const auto result = Subdoc::find_array_element(array + ",9]", index);
        EXPECT_EQ(ScanStatus::Found, result.status) << index;
        return std::make_pair(
                array.substr(result.element_offset, result.element_length),
                result.has_next);
    };
    EXPECT_EQ(std::make_pair(std::string("1"), true), element(0));
    EXPECT_EQ(std::make_pair(std::string("\"a\\\"],b\""), true), element(1));
    EXPECT_EQ(std::make_pair(std::string("[2,[3]]"), true), element(2));
    EXPECT_EQ(std::make_pair(std::string(R"({"x":"]"})"), true), element(3));
    EXPECT_EQ(std::make_pair(std::string("null"), false), element(4));

    // Past the end
    auto result = Subdoc::find_array_element(array, 5);
    EXPECT_EQ(ScanStatus::Success, result.status);
    EXPECT_EQ(5, result.num_elements);
    EXPECT_EQ(array.size(), result.length);
    result = Subdoc::find_array_element("[]", 0);
    EXPECT_EQ(ScanStatus::Success, result.status);
    EXPECT_EQ(0, result.num_elements);

    EXPECT_EQ(ScanStatus::Malformed,
              Subdoc::find_array_element("[1,2", 5).status);
    EXPECT_EQ(ScanStatus::Malformed,
              Subdoc::find_array_element(R"({"a":1})", 0).status);
}

/**
 * Verify find_array_element() (and the last element reported by
 * scan_array()) against a trivial implementation on random arrays which
 * cross the 64 byte block boundaries
 */
TEST(ArrayScanTest, FindElementRandom) {
    std::mt19937 gen(0xbeef);
    for (int iteration = 0; iteration < 1000; ++iteration) {
        std::vector<std::string> elements;
        const int count = int(gen() % 50);
        for (int ii = 0; ii < count; ++ii) {
            switch (gen() % 4) {
            case 0:
                elements.emplace_back(std::to_string(gen() % 1000));
                break;
            case 1:
                elements.emplace_back(R"("x\"],\\)" +
                                      std::string(gen() % 70, 'y') + "\"");
                break;
            case 2:
                elements.emplace_back(R"({"a":[1,"]"],"b":{}})");
                break;
            default:
                elements.emplace_back("[[],[" + std::to_string(ii) + "]]");
                break;
            }
        }
        std::string array = "[";
        for (int ii = 0; ii < count; ++ii) {
            if (ii) {
                array.append(gen() % 3 ? "," : " , ");
            }
            array.append(elements[ii]);
        }
        array.append("]");
        const std::string doc = array + R"(,"next":[1,2,3]})";

        for (int ii = 0; ii <= count; ++ii) {
            const auto result = Subdoc::find_array_element(doc, ii);
            if (ii == count) {
                ASSERT_EQ(ScanStatus::Success, result.status) << array;
                ASSERT_EQ(size_t(count), result.num_elements) << array;
                ASSERT_EQ(array.size(), result.length) << array;
            } else {
                ASSERT_EQ(ScanStatus::Found, result.status)
                        << array << " " << ii;
                ASSERT_EQ(elements[ii],
                          doc.substr(result.element_offset,
                                     result.element_length))
                        << array << " " << ii;
                ASSERT_EQ(ii + 1 < count, result.has_next) << array;
            }
        }

        const auto result = scan_array(doc, {});
        ASSERT_EQ(ScanStatus::Success, result.status) << array;
        if (count) {
            ASSERT_EQ(elements.back(),
                      doc.substr(result.element_offset, result.element_length))
                    << array;
        }
    }
}

TEST(ArrayScanTest, FindStringEnd) {
    using Subdoc::find_string_end;
    constexpr auto npos = std::string_view::npos;
    EXPECT_EQ(1, find_string_end("\"\""));
    EXPECT_EQ(4, find_string_end("\"abc\",\"next\""));
    // Escaped quotes and backslashes
    EXPECT_EQ(5, find_string_end("\"a\\\"b\",\"c\""));
    EXPECT_EQ(3, find_string_end("\"\\\\\",\"c\""));
    EXPECT_EQ(8, find_string_end("\"\\\\\\\"x\\\\\"]"));
    // Structural characters in the string
    EXPECT_EQ(10, find_string_end("\"[{,:]} ab\"}"));
    // Unterminated
    EXPECT_EQ(npos, find_string_end("\"abc"));
    EXPECT_EQ(npos, find_string_end("\"abc\\\""));
    EXPECT_EQ(npos, find_string_end(""));
    EXPECT_EQ(npos, find_string_end("abc\""));
}

namespace {

/** Reference implementation of find_string_end() */
size_t referenceStringEnd(std::string_view buffer) {
    for (size_t idx = 1; idx < buffer.size(); ++idx) {
        if (buffer[idx] == '\\') {
            ++idx;
        } else if (buffer[idx] == '"') {
            return idx;
        }
    }
    return std::string_view::npos;
}

} // namespace

TEST(ArrayScanTest, FindStringEndRandom) {
    std::mt19937 gen(4711);
    // Mostly plain characters, so that strings of all lengths are generated
    const std::string alphabet = R"(aaaaaaaaaaaaaaaaaaaaaaa \\"[]{},:)";
    for (int ii = 0; ii < 20000; ++ii) {
        std::string buffer = "\"";
        const auto length = gen() % 300;
        for (size_t jj = 0; jj < length; ++jj) {
            buffer.push_back(alphabet[gen() % alphabet.size()]);
        }
        EXPECT_EQ(referenceStringEnd(buffer), Subdoc::find_string_end(buffer))
                << buffer;
    }
}

TEST(ArrayScanTest, FindStringEndBlockBoundaries) {
    // Put the escapes and the closing quote at every position around the
    // 64 byte block boundaries
    for (size_t length = 0; length < 200; ++length) {
        for (const std::string tail : {"", R"(\\)", R"(\")", R"(\\\")"}) {
            const std::string buffer =
                    "\"" + std::string(length, 'x') + tail + R"(","next")";
            EXPECT_EQ(referenceStringEnd(buffer),
                      Subdoc::find_string_end(buffer))
                    << buffer;
            EXPECT_EQ(length + tail.size() + 1, Subdoc::find_string_end(buffer))
                    << buffer;
        }
    }
}

TEST(ArrayScanTest, FindObjectMember) {
    using Subdoc::find_object_member;
    constexpr size_t depth = 100;
    const std::string obj =
            R"({"a":1, "ab" : [1,{"a":2}], "abc":"x,}\"y","":null,"a":3})";
    const std::string doc = obj + R"(,"next":1})";

    auto result = find_object_member(doc, "a", depth);
    ASSERT_EQ(ScanStatus::Found, result.status);
    EXPECT_EQ(0, result.found_index);
    EXPECT_EQ(1, result.element_offset);

    result = find_object_member(doc, "ab", depth);
    ASSERT_EQ(ScanStatus::Found, result.status);
    EXPECT_EQ(1, result.found_index);
    EXPECT_EQ(obj.find(R"("ab")"), result.element_offset);

    result = find_object_member(doc, "abc", depth);
    ASSERT_EQ(ScanStatus::Found, result.status);
    EXPECT_EQ(2, result.found_index);
    EXPECT_EQ(obj.find(R"("abc")"), result.element_offset);

    result = find_object_member(doc, "", depth);
    ASSERT_EQ(ScanStatus::Found, result.status);
    EXPECT_EQ(3, result.found_index);

    // Not found; the end of the object is located
    for (const std::string key : {"b", "abcd", "next", "k"}) {
        result = find_object_member(doc, key, depth);
        ASSERT_EQ(ScanStatus::Success, result.status) << key;
        EXPECT_EQ(obj.size(), result.length) << key;
        EXPECT_EQ(5, result.num_elements) << key;
    }

    // Empty object
    result = find_object_member("{ }", "a", depth);
    ASSERT_EQ(ScanStatus::Success, result.status);
    EXPECT_EQ(3, result.length);
    EXPECT_EQ(0, result.num_elements);

    // A key with an escape sequence before the requested key, which may
    // or may not be equal to it (it is equal to the first one)
    for (const std::string key : {"ab", "a"}) {
        result =
                find_object_member(R"({"x":1,"a\u0062":2,"ab":3})", key, depth);
        ASSERT_EQ(ScanStatus::Escaped, result.status) << key;
        EXPECT_EQ(1, result.found_index) << key;
        EXPECT_EQ(7, result.element_offset) << key;
    }
    // ... but not if it differs before the escape sequence
    result = find_object_member(R"({"x":1,"q\u0062":2,"ab":3})", "ab", depth);
    ASSERT_EQ(ScanStatus::Found, result.status);
    EXPECT_EQ(2, result.found_index);

    // A raw key which is byte-wise equal to the (unescaped) requested key
    // containing a backslash isn't necessarily equal to it: ab\" is ab"
    // unescaped, not ab\ (as written in the document, "ab\\")
    result = find_object_member(R"({"x":1,"ab\"":2,"ab\\":3})", "ab\\", depth);
    ASSERT_EQ(ScanStatus::Escaped, result.status);
    EXPECT_EQ(1, result.found_index);

    // A requested key containing a quote can't be byte-wise equal to a raw
    // key, as an unescaped quote ends the raw key: a":"" is the key a (and
    // its value), not the key a":"
    result = find_object_member(R"({"a":""})", R"(a":")", depth);
    ASSERT_EQ(ScanStatus::Success, result.status);
    EXPECT_EQ(1, result.num_elements);
    result = find_object_member(R"({"a":"","a\":\"":1})", R"(a":")", depth);
    ASSERT_EQ(ScanStatus::Escaped, result.status);
    EXPECT_EQ(1, result.found_index);
    // The same within a 64-byte block without backslashes (the fast path
    // of the scan), with a document longer than a block
    const std::string padding(40, 'x');
    const std::string longDoc = R"({")" + padding + R"(":0,"a":"","y":")" +
                                std::string(80, 'y') + R"("})";
    result = find_object_member(longDoc, R"(a":")", depth);
    ASSERT_EQ(ScanStatus::Success, result.status);
    EXPECT_EQ(3, result.num_elements);
    result = find_object_member(longDoc, "a", depth);
    ASSERT_EQ(ScanStatus::Found, result.status);
    EXPECT_EQ(1, result.found_index);

    // Not an object, malformed and too deep
    EXPECT_EQ(ScanStatus::Malformed,
              find_object_member("[1]", "a", depth).status);
    EXPECT_EQ(ScanStatus::Malformed,
              find_object_member(R"({"a":[1,"b":2})", "b", depth).status);
    EXPECT_EQ(ScanStatus::TooDeep,
              find_object_member(R"({"a":[[1]],"b":2})", "b", 2).status);
    // A container at the maximum depth must be empty
    EXPECT_EQ(ScanStatus::TooDeep,
              find_object_member(R"({"a":[[1]],"b":2})", "b", 3).status);
    EXPECT_EQ(ScanStatus::Found,
              find_object_member(R"({"a":[[]],"b":2})", "b", 3).status);
    EXPECT_EQ(ScanStatus::Found,
              find_object_member(R"({"a":[[1]],"b":2})", "b", 4).status);
}

// Values larger than the size where the rest of them is scanned without
// visiting the members
TEST(ArrayScanTest, FindObjectMemberLargeValues) {
    using Subdoc::find_object_member;
    std::string large = "[";
    for (int ii = 0; ii < 200; ++ii) {
        large += (ii ? "," : "") + std::string(R"({"a":"x,\"y]"})");
    }
    large += "]";
    for (size_t prefix = 0; prefix < 70; ++prefix) {
        const std::string obj = "{\"" + std::string(prefix, 'p') +
                                "\":" + large + R"(,"b":)" + large +
                                R"(,"c":1})";
        auto result = find_object_member(obj, "c", 100);
        ASSERT_EQ(ScanStatus::Found, result.status) << prefix;
        EXPECT_EQ(2, result.found_index) << prefix;
        EXPECT_EQ(obj.rfind(R"("c")"), result.element_offset) << prefix;
        result = find_object_member(obj, "missing", 100);
        ASSERT_EQ(ScanStatus::Success, result.status) << prefix;
        EXPECT_EQ(obj.size(), result.length) << prefix;
        EXPECT_EQ(3, result.num_elements) << prefix;
        // The limit applies within the large values as well
        EXPECT_EQ(ScanStatus::TooDeep, find_object_member(obj, "c", 2).status)
                << prefix;
    }
}

TEST(ArrayScanTest, FindObjectMemberRandom) {
    std::mt19937 gen(1234);
    for (int ii = 0; ii < 5000; ++ii) {
        // Short keys, or keys of at least 8 bytes sharing a long prefix (so
        // that fast_equal() has to compare the last 8 bytes and the rest)
        const std::string prefix = ii % 2 ? "key-number-" : "k";
        // The keys as written in the document
        std::vector<std::string> keys;
        std::string obj = "{";
        const auto members = gen() % 8;
        for (size_t jj = 0; jj < members; ++jj) {
            if (jj) {
                obj += gen() % 2 ? "," : " ,\n";
            }
            std::string key = prefix + std::to_string(gen() % 5);
            if (gen() % 8 == 0) {
                key = prefix + "\\u003" + std::to_string(gen() % 5);
            }
            keys.push_back(key);
            obj += "\"" + key + "\"" + (gen() % 2 ? ":" : " : ");
            randomScanValue(gen, obj, 1);
        }
        obj += "}";
        const std::string key = prefix + std::to_string(gen() % 6);

        // The first member with the key, unless a key with an escape
        // sequence comes before it
        auto expected = ScanStatus::Success;
        size_t index = 0;
        for (size_t jj = 0; jj < keys.size(); ++jj) {
            if (keys[jj] == key) {
                expected = ScanStatus::Found;
                index = jj;
                break;
            }
            if (keys[jj].find('\\') != std::string::npos) {
                expected = ScanStatus::Escaped;
                index = jj;
                break;
            }
        }
        const auto result = Subdoc::find_object_member(obj + ",1]", key, 100);
        ASSERT_EQ(expected, result.status) << obj << " key: " << key;
        if (expected == ScanStatus::Success) {
            EXPECT_EQ(obj.size(), result.length) << obj;
            EXPECT_EQ(keys.size(), result.num_elements) << obj;
        } else {
            EXPECT_EQ(index, result.found_index) << obj << " key: " << key;
            EXPECT_EQ('"', obj[result.element_offset]) << obj;
        }
    }
}

/**
 * Slide a member's key across the boundary between two 64-byte blocks: the
 * shortcut taken when the rest of the block has no backslashes (and the
 * search for a backslash in the part of the key after it) must give the same
 * result wherever the key and its escape sequence are relative to the
 * boundary.
 */
TEST(ArrayScanTest, FindObjectMemberAcrossBlockBoundary) {
    using Subdoc::find_object_member;
    constexpr size_t depth = 100;
    const std::string key = "abcdefgh";
    for (size_t padding = 30; padding <= 70; ++padding) {
        const std::string prefix =
                R"({"x":")" + std::string(padding, 'y') + R"(",")";
        // The key written without escapes is found
        auto result =
                find_object_member(prefix + R"(abcdefgh":1})", key, depth);
        ASSERT_EQ(ScanStatus::Found, result.status) << "padding " << padding;
        EXPECT_EQ(1, result.found_index) << "padding " << padding;
        EXPECT_EQ(prefix.size() - 1, result.element_offset)
                << "padding " << padding;

        // Written with an escape sequence (\u0063 is c), it's left to the
        // caller to decode and compare
        result =
                find_object_member(prefix + R"(ab\u0063defgh":1})", key, depth);
        ASSERT_EQ(ScanStatus::Escaped, result.status) << "padding " << padding;
        EXPECT_EQ(1, result.found_index) << "padding " << padding;

        // A key which only differs in its last byte isn't found
        result = find_object_member(prefix + R"(abcdefgx":1})", key, depth);
        ASSERT_EQ(ScanStatus::Success, result.status) << "padding " << padding;
        EXPECT_EQ(2, result.num_elements) << "padding " << padding;
    }
}

TEST(ArrayScanTest, LongStrings) {
    // Strings spanning several blocks, with the escapes and the closing
    // quote at every position around the block boundaries
    for (size_t length = 60; length < 200; ++length) {
        for (const std::string tail : {"", R"(\\)", R"(\")", R"(\\\")"}) {
            const std::string str =
                    "\"" + std::string(length, 'x') + tail + "\"";
            expectArray("[" + str + "," + str + "]", 2);
            expectArray("[[" + str + "],{\"k\":" + str + "}]", 2);
        }
    }
    const std::string unterminated = "[\"" + std::string(300, 'x');
    EXPECT_EQ(ScanStatus::Malformed, scan_array(unterminated, {}).status);
}

// The depth is limited as by a parser which needs a level for every value:
// containers at the maximum depth must be empty
TEST(ArrayScanTest, DepthLimit) {
    EXPECT_EQ(ScanStatus::Success, scan_array("[[[]]]", {}, 3).status);
    EXPECT_EQ(ScanStatus::Success, scan_array("[[[ ]],[{}]]", {}, 3).status);
    EXPECT_EQ(ScanStatus::TooDeep, scan_array("[[[]]]", {}, 2).status);
    EXPECT_EQ(ScanStatus::TooDeep, scan_array("[[[1]]]", {}, 3).status);
    EXPECT_EQ(ScanStatus::TooDeep, scan_array(R"([[{"a":1}]])", {}, 3).status);
    EXPECT_EQ(ScanStatus::Success, scan_array("[[[1]]]", {}, 4).status);
    EXPECT_EQ(ScanStatus::TooDeep, scan_array("[1]", {}, 1).status);
    EXPECT_EQ(ScanStatus::Success, scan_array("[]", {}, 1).status);
    EXPECT_EQ(ScanStatus::TooDeep, scan_array("[]", {}, 0).status);
    // Brackets in strings don't count
    EXPECT_EQ(ScanStatus::Success,
              scan_array(R"(["[[[[",["{{"]])", {}, 3).status);

    // A non-primitive element is reported once it has been scanned, so a
    // depth error in it takes precedence (as with a parser)
    EXPECT_EQ(ScanStatus::NonPrimitive,
              scan_array("[1,[[2]],3]", "3", 4).status);
    EXPECT_EQ(ScanStatus::TooDeep, scan_array("[1,[[2]],3]", "3", 3).status);
    // ... but not over a match found before it
    EXPECT_EQ(ScanStatus::Found, scan_array("[3,[[2]]]", "3", 2).status);
}

TEST(ArrayScanTest, FindElementDepthLimit) {
    using Subdoc::find_array_element;
    const std::string array = R"([[[1]],{"a":[2]},3])";
    // The first element needs a depth of 4 (its innermost array isn't
    // empty)
    EXPECT_EQ(ScanStatus::TooDeep, find_array_element(array, 2, 3).status);
    const auto result = find_array_element(array, 2, 4);
    ASSERT_EQ(ScanStatus::Found, result.status);
    EXPECT_EQ(array.rfind('3'), result.element_offset);
}

TEST(ArrayScanTest, AllByteValuesAcrossLanes) {
    // Verify that every byte value (0x00..0xFF) at every lane offset (0..63)
    // is classified identically to the structural/string characters it
    // represents, without false positives from SIMD bit-folding.
    for (int byteVal = 0; byteVal < 256; ++byteVal) {
        const char ch = static_cast<char>(byteVal);
        for (size_t lane = 0; lane < 64; ++lane) {
            if (ch != '"' && ch != '\\') {
                // Inside a string, any byte other than '"' and '\\' must not
                // terminate or escape the string.
                std::string str = "\"" + std::string(lane, 'a') +
                                  std::string(1, ch) +
                                  std::string(64 - lane, 'b') + "\"";
                EXPECT_EQ(str.size() - 1, Subdoc::find_string_end(str))
                        << "byte=" << byteVal << " lane=" << lane;

                std::string arr = "[" + str + ",1]";
                const auto scanRes = scan_array(arr, "1");
                EXPECT_EQ(ScanStatus::Found, scanRes.status)
                        << "byte=" << byteVal << " lane=" << lane;
            }

            if (ch != '"' && ch != '\\' && ch != '[' && ch != ']' &&
                ch != '{' && ch != '}' && ch != ',') {
                // Outside a string, non-structural bytes must not be
                // classified as brackets, braces, quotes, or commas.
                std::string arr = "[" + std::string(lane, ' ') + "1" +
                                  std::string(1, ch) + ",2]";
                const auto elemRes = Subdoc::find_array_element(arr, 1);
                ASSERT_EQ(ScanStatus::Found, elemRes.status)
                        << "byte=" << byteVal << " lane=" << lane;
                EXPECT_EQ("2",
                          arr.substr(elemRes.element_offset,
                                     elemRes.element_length))
                        << "byte=" << byteVal << " lane=" << lane;
            }
        }
    }
}

TEST(ArrayScanTest, PrevEscapedIntoFindUnescapedQuote) {
    // Exercise the path where a long string spans across a 64-byte block
    // (block 1, bytes 64..127) that contains no quotes and has a backslash
    // at the very last byte (index 127), carrying prev_escaped = 1 into
    // find_unescaped_quote() at byte 128.
    for (size_t pad = 0; pad < 8; ++pad) {
        // "[" + pad spaces + "\"" places the opening quote at index (1 + pad).
        // Fill with 'x' up to byte 126, put '\\' at byte 127, and '"' at byte
        // 128.
        const size_t prefixLen = 2 + pad;
        const size_t xCount = 127 - prefixLen;
        const std::string doc = "[" + std::string(pad, ' ') + "\"" +
                                std::string(xCount, 'x') + "\\\"still_in_str" +
                                std::string(70, 'y') + "\",42]";
        const auto res = scan_array(doc, "42");
        EXPECT_EQ(ScanStatus::Found, res.status) << "pad=" << pad;
        expectArray(doc, 2);
    }
}

TEST(ArrayScanTest, BackslashRunsAcrossBlocks) {
    // Runs of 1 to 7 backslashes ending at every offset around the first two
    // 64 byte block boundaries, followed by a quote which is escaped if the
    // run has an odd length. Covers runs handled by the bit-parallel path of
    // find_escaped() (1 and 2) and by the slow path (3 or more), runs split
    // across two blocks, and runs ending at the last byte of a block.
    for (size_t runLength = 1; runLength <= 7; ++runLength) {
        for (size_t runEnd = 1; runEnd < 140; ++runEnd) {
            if (runEnd < runLength) {
                continue;
            }
            // The opening quote is at index 0 and the run ends at (and
            // includes) index runEnd
            const std::string body = std::string(runEnd - runLength, 'x') +
                                     std::string(runLength, '\\');
            const bool quoteEscaped = (runLength % 2) == 1;
            const std::string str = "\"" + body + "\"" +
                                    (quoteEscaped ? "tail\"" : "") +
                                    std::string(70, 'y') + "\"";
            const size_t expectedEnd =
                    quoteEscaped ? body.size() + 6 : body.size() + 1;
            EXPECT_EQ(expectedEnd, Subdoc::find_string_end(str))
                    << "runLength=" << runLength << " runEnd=" << runEnd;

            // The same string as an element of an array, which is scanned
            // with classify() rather than classify_string()
            const std::string array =
                    "[" + str.substr(0, expectedEnd + 1) + ",42]";
            EXPECT_EQ(ScanStatus::Found, scan_array(array, "42").status)
                    << "runLength=" << runLength << " runEnd=" << runEnd;
        }
    }
}

TEST(ArrayScanTest, ZeroDepthAndUnclosedWhitespaceContainers) {
    std::string survivors;
    EXPECT_EQ(ScanStatus::TooDeep, Subdoc::scan_container("{}", 0).status);
    EXPECT_EQ(ScanStatus::TooDeep,
              Subdoc::find_array_element("[]", 0, 0).status);
    EXPECT_EQ(ScanStatus::TooDeep,
              Subdoc::find_object_member("{}", "a", 0).status);
    EXPECT_EQ(ScanStatus::TooDeep,
              Subdoc::filter_array("[]", "1", false, survivors, 0).status);

    // Containers with only an opening bracket/brace and whitespace
    EXPECT_EQ(ScanStatus::Malformed, scan_array("[   ", {}).status);
    EXPECT_EQ(ScanStatus::Malformed, Subdoc::scan_container("{   ").status);
    EXPECT_EQ(ScanStatus::Malformed,
              Subdoc::find_array_element("[   ", 0).status);
    EXPECT_EQ(ScanStatus::Malformed,
              Subdoc::find_object_member("{   ", "a", 10).status);
    EXPECT_EQ(ScanStatus::Malformed,
              Subdoc::filter_array("[   ", "1", false, survivors).status);
}

TEST(ArrayScanTest, FindObjectMemberEdgeCases) {
    using Subdoc::find_object_member;
    constexpr size_t depth = 100;

    // Non-string member in object (visitor skips non-quote start), unclosed
    // key, unclosed object, or mismatched bracket
    EXPECT_EQ(ScanStatus::Success,
              find_object_member("{1:2}", "a", depth).status);
    EXPECT_EQ(ScanStatus::Malformed,
              find_object_member("{1:2", "a", depth).status);
    EXPECT_EQ(ScanStatus::Malformed,
              find_object_member("{\"a", "a", depth).status);
    EXPECT_EQ(ScanStatus::Malformed,
              find_object_member(R"({"a":1,  )", "b", depth).status);
    EXPECT_EQ(ScanStatus::Malformed,
              find_object_member(R"({"a":1])", "b", depth).status);

    // Key that shares prefix with `key` and has a non-backslash character at
    // raw[key.size()] cannot unescape to `key`, so scanning continues and
    // finds the exact match at index 1
    const auto nonMatchingPrefix =
            find_object_member(R"({"ab\u0063":1,"a":2})", "a", depth);
    EXPECT_EQ(ScanStatus::Found, nonMatchingPrefix.status);
    EXPECT_EQ(1U, nonMatchingPrefix.found_index);

    // Malformed large container value (> 512 bytes, depth > 1) inside an object
    // member triggers the large-value sub-scan and propagates Malformed
    const std::string malformedLarge =
            R"({"a":[)" + std::string(600, '1') + R"(,"b":1})";
    EXPECT_EQ(ScanStatus::Malformed,
              find_object_member(malformedLarge, "b", depth).status);

    // The requested key is decoded: the path a\"b looks for the key a"b,
    // which a raw key can only match when written with an escape (a\"b).
    // Within a block without backslashes such a key can't match, and the
    // comparison must not read past the end of the buffer (here followed by
    // backslashes, which aren't part of it).
    const std::string exactDoc = R"({"x":1,"aaaa":2})";
    EXPECT_EQ(ScanStatus::Success,
              find_object_member(exactDoc, R"(a"b)", depth).status);
    const std::string paddedWithBackslashes = exactDoc + std::string(64, '\\');
    const std::string_view exactView{paddedWithBackslashes.data(),
                                     exactDoc.size()};
    EXPECT_EQ(ScanStatus::Success,
              find_object_member(exactView, R"(a"b)", depth).status);
    EXPECT_EQ(ScanStatus::Success,
              find_object_member(exactView, "aaab", depth).status);
    auto result = find_object_member(exactView, "aaaa", depth);
    ASSERT_EQ(ScanStatus::Found, result.status);
    EXPECT_EQ(1, result.found_index);
    EXPECT_EQ(ScanStatus::Success,
              find_object_member(
                      R"({"aaaaaaaaaaaaaaaaaaaaaaaa":1})", R"(a"b)", depth)
                      .status);
    // The key written with an escape in the document is left to the caller
    // to decode and compare, as is a key with an escaped backslash for a
    // requested key with a backslash
    result = find_object_member(R"({"x":1,"a\"b":2})", R"(a"b)", depth);
    ASSERT_EQ(ScanStatus::Escaped, result.status);
    EXPECT_EQ(1, result.found_index);
    result = find_object_member(R"({"x":1,"a\\b":2})", R"(a\b)", depth);
    ASSERT_EQ(ScanStatus::Escaped, result.status);
    EXPECT_EQ(1, result.found_index);
}
