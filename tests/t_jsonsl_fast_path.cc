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
 * Differential test of the token fast path of jsonsl_feed() against its
 * main loop. The fast path replicates the main loop's handling of the
 * tokens in arrays and objects no callbacks are invoked for, and must leave
 * the parser in exactly the state the main loop would have: this parses
 * random (valid and invalid) documents with the fast path disabled and
 * enabled, and compares the callbacks, errors, parser fields and the whole
 * stack after every call to jsonsl_feed().
 */

#define INCLUDE_JSONSL_SRC
#include "subdoc/jsonsl_header.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using namespace std::string_view_literals;

namespace {

/** The number of random documents to parse */
constexpr size_t NumDocuments = 5000;

/** Markers for the kinds of records in a trace */
enum class Record : uint64_t { Callback = 1000, Error, State, Stack };

/** A record of everything observable while parsing a document */
struct Trace {
    std::vector<uint64_t> values;
    /** Set ignore_callback in the push callback for some values */
    bool ignoreSome = false;
    bool errored = false;

    void add(uint64_t value) {
        values.push_back(value);
    }

    void add(Record record) {
        values.push_back(static_cast<uint64_t>(record));
    }
};

void actionCallback(jsonsl_t jsn,
                    jsonsl_action_t action,
                    jsonsl_state_st* state,
                    const jsonsl_char_t* at) {
    auto& trace = *static_cast<Trace*>(jsn->data);
    trace.add(Record::Callback);
    trace.add(action);
    trace.add(state->type);
    trace.add(state->level);
    trace.add(jsn->pos);
    trace.add(state->pos_begin);
    if (action == JSONSL_ACTION_POP) {
        trace.add(state->pos_cur);
        trace.add(state->nescapes);
    }
    trace.add(state->nelem);
    trace.add(state->special_flags);
    trace.add(static_cast<uint8_t>(*at));
    trace.add(jsn->level);
    trace.add(jsn->expecting);
    trace.add(jsn->tok_last);
    trace.add(jsn->can_insert);
    trace.add(jsn->in_escape);
    trace.add(jsn->uescape_digits);
    if (trace.ignoreSome && action == JSONSL_ACTION_PUSH &&
        state->pos_begin % 3 == 0) {
        state->ignore_callback = 1;
    }
}

int errorCallback(jsonsl_t jsn,
                  jsonsl_error_t error,
                  jsonsl_state_st* state,
                  jsonsl_char_t* at) {
    auto& trace = *static_cast<Trace*>(jsn->data);
    trace.errored = true;
    trace.add(Record::Error);
    trace.add(error);
    trace.add(jsn->pos);
    trace.add(state ? state->level : 99);
    trace.add(at ? static_cast<uint8_t>(*at) : 999);
    return 0;
}

/** Record the parser's fields and the whole stack (also popped entries) */
void addState(jsonsl_t jsn, Trace& trace) {
    trace.add(Record::State);
    trace.add(jsn->level);
    trace.add(jsn->pos);
    trace.add(jsn->expecting);
    trace.add(jsn->tok_last);
    trace.add(jsn->can_insert);
    trace.add(jsn->in_escape);
    trace.add(jsn->uescape_digits);
    for (unsigned int ii = 0; ii < jsn->levels_max; ++ii) {
        const auto& state = jsn->stack[ii];
        trace.add(Record::Stack);
        trace.add(state.type);
        trace.add(state.special_flags);
        trace.add(state.pos_begin);
        trace.add(state.pos_cur);
        trace.add(state.level);
        trace.add(state.nelem);
        trace.add(state.ignore_callback);
        trace.add(state.nescapes);
    }
}

/**
 * Add a trailing comma after the last element of every non-empty array and
 * object in the document (at any depth), skipping over strings.
 */
std::string addTrailingCommas(const std::string& doc) {
    std::string out;
    out.reserve(doc.size() * 2);
    bool inString = false;
    bool escaped = false;
    for (const char ch : doc) {
        if (inString) {
            if (escaped) {
                escaped = false;
            } else if (ch == '\\') {
                escaped = true;
            } else if (ch == '"') {
                inString = false;
            }
        } else if (ch == '"') {
            inString = true;
        } else if (ch == ']' || ch == '}') {
            const auto last = out.find_last_not_of(" \t\n\r");
            if (last != std::string::npos && out[last] != '[' &&
                out[last] != '{') {
                out.insert(last + 1, ",");
            }
        }
        out.push_back(ch);
    }
    return out;
}

/** Generator of random JSON documents, some of them mutated to be invalid */
class DocumentGenerator {
public:
    std::string document() {
        std::string doc = whitespace();
        const bool object = pick(2);
        doc.push_back(object ? '{' : '[');
        const size_t members = pick(8);
        for (size_t ii = 0; ii < members; ++ii) {
            if (ii) {
                doc.append(whitespace() + "," + whitespace());
            }
            if (object) {
                string(doc);
                doc.append(whitespace() + ":" + whitespace());
            }
            value(doc, 1);
        }
        doc.append(whitespace());
        doc.push_back(object ? '}' : ']');
        doc.append(whitespace());
        if (pick(4)) {
            mutate(doc);
        }
        return doc;
    }

    /**
     * The positions to split the document at when feeding it: whole, in
     * random chunks, and (for some documents) one byte at a time.
     */
    std::vector<std::vector<size_t>> splits(size_t size, size_t index) {
        std::vector<std::vector<size_t>> ret;
        ret.push_back({size});
        std::vector<size_t> chunks;
        for (size_t pos = 0; pos < size;) {
            pos = std::min(size, pos + 1 + pick(17));
            chunks.push_back(pos);
        }
        ret.push_back(chunks);
        if (index % 8 == 0) {
            std::vector<size_t> bytes;
            for (size_t pos = 1; pos <= size; ++pos) {
                bytes.push_back(pos);
            }
            ret.push_back(bytes);
        }
        return ret;
    }

private:
    std::string whitespace() {
        static const std::array<const char*, 9> choices = {
                "", "", "", " ", "\n", "  ", "\t", "\r\n  ", "\n        "};
        return choices[pick(choices.size())];
    }

    void string(std::string& out) {
        out.push_back('"');
        const size_t length = pick(4) == 0 ? pick(200) : pick(12);
        for (size_t ii = 0; ii < length; ++ii) {
            switch (pick(20)) {
            case 0:
                out.append(R"(\")");
                break;
            case 1:
                out.append(R"(\\)");
                break;
            case 2:
                out.append(R"(\n)");
                break;
            case 3:
                out.append(R"(\u00e9)");
                break;
            case 4:
                out.append("\xc3\xa9");
                break;
            case 5:
                out.push_back("{}[]:,"[pick(6)]);
                break;
            case 6: {
                static const std::array<const char*, 5> otherEscapes = {
                        R"(\/)", R"(\b)", R"(\f)", R"(\r)", R"(\t)"};
                out.append(otherEscapes[pick(otherEscapes.size())]);
                break;
            }
            default:
                out.push_back(static_cast<char>('a' + pick(26)));
                break;
            }
        }
        out.push_back('"');
    }

    void digits(std::string& out, size_t count) {
        for (size_t ii = 0; ii < count; ++ii) {
            out.push_back(static_cast<char>('0' + pick(10)));
        }
    }

    void number(std::string& out) {
        if (pick(3) == 0) {
            out.push_back('-');
        }
        if (pick(5) == 0) {
            out.push_back('0');
        } else {
            out.push_back(static_cast<char>('1' + pick(9)));
            digits(out, pick(4) == 0 ? pick(25) : pick(5));
        }
        if (pick(3) == 0) {
            out.push_back('.');
            digits(out, 1 + pick(6));
        }
        if (pick(4) == 0) {
            out.push_back("eE"[pick(2)]);
            if (pick(2)) {
                out.push_back("+-"[pick(2)]);
            }
            digits(out, 1 + pick(3));
        }
    }

    void value(std::string& out, int depth) {
        switch (pick(depth > 6 ? 5 : 7)) {
        case 0:
            string(out);
            break;
        case 1:
        case 2:
            number(out);
            break;
        case 3: {
            static const std::array<const char*, 3> literals = {
                    "true", "false", "null"};
            out.append(literals[pick(literals.size())]);
            break;
        }
        case 4:
            out.append(pick(2) ? "[]" : "{}");
            break;
        case 5: {
            out.push_back('[');
            const size_t elements = pick(6);
            for (size_t ii = 0; ii < elements; ++ii) {
                if (ii) {
                    out.append(whitespace() + "," + whitespace());
                }
                value(out, depth + 1);
            }
            out.append(whitespace() + "]");
            break;
        }
        default: {
            out.push_back('{');
            const size_t members = pick(6);
            for (size_t ii = 0; ii < members; ++ii) {
                if (ii) {
                    out.append(whitespace() + "," + whitespace());
                }
                out.append(whitespace());
                string(out);
                out.append(whitespace() + ":" + whitespace());
                value(out, depth + 1);
            }
            out.append(whitespace() + "}");
            break;
        }
        }
    }

    /** Replace, insert or remove a few characters, or truncate */
    void mutate(std::string& doc) {
        // Including the NUL character
        static constexpr auto alphabet =
                "{}[]:,\"\\ \t\n\r0123456789-+.eEtrufalsn\x01\x1f\x7f\x00xu/"sv;
        const size_t count = 1 + pick(3);
        for (size_t ii = 0; ii < count && !doc.empty(); ++ii) {
            const size_t pos = pick(doc.size());
            switch (pick(4)) {
            case 0:
                doc[pos] = alphabet[pick(alphabet.size())];
                break;
            case 1:
                doc.insert(doc.begin() + pos, alphabet[pick(alphabet.size())]);
                break;
            case 2:
                doc.erase(pos, 1);
                break;
            default:
                doc.resize(pos);
                break;
            }
        }
    }

    /** A random number in [0, bound) */
    size_t pick(size_t bound) {
        return static_cast<size_t>(random() % bound);
    }

    std::mt19937_64 random{0x5eed};
};

class JsonslFastPathTest : public ::testing::Test {
protected:
    void SetUp() override {
        jsn = jsonsl_new(24);
    }

    void TearDown() override {
        jsonsl_destroy(jsn);
    }

    /**
     * Parse the document fed in chunks ending at the given positions, and
     * return everything observable while doing so.
     */
    std::vector<uint64_t> parse(const std::string& doc,
                                const std::vector<size_t>& splits,
                                size_t callbackLevels,
                                bool ignoreSome,
                                bool fastPath,
                                bool allowTrailingComma = false,
                                bool uescapeCallbacks = false) {
        Trace trace;
        trace.ignoreSome = ignoreSome;
        jsonsl_reset(jsn);
        jsonsl_enable_all_callbacks(jsn);
        jsn->action_callback = actionCallback;
        jsn->error_callback = errorCallback;
        jsn->max_callback_level = callbackLevels;
        jsn->options.disable_token_fast_path = !fastPath;
        jsn->options.allow_trailing_comma = allowTrailingComma ? 1 : 0;
        jsn->return_UESCAPE = uescapeCallbacks ? 1 : 0;
        jsn->call_UESCAPE = uescapeCallbacks ? 1 : 0;
        jsn->data = &trace;
        size_t prev = 0;
        for (const auto split : splits) {
            // Feed each chunk from its own buffer so that reading beyond
            // the end of a chunk is detected by ASan
            const std::vector<char> chunk(doc.begin() + prev,
                                          doc.begin() + split);
            size_t chunk_fed = 0;
            while (chunk_fed < chunk.size() && !jsn->stopfl && !trace.errored) {
                const size_t prev_pos = jsn->pos;
                jsonsl_feed(jsn,
                            chunk.data() + chunk_fed,
                            chunk.size() - chunk_fed);
                chunk_fed += (jsn->pos - prev_pos);
                if (uescapeCallbacks && chunk_fed < chunk.size() &&
                    !jsn->stopfl && !trace.errored) {
                    trace.add(jsn->pos);
                }
                if (jsn->pos == prev_pos) {
                    break;
                }
            }
            addState(jsn, trace);
            prev = split;
            if (jsn->stopfl || trace.errored) {
                break;
            }
        }
        lastErrored = trace.errored;
        return trace.values;
    }

    jsonsl_t jsn = nullptr;
    /** Set if the error callback was invoked by the last parse() */
    bool lastErrored = false;
};

TEST_F(JsonslFastPathTest, SameAsMainLoop) {
    DocumentGenerator generator;
    for (size_t index = 0; index < NumDocuments; ++index) {
        const auto doc = generator.document();
        for (const auto& splits : generator.splits(doc.size(), index)) {
            // Callbacks for all values, for the top two or three levels
            // (as when matching or validating), and none
            for (const size_t levels : {64, 3, 2, 0}) {
                for (const bool ignoreSome : {false, true}) {
                    const auto expected =
                            parse(doc, splits, levels, ignoreSome, false);
                    const auto actual =
                            parse(doc, splits, levels, ignoreSome, true);
                    if (expected != actual) {
                        const auto mismatch =
                                std::ranges::mismatch(expected, actual);
                        FAIL() << "document #" << index << ": " << doc
                               << "\nchunks: " << splits.size()
                               << " callback levels: " << levels
                               << " ignore some: " << ignoreSome
                               << "\nthe traces differ from value #"
                               << (mismatch.in1 - expected.begin());
                    }
                }
            }
        }
    }
}

/**
 * The validation the fast path must do like the main loop, for each rule a
 * valid document and invalid ones (the random documents only break these
 * rules by chance, through their mutations).
 */
TEST_F(JsonslFastPathTest, SameValidationAsMainLoop) {
    struct Case {
        std::string_view doc;
        bool valid;
    };
    const std::vector<Case> cases = {
            // Numbers: a leading zero (also after a minus sign) can't be
            // followed by digits, there is at most one fraction (before the
            // exponent), and a fraction or exponent needs a digit
            {"[0, -0, 0.5, -0.5e-5, 10, -10, 1.5E+10]", true},
            {"[01]", false},
            {"[-01]", false},
            {"[-00]", false},
            {"[1.e5]", false},
            {"[1e.5]", false},
            {"[1e5.3]", false},
            {"[1.5.5]", false},
            {"[1e5e5]", false},
            {"[1.]", false},
            {"[1e+]", false},
            {"[-]", false},
            {"[-a]", false},
            // A \u escape must be followed by four hex digits
            {R"(["\u00e9", "\uABCD", {"\u0041":"\u004a"}, "\\uZZ"])", true},
            {R"(["\uZZZZ"])", false},
            {R"(["\u00G1"])", false},
            {R"(["a\u12"])", false},
            {R"(["a\u"])", false},
            {R"({"\u004":1})", false},
            // A primitive must be followed by a comma (or the end of its
            // container), and a string in an array must follow a comma
            {R"([1, true, "a", [], {}, {"a":1, "b":[]}])", true},
            {"[1 2]", false},
            {"[true false]", false},
            {"[9[]]", false},
            {"[5 {}]", false},
            {"[null []]", false},
            {R"(["a" 1])", false},
            {R"(["a" "b"])", false},
            {R"([1 "b"])", false},
            {R"([[] "b"])", false},
            {R"([{} "b"])", false},
            {R"({"a":1 "b":2})", false},
            {R"({"a":1 []})", false},
            // Control characters must be escaped in strings
            {"[\"a\tb\"]", false},
            {"[\"a\x14\"]", false},
            {"[\"a\x1f\"]", false},
    };
    for (const auto& [inner, valid] : cases) {
        // At the root, and nested (with callbacks for the outer levels)
        for (const auto& doc :
             {std::string(inner), R"({"x":[)" + std::string(inner) + "]}"}) {
            std::vector<std::vector<size_t>> allSplits = {{doc.size()}};
            std::vector<size_t> bytes;
            for (size_t pos = 1; pos <= doc.size(); ++pos) {
                bytes.push_back(pos);
                allSplits.push_back({pos, doc.size()});
            }
            allSplits.push_back(bytes);
            for (const auto& splits : allSplits) {
                for (const size_t levels : {64, 3, 2, 0}) {
                    for (const bool uescape : {false, true}) {
                        const auto expected = parse(doc,
                                                    splits,
                                                    levels,
                                                    false,
                                                    false,
                                                    false,
                                                    uescape);
                        ASSERT_EQ(!valid, lastErrored)
                                << doc << " chunks: " << splits.size()
                                << " callback levels: " << levels
                                << " uescape: " << uescape;
                        const auto actual = parse(doc,
                                                  splits,
                                                  levels,
                                                  false,
                                                  true,
                                                  false,
                                                  uescape);
                        ASSERT_EQ(expected, actual)
                                << doc << " chunks: " << splits.size()
                                << " callback levels: " << levels
                                << " uescape: " << uescape;
                    }
                }
            }
        }
    }
}

TEST(AddTrailingCommasTest, NestedContainers) {
    // MSVC fails to parse these raw strings inside a macro argument
    const std::string input = R"({"a":[1,[],{}],"b":{"c":"]}\""}})";
    const std::string expected = R"({"a":[1,[],{},],"b":{"c":"]}\"",},})";
    EXPECT_EQ(expected, addTrailingCommas(input));
    EXPECT_EQ("[ 1, \n]", addTrailingCommas("[ 1 \n]"));
    EXPECT_EQ("[ ]", addTrailingCommas("[ ]"));
}

TEST_F(JsonslFastPathTest, SameAsMainLoopWithOptions) {
    DocumentGenerator generator;
    for (size_t index = 0; index < 600; ++index) {
        std::string doc = generator.document();
        if (index % 3 == 0) {
            doc = addTrailingCommas(doc);
        }
        const std::vector<size_t> whole = {doc.size()};
        for (const size_t levels : {64, 2, 0}) {
            for (const bool trailingComma : {false, true}) {
                for (const bool uescape : {false, true}) {
                    const auto expected = parse(doc,
                                                whole,
                                                levels,
                                                false,
                                                false,
                                                trailingComma,
                                                uescape);
                    const auto actual = parse(doc,
                                              whole,
                                              levels,
                                              false,
                                              true,
                                              trailingComma,
                                              uescape);
                    ASSERT_EQ(expected, actual)
                            << "document #" << index << ": " << doc;
                }
            }
        }
    }
}

TEST_F(JsonslFastPathTest, DepthLimitMatchesMainLoop) {
    DocumentGenerator generator;
    for (const int maxLevels : {4, 6}) {
        jsonsl_destroy(jsn);
        jsn = jsonsl_new(maxLevels);
        for (size_t index = 0; index < 200; ++index) {
            const auto doc = generator.document();
            for (const auto& splits : generator.splits(doc.size(), index)) {
                for (const size_t levels : std::initializer_list<size_t>{
                             static_cast<size_t>(maxLevels + 2), 2, 0}) {
                    for (const bool ignoreSome : {false, true}) {
                        const auto expected =
                                parse(doc, splits, levels, ignoreSome, false);
                        const auto actual =
                                parse(doc, splits, levels, ignoreSome, true);
                        ASSERT_EQ(expected, actual)
                                << "maxLevels=" << maxLevels << " doc #"
                                << index << ": " << doc;
                    }
                }
            }
        }
    }
}

} // namespace
