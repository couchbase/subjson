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
 * Property based tests which run (a lot of) operations on randomly generated
 * documents, and verify properties which must hold for every one of them.
 * They complement the hand written tests (which verify the exact result of
 * a given operation) by covering combinations of commands, paths and
 * documents nobody thought of writing a test for.
 */

#include "subdoc/match.h"
#include "subdoc/operations.h"
#include "subdoc/validate.h"
#include <JSON_checker.h>
#include <gtest/gtest.h>
#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <optional>
#include <ostream>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using Subdoc::Command;
using Subdoc::Error;
using Subdoc::Match;
using Subdoc::Operation;
using Subdoc::Result;
using Subdoc::Validator;

namespace {

/** Generate a random JSON value (biased towards tricky values) */
void randomValue(std::mt19937& gen, std::string& out, int depth) {
    static const std::vector<std::string_view> primitives = {
            "0",          "-0",      "1",         "-1",
            "12345",      "-987",    "1.5",       "1e5",
            "2E-3",       "true",    "false",     "null",
            R"("")",      R"("s")",  R"("a\"b")", R"("\\")",
            R"("]},[{")", R"("23")", "1234",      "9223372036854775807"};
    // Strings with escape sequences, which the matchers skip without
    // decoding them
    static const std::vector<std::string_view> escapedStrings = {
            R"("\u00e9")", R"("x\u0022\n\/")", R"("\uD83D\uDE00")"};
    const char* ws = gen() % 5 == 0 ? " " : "";
    switch (gen() % (depth > 2 ? 3 : 6)) {
    case 0:
    case 1:
        out.append(primitives[gen() % primitives.size()]);
        return;
    case 2:
        if (gen() % 4 == 0) {
            out.append(escapedStrings[gen() % escapedStrings.size()]);
        } else {
            out.append(primitives[gen() % primitives.size()]);
        }
        return;
    case 3:
    case 4: {
        out.push_back('[');
        out.append(ws);
        const int count = int(gen() % 5);
        for (int ii = 0; ii < count; ++ii) {
            if (ii) {
                out.append(ws).append(",").append(ws);
            }
            randomValue(gen, out, depth + 1);
        }
        out.append(ws);
        out.push_back(']');
        return;
    }
    default: {
        out.push_back('{');
        const int count = int(gen() % 4);
        for (int ii = 0; ii < count; ++ii) {
            if (ii) {
                out.push_back(',');
            }
            out.append("\"k" + std::to_string(ii) + "\":");
            randomValue(gen, out, depth + 1);
        }
        out.push_back('}');
        return;
    }
    }
}

/**
 * Generate a random document with an array "a" and an object "o" (which
 * the paths used by the tests refer to) surrounded by other members
 */
std::string randomDocument(std::mt19937& gen) {
    std::string doc = R"({"pre":)";
    randomValue(gen, doc, 1);
    doc.append(R"(,"a":[)");
    const int count = int(gen() % 6);
    for (int ii = 0; ii < count; ++ii) {
        if (ii) {
            doc.append(gen() % 4 ? "," : " , ");
        }
        randomValue(gen, doc, 1);
    }
    doc.append(R"(],"o":{)");
    const int members = int(gen() % 4);
    for (int ii = 0; ii < members; ++ii) {
        if (ii) {
            doc.push_back(',');
        }
        doc.append("\"k" + std::to_string(ii) + "\":");
        randomValue(gen, doc, 1);
    }
    doc.append(R"(},"post":1})");
    return doc;
}

/** The outcome of an operation */
struct Outcome {
    Error status;
    /** The new document (for successful mutations) */
    std::string newdoc;
    /** The match (for successful operations) */
    std::string match;

    bool operator==(const Outcome& other) const {
        return status == other.status && newdoc == other.newdoc &&
               match == other.match;
    }
};

std::ostream& operator<<(std::ostream& os, const Outcome& outcome) {
    os << outcome.status.description();
    if (outcome.status.success()) {
        os << " newdoc: " << outcome.newdoc << " match: " << outcome.match;
    }
    return os;
}

Outcome execute(const std::string& doc,
                uint8_t command,
                const std::string& path,
                std::string_view value) {
    Operation op;
    Result result;
    op.set_doc(doc);
    if (!value.empty()) {
        op.set_value(value.data(), value.size());
    }
    op.set_code(command);
    op.set_result_buf(&result);
    Outcome outcome{op.op_exec(path), {}, {}};
    if (outcome.status.success()) {
        for (const auto& loc : result.newdoc()) {
            outcome.newdoc.append(loc.at, loc.length);
        }
        if (result.matchloc().at) {
            outcome.match.assign(result.matchloc().at,
                                 result.matchloc().length);
        }
    }
    return outcome;
}

/** Paths into the documents created by randomDocument() */
const std::vector<std::string> paths = {
        "",         "a",        "a[0]",      "a[1]",     "a[2]",
        "a[5]",     "a[-1]",    "a[-1][-1]", "a[-1][0]", "a[0][0]",
        "a[1][-1]", "a[-1].k0", "a[-1].k1",  "a[1].k0",  "a[-1].new",
        "a[1].new", "o",        "o.k0",      "o.k1",     "o.k2",
        "o.new",    "o.k0[-1]", "o.k0[0]",   "o.k1.k0",  "o.k1[-1].k0",
        "pre",      "post",     "new",       "new.deep", "pre[-1]"};

/** A command and the value to use with it */
struct Request {
    uint8_t command;
    std::string_view value;
};

/** Mutations to run on the documents */
const std::vector<Request> mutations = {
        {Command::DICT_ADD, "1"},
        {Command::DICT_ADD_P, R"({"x":[1]})"},
        {Command::DICT_UPSERT, R"("s")"},
        {Command::DICT_UPSERT_P, "[1,2]"},
        {Command::REPLACE, "null"},
        {Command::REPLACE, R"({"x":1})"},
        {Command::REMOVE, {}},
        {Command::ARRAY_APPEND, "1"},
        {Command::ARRAY_APPEND, "1,[2],3"},
        {Command::ARRAY_APPEND_P, R"({"x":1})"},
        {Command::ARRAY_PREPEND, "1"},
        {Command::ARRAY_PREPEND_P, R"("s",2)"},
        {Command::ARRAY_INSERT, "1"},
        {Command::ARRAY_INSERT, "[1],2"},
        {Command::ARRAY_ADD_UNIQUE, "1"},
        {Command::ARRAY_ADD_UNIQUE_P, R"("s")"},
        {Command::ARRAY_REMOVE_FIRST, "1"},
        {Command::ARRAY_REMOVE_ALL, "null"},
        {Command::COUNTER, "1"},
        {Command::COUNTER_P, "-5"},
};

/** Non-mutating commands */
const std::vector<Request> lookups = {
        {Command::GET, {}},
        {Command::EXISTS, {}},
        {Command::GET_COUNT, {}},
        {Command::ARRAY_INDEX_OF, "1"},
        {Command::ARRAY_INDEX_OF, R"("s")"},
};

/** The number of random documents each test runs operations on */
constexpr int NumDocuments = 2000;

/**
 * Get the elements of the array at the given path (as their JSON text)
 * by looking up each of them by index, or nullopt if the path isn't an
 * array.
 */
std::optional<std::vector<std::string>> getElements(const std::string& doc,
                                                    const std::string& path) {
    const auto count = execute(doc, Command::GET_COUNT, path, {});
    if (!count.status.success() ||
        execute(doc, Command::GET, path, {}).match.front() != '[') {
        return std::nullopt;
    }
    std::vector<std::string> elements;
    for (size_t ii = 0; ii < std::stoul(count.match); ++ii) {
        const auto element = execute(
                doc, Command::GET, path + "[" + std::to_string(ii) + "]", {});
        if (!element.status.success()) {
            return std::nullopt;
        }
        elements.emplace_back(element.match);
    }
    return elements;
}

/**
 * Replace each negative index ([-1]) in the path with the index of the
 * last element of the array it refers to, or nullopt if that can't be
 * determined (because the array is empty or doesn't exist)
 */
std::optional<std::string> resolveNegativeIndexes(const std::string& doc,
                                                  std::string path) {
    for (auto pos = path.find("[-1]"); pos != std::string::npos;
         pos = path.find("[-1]")) {
        const auto count =
                execute(doc, Command::GET_COUNT, path.substr(0, pos), {});
        if (!count.status.success() || count.match == "0") {
            return std::nullopt;
        }
        path.replace(pos,
                     4,
                     "[" + std::to_string(std::stoul(count.match) - 1) + "]");
    }
    return path;
}

/** Is the element the JSON text of a primitive? */
bool isPrimitive(const std::string& element) {
    return element.front() != '[' && element.front() != '{';
}

/**
 * Every successful mutation must result in a valid JSON document; whatever
 * the document, path and value are. The documents are checked with a strict
 * JSON validator, as jsonsl accepts some invalid JSON.
 */
TEST(InvariantTest, MutationsProduceValidJson) {
    std::mt19937 gen(0x5eed);
    JSON_checker::Validator checker;
    size_t succeeded = 0;
    for (int iteration = 0; iteration < NumDocuments; ++iteration) {
        const auto doc = randomDocument(gen);
        ASSERT_TRUE(checker.validate(doc)) << doc;
        for (const auto& path : paths) {
            for (const auto& request : mutations) {
                const auto outcome =
                        execute(doc, request.command, path, request.value);
                if (!outcome.status.success()) {
                    continue;
                }
                ++succeeded;
                ASSERT_TRUE(checker.validate(outcome.newdoc))
                        << "Command: " << int(request.command)
                        << " path: " << path << " value: " << request.value
                        << "\ndoc:    " << doc
                        << "\nnewdoc: " << outcome.newdoc;
            }
        }
    }
    // Make sure the test actually exercised a decent number of mutations
    EXPECT_LT(NumDocuments * 50, succeeded);
}

/**
 * A path with a negative index must behave exactly like the same path where
 * the negative index is replaced by the index of the last element in the
 * array.
 */
TEST(InvariantTest, NegativeIndexMatchesPositiveIndex) {
    std::mt19937 gen(0x1dea);
    auto requests = mutations;
    requests.insert(requests.end(), lookups.begin(), lookups.end());
    size_t compared = 0;
    for (int iteration = 0; iteration < NumDocuments; ++iteration) {
        const auto doc = randomDocument(gen);
        for (const auto& path : paths) {
            if (path.find("[-1]") == std::string::npos) {
                continue;
            }
            const auto positive = resolveNegativeIndexes(doc, path);
            if (!positive) {
                continue;
            }
            for (const auto& request : requests) {
                if (request.command == Command::ARRAY_INSERT &&
                    path.ends_with("[-1]")) {
                    // Inserting at a negative index is not supported
                    continue;
                }
                ++compared;
                ASSERT_EQ(
                        execute(doc, request.command, *positive, request.value),
                        execute(doc, request.command, path, request.value))
                        << "Command: " << static_cast<int>(request.command)
                        << " path: " << path << " (" << *positive
                        << ") value: " << request.value << "\ndoc: " << doc;
            }
        }
    }
    EXPECT_LT(NumDocuments * 20, compared);
}

/**
 * Pick values to search for in an array: each of its elements, and some
 * values which are (most likely) not in it.
 */
std::vector<std::string> valuesToSearchFor(
        const std::vector<std::string>& elements) {
    std::vector<std::string> values = elements;
    for (const auto* value :
         {"1", "1234", R"("23")", R"("s")", "null", "1.5"}) {
        values.emplace_back(value);
    }
    return values;
}

/** Array paths into the documents created by randomDocument() */
const std::vector<std::string> arrayPaths = {
        "a", "a[0]", "a[1]", "a[-1]", "a[-1][-1]", "o.k0", "o.k1", "o.k0[-1]"};

/**
 * ARRAY_ADD_UNIQUE must succeed if (and only if) the value isn't one of
 * the elements in the array (compared as raw JSON text). The elements are
 * inspected in order: it fails with DOC_EEXISTS as soon as the value is
 * found, or with PATH_MISMATCH if an array or object is found before that
 * (uniqueness can't be determined for non-primitives).
 */
TEST(InvariantTest, ArrayAddUniqueMatchesReference) {
    std::mt19937 gen(0xadd);
    size_t compared = 0;
    for (int iteration = 0; iteration < NumDocuments; ++iteration) {
        const auto doc = randomDocument(gen);
        for (const auto& path : arrayPaths) {
            const auto elements = getElements(doc, path);
            if (!elements) {
                continue;
            }
            for (const auto& value : valuesToSearchFor(*elements)) {
                if (!isPrimitive(value)) {
                    continue;
                }
                ++compared;
                const auto outcome =
                        execute(doc, Command::ARRAY_ADD_UNIQUE, path, value);
                Error expected = Error::SUCCESS;
                for (const auto& element : *elements) {
                    if (!isPrimitive(element)) {
                        expected = Error::PATH_MISMATCH;
                        break;
                    }
                    if (element == value) {
                        expected = Error::DOC_EEXISTS;
                        break;
                    }
                }
                ASSERT_EQ(expected, outcome.status)
                        << "path: " << path << " value: " << value
                        << "\ndoc: " << doc;
                if (outcome.status.success()) {
                    auto expectedElements = *elements;
                    expectedElements.emplace_back(value);
                    ASSERT_EQ(expectedElements,
                              getElements(outcome.newdoc, path))
                            << "path: " << path << " value: " << value
                            << "\ndoc: " << doc;
                }
            }
        }
    }
    EXPECT_LT(NumDocuments, compared);
}

/**
 * ARRAY_INDEX_OF must return the index of the first element equal to the
 * value (compared as raw JSON text), inspecting the elements in order like
 * ARRAY_ADD_UNIQUE: it fails with PATH_MISMATCH if an array or object is
 * found before the value, and with VALUE_ENOENT if the value isn't found.
 */
TEST(InvariantTest, ArrayIndexOfMatchesReference) {
    std::mt19937 gen(0x1de);
    size_t compared = 0;
    for (int iteration = 0; iteration < NumDocuments; ++iteration) {
        const auto doc = randomDocument(gen);
        for (const auto& path : arrayPaths) {
            const auto elements = getElements(doc, path);
            if (!elements) {
                continue;
            }
            for (const auto& value : valuesToSearchFor(*elements)) {
                if (!isPrimitive(value)) {
                    continue;
                }
                ++compared;
                Error expected = Error::VALUE_ENOENT;
                std::string index;
                for (size_t ii = 0; ii < elements->size(); ++ii) {
                    if (!isPrimitive((*elements)[ii])) {
                        expected = Error::PATH_MISMATCH;
                        break;
                    }
                    if ((*elements)[ii] == value) {
                        expected = Error::SUCCESS;
                        index = std::to_string(ii);
                        break;
                    }
                }
                const auto outcome =
                        execute(doc, Command::ARRAY_INDEX_OF, path, value);
                ASSERT_EQ(expected, outcome.status)
                        << "path: " << path << " value: " << value
                        << "\ndoc: " << doc;
                if (outcome.status.success()) {
                    ASSERT_EQ(index, outcome.match)
                            << "path: " << path << " value: " << value
                            << "\ndoc: " << doc;
                }
            }
        }
    }
    EXPECT_LT(NumDocuments, compared);
}

/**
 * ARRAY_REMOVE_FIRST / ARRAY_REMOVE_ALL must remove the first / all
 * elements equal to the value (compared as raw JSON text), and fail if
 * there are none or if the array contains a non-primitive.
 */
TEST(InvariantTest, ArrayRemoveValueMatchesReference) {
    std::mt19937 gen(0xdead);
    size_t compared = 0;
    for (int iteration = 0; iteration < NumDocuments; ++iteration) {
        const auto doc = randomDocument(gen);
        for (const auto& path : arrayPaths) {
            const auto elements = getElements(doc, path);
            if (!elements) {
                continue;
            }
            const bool primitives = std::ranges::all_of(*elements, isPrimitive);
            for (const auto& value : valuesToSearchFor(*elements)) {
                if (!isPrimitive(value)) {
                    continue;
                }
                for (const bool all : {false, true}) {
                    ++compared;
                    std::vector<std::string> expectedElements;
                    bool removed = false;
                    for (const auto& element : *elements) {
                        if (element == value && (all || !removed)) {
                            removed = true;
                        } else {
                            expectedElements.emplace_back(element);
                        }
                    }
                    Error expected = Error::SUCCESS;
                    if (!primitives) {
                        expected = Error::PATH_MISMATCH;
                    } else if (!removed) {
                        expected = Error::VALUE_ENOENT;
                    }
                    const auto outcome =
                            execute(doc,
                                    all ? Command::ARRAY_REMOVE_ALL
                                        : Command::ARRAY_REMOVE_FIRST,
                                    path,
                                    value);
                    ASSERT_EQ(expected, outcome.status)
                            << "path: " << path << " value: " << value
                            << " all: " << all << "\ndoc: " << doc;
                    if (outcome.status.success()) {
                        ASSERT_EQ(expectedElements,
                                  getElements(outcome.newdoc, path))
                                << "path: " << path << " value: " << value
                                << " all: " << all << "\ndoc: " << doc;
                    }
                }
            }
        }
    }
    EXPECT_LT(NumDocuments, compared);
}

/**
 * Verify that `Match::exec_match()` with `try_direct_match()` enabled produces
 * identical `Match` output fields to the `jsonsl`-only path across random
 * documents, paths (positive/negative indices, existing/missing keys, escaped
 * keys), search options (`GET_MATCH_ONLY`, `GET_FOLLOWING_SIBLINGS`,
 * `ensure_unique`, `match_value`), depth limits, and malformed/trailing-data
 * inputs.
 */
TEST(InvariantTest, DirectMatchMatchesJsonsl) {
    uint32_t seed = 0xc0ffee;
    if (const char* env_seed = std::getenv("SUBJSON_TEST_SEED")) {
        seed = static_cast<uint32_t>(std::strtoul(env_seed, nullptr, 0));
    }
    int num_iterations = 2000;
    if (const char* env_iters = std::getenv("SUBJSON_TEST_ITERS")) {
        const std::string_view iters{env_iters};
        std::from_chars(
                iters.data(), iters.data() + iters.size(), num_iterations);
    }
    std::mt19937 gen(seed);

    std::vector<std::string> testPaths = paths;
    testPaths.insert(testPaths.end(),
                     {R"(o.k\u0030)",
                      R"(o.a\"b)",
                      R"(k\u0030)",
                      R"(k0)",
                      R"(a\"b)",
                      R"(a\\b)",
                      R"(a\u0022b)",
                      "[0]",
                      "[-1]",
                      "[0][-1]",
                      "[-1][0]"});

    enum class Mode {
        MatchOnly,
        FollowingSiblings,
        EnsureUnique1,
        EnsureUniqueStr,
        RemoveFirst1,
        RemoveAll1,
    };
    const std::vector<Mode> modes = {
            Mode::MatchOnly,
            Mode::FollowingSiblings,
            Mode::EnsureUnique1,
            Mode::EnsureUniqueStr,
            Mode::RemoveFirst1,
            Mode::RemoveAll1,
    };

    jsonsl_t jsn = Match::jsn_alloc();
    for (int iteration = 0; iteration < num_iterations; ++iteration) {
        std::string doc = randomDocument(gen);
        // Occasionally inject escaped keys (looked up by the root level
        // paths with escapes above), root arrays, leading/trailing
        // whitespace, or trailing garbage after root
        switch (iteration % 6) {
        case 1:
            doc = " [ " + doc + " , [1, 2, 3] , {\"k0\": 1} ] ";
            break;
        case 2:
            doc.insert(1,
                       R"("a\"b":42,"k\u0030":[1,2],"a\\b":7,"a\u0022b":8,)");
            break;
        case 3:
            doc += " trailing";
            break;
        case 4:
            if (doc.size() > 5) {
                doc.resize(doc.size() - 2);
            }
            break;
        default:
            break;
        }

        const unsigned origLevelsMax = jsn->levels_max;

        for (const auto& pathStr : testPaths) {
            Subdoc::Path pth;
            if (pth.parse(pathStr.data(), pathStr.size()) != 0) {
                continue;
            }
            // In the public API, levels_max is always Limits::PARSER_DEPTH,
            // which is more than the size of any path. Also test the depth
            // limits around the size of the path (from one level below it
            // to two levels above it), where try_direct_match() must defer
            // to jsonsl when levels_max <= pth.size().
            if (iteration % 5 == 0) {
                const size_t limit =
                        std::max(size_t{1}, pth.size() + (iteration % 4) - 1);
                jsn->levels_max = static_cast<unsigned>(
                        std::min(limit, size_t{origLevelsMax}));
            } else {
                jsn->levels_max = origLevelsMax;
            }

            for (const Mode mode : modes) {
                auto configure = [&](Match& match, std::string& filtered) {
                    match.clear();
                    switch (mode) {
                    case Mode::MatchOnly:
                        match.extra_options = Match::GET_MATCH_ONLY;
                        break;
                    case Mode::FollowingSiblings:
                        match.extra_options = Match::GET_FOLLOWING_SIBLINGS;
                        break;
                    case Mode::EnsureUnique1:
                        match.ensure_unique = Subdoc::Loc("1", 1);
                        break;
                    case Mode::EnsureUniqueStr:
                        match.ensure_unique = Subdoc::Loc(R"("s")", 3);
                        break;
                    case Mode::RemoveFirst1:
                        match.match_value = Subdoc::Loc("1", 1);
                        match.remove_all_matches = false;
                        match.filtered_buf = &filtered;
                        break;
                    case Mode::RemoveAll1:
                        match.match_value = Subdoc::Loc("1", 1);
                        match.remove_all_matches = true;
                        match.filtered_buf = &filtered;
                        break;
                    }
                };

                Match directMatch;
                std::string directFiltered;
                configure(directMatch, directFiltered);
                directMatch.enable_direct_match = true;
                const int rvDirect = directMatch.exec_match(
                        doc.data(), doc.size(), &pth, jsn);

                Match jsonslMatch;
                std::string jsonslFiltered;
                configure(jsonslMatch, jsonslFiltered);
                jsonslMatch.enable_direct_match = false;
                const int rvJsonsl = jsonslMatch.exec_match(
                        doc.data(), doc.size(), &pth, jsn);

                auto ctxMsg = [&]() {
                    return "seed=" + std::to_string(seed) +
                           " iter=" + std::to_string(iteration) +
                           " levels_max=" + std::to_string(jsn->levels_max) +
                           " mode=" + std::to_string(static_cast<int>(mode)) +
                           " path=\"" + pathStr + "\"\ndoc=" + doc;
                };

                ASSERT_EQ(rvJsonsl, rvDirect) << ctxMsg();
                ASSERT_EQ(jsonslMatch.status == JSONSL_ERROR_SUCCESS,
                          directMatch.status == JSONSL_ERROR_SUCCESS)
                        << "jsonsl status=" << jsonslMatch.status
                        << " direct status=" << directMatch.status << "\n"
                        << ctxMsg();
                if (jsonslMatch.status != JSONSL_ERROR_SUCCESS) {
                    ASSERT_EQ(jsonslMatch.status, directMatch.status)
                            << "jsonsl status=" << jsonslMatch.status
                            << " direct status=" << directMatch.status << "\n"
                            << ctxMsg();
                    continue;
                }

                ASSERT_EQ(jsonslMatch.matchres, directMatch.matchres)
                        << ctxMsg();
                if (jsonslMatch.matchres == JSONSL_MATCH_TYPE_MISMATCH) {
                    continue;
                }

                ASSERT_EQ(jsonslMatch.unique_item_found,
                          directMatch.unique_item_found)
                        << ctxMsg();
                if (jsonslMatch.unique_item_found) {
                    ASSERT_EQ(jsonslMatch.type, directMatch.type) << ctxMsg();
                    ASSERT_EQ(jsonslMatch.unique_item_position,
                              directMatch.unique_item_position)
                            << ctxMsg();
                    continue;
                }

                ASSERT_EQ(jsonslMatch.immediate_parent_found,
                          directMatch.immediate_parent_found)
                        << ctxMsg();

                if (jsonslMatch.matchres == JSONSL_MATCH_COMPLETE) {
                    ASSERT_EQ(jsonslMatch.type, directMatch.type) << ctxMsg();
                    ASSERT_EQ(jsonslMatch.sflags, directMatch.sflags)
                            << ctxMsg();
                    ASSERT_EQ(jsonslMatch.match_level, directMatch.match_level)
                            << ctxMsg();
                    ASSERT_EQ(jsonslMatch.position, directMatch.position)
                            << ctxMsg();
                    ASSERT_EQ(jsonslMatch.num_siblings,
                              directMatch.num_siblings)
                            << ctxMsg();
                    // `num_children` is only defined for containers (`LIST` and
                    // `OBJECT`); for `JSONSL_T_SPECIAL`, `jsonsl` reuses
                    // `state->nelem` internally for `JSONSL_NUMERIC_VALUE`.
                    if (jsonslMatch.type == JSONSL_T_LIST ||
                        jsonslMatch.type == JSONSL_T_OBJECT) {
                        ASSERT_EQ(jsonslMatch.num_children,
                                  directMatch.num_children)
                                << ctxMsg();
                    }
                    ASSERT_EQ(jsonslMatch.value_removed,
                              directMatch.value_removed)
                            << ctxMsg();
                    ASSERT_EQ(jsonslFiltered, directFiltered) << ctxMsg();
                    ASSERT_EQ(jsonslMatch.loc_deepest.to_view(),
                              directMatch.loc_deepest.to_view())
                            << ctxMsg();
                    ASSERT_EQ(jsonslMatch.loc_key.to_view(),
                              directMatch.loc_key.to_view())
                            << ctxMsg();
                } else if (jsonslMatch.immediate_parent_found) {
                    ASSERT_EQ(jsonslMatch.type, directMatch.type) << ctxMsg();
                    ASSERT_EQ(jsonslMatch.match_level, directMatch.match_level)
                            << ctxMsg();
                    ASSERT_EQ(jsonslMatch.num_siblings,
                              directMatch.num_siblings)
                            << ctxMsg();
                    ASSERT_EQ(jsonslMatch.loc_deepest.to_view(),
                              directMatch.loc_deepest.to_view())
                            << ctxMsg();
                } else {
                    // Match not complete and immediate parent not found
                    // (e.g. intermediate missing component for DICT_ADD_P /
                    // MKDIR_P)
                    ASSERT_EQ(jsonslMatch.type, directMatch.type) << ctxMsg();
                    ASSERT_EQ(jsonslMatch.match_level, directMatch.match_level)
                            << ctxMsg();
                    ASSERT_EQ(jsonslMatch.loc_deepest.to_view(),
                              directMatch.loc_deepest.to_view())
                            << ctxMsg();
                }
            }
        }
        jsn->levels_max = origLevelsMax;
    }
    Match::jsn_free(jsn);
}

} // namespace
