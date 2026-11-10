# subjson — High-Performance Subdocument JSON Manipulation

`subjson` is a high-performance C++ library for inspecting and manipulating
JSON subdocuments without deserializing or building an in-memory DOM / AST.
Mutations are performed by generating a small, fixed array of scatter-gather
buffer slices (`Subdoc::Loc` / `iovec`-like segments) referencing existing
document regions and user-supplied replacement fragments, keeping allocations
and memory overhead minimal.

---

## Role in Couchbase & API Stability

`subjson` is developed as an internal component of the Couchbase Server storage
engine (`kv_engine` / Memcached). It has a **single consumer**: `kv_engine`.

As a consequence:
- **No External API Stability Guarantees**: `subjson` is statically linked into
  the `memcached` binary and is never shipped or versioned independently.
  Developers are free to evolve, refactor, or break internal C++ APIs whenever
  it benefits performance, maintainability, or integration with `kv_engine`.
- **Pre-validated Document Guarantees**: In production, `kv_engine` enforces
  that documents stored with the JSON datatype are strictly valid JSON before
  any subdocument command executes. `subjson` can rely on this invariant. Error
  returns like `Error::DOC_NOTJSON` serve as defensive boundaries for truncated
  buffers or corruption, rather than expected outcomes in healthy production runs.

---

## Architecture Overview

`subjson` employs a **two-tier hybrid parsing and matching architecture**:

```
                  ┌───────────────────────────────┐
                  │    Incoming Subdoc Request    │
                  └───────────────┬───────────────┘
                                  │
                                  ▼
                     A (decoded) path key contains
                     a backslash, or get_last set?
                                  │
                 ┌────────────────┴────────────────┐
                 │ NO                              │ YES
                 ▼                                 ▼
   ┌───────────────────────────┐     ┌───────────────────────────┐
   │ Direct SIMD Path Matcher  │     │  jsonsl Fallback Engine   │
   │    (try_direct_match)     │     │ (exec_match_simple/negix) │
   └─────────────┬─────────────┘     └─────────────┬─────────────┘
                 │                                 │
     Document key written with escapes,            │
     wrong container type for the next             │
     component, non-integer number, or             │
     malformed?                                    │
                 │                                 │
                 ├─────────► Fallback ────────────►│
                 │                                 │
                 ▼ (DirectMatch::Done)             ▼
   ┌───────────────────────────┐     ┌───────────────────────────┐
   │ Populated Match Results   │     │ Populated Match Results   │
   └───────────────────────────┘     └───────────────────────────┘
```

### 1. Direct SIMD Path Matcher (Fast Path)
For standard JSON paths and documents, `Match::exec_match()` invokes
`try_direct_match()`. Rather than processing characters one by one via a state
machine, it searches through nested containers in a single forward pass:
- **Object keys** are located with `find_object_member()`. The keys of
  the path are decoded (the path `a\"b` refers to the key `a"b`), and a
  key is only found directly when it is written without escapes in the
  document; a key written with escapes (such as `"a\"b"`) is left to
  `jsonsl`.
- **Positive array indices** (`[0]`, `[1]`, etc.) are resolved with
  `find_array_element()`.
- **Negative array indices** (`[-1]`) are resolved with `scan_array()`.
- **Terminal values** are extracted and classified directly with
  `complete_direct_value()`, using `scan_container()` for nested lists
  and objects, `find_string_end()` for strings (whose contents are
  skipped, as by `jsonsl`), and a direct comparison for `true`, `false`,
  `null` and integers. Other values (such as numbers with a fraction or
  an exponent) are left to `jsonsl`.

### 2. SIMD Block Classifier (`array_scan.cc`)
The core scanning primitives process the document in 64-byte blocks:
- **Vector Classification**: Uses AVX2 (`_mm256_*`), ARM NEON (`vld1q_u8`,
  `vpaddq_u8`), or SSE2 vector instructions to classify each 64-byte chunk
  into bitmasks for structural tokens (`"`, `\`, `[`, `{`, `]`, `}`, `,`).
  Opening and closing brackets are pre-folded bitwise (`0x20` case bit) to
  halve comparison overhead.
- **Escape Sequence Handling**: Uses a branchless, bit-parallel fast path
  in `find_escaped()` to identify unescaped quotes for isolated escapes (`\"`)
  and escaped backslashes (`\\`).
- **Quote / String Tracking**: Maintains the inside/outside string state across
  blocks using a branchless 64-bit prefix XOR cascade (`prefix_xor()`), masking
  out commas, brackets, and colons that appear inside string literals.

### 3. Dedicated SIMD Array Operations
Common array operations bypass generic parsing:
- **`ARRAY_ADD_UNIQUE` & `ARRAY_INDEX_OF`**: `scan_array()` validates container
  boundaries, checks primitive invariants, and performs whitespace-trimmed
  equality comparisons.
- **`ARRAY_REMOVE_FIRST` & `ARRAY_REMOVE_ALL`**: `filter_array()` identifies
  matching elements and collects surviving elements in contiguous chunks into an
  output buffer, maintaining a constant number of output segments.
- **`GET_COUNT`**: `scan_container()` counts top-level elements without
  re-parsing child contents.

### 4. `jsonsl` Fallback Engine (Compatibility & Ground Truth)
The embedded [`jsonsl`](https://github.com/mnunberg/jsonsl) byte-by-byte parser
is retained as an authoritative fallback:
- **Escaped Key Resolution**: When the document writes a key with
  escapes (`\"`, `\\`, `\uXXXX` and so on), or a key of the path
  contains a backslash (written as `\\` in the path), matching falls
  back to `jsonsl`, which decodes the keys of the document before
  comparing them.
- **Consistent Error Reporting**: Documents are required to be valid
  JSON. However, if malformed syntax, truncation, or excessive nesting
  depth is encountered along the evaluated path, execution falls back
  to `jsonsl` to determine and return the exact legacy error code
  (`Error::DOC_NOTJSON`, `Error::DOC_ETOODEEP`, or `JSONSL_ERROR_*`)
  expected by callers.
- **Per-Token Fast Path**: `jsonsl` consumes whole strings, numbers
  and literals at a time (`jsonsl__feed_tokens()`) instead of one byte
  at a time through the state machine, with the same validation and
  callbacks. The fallback, user value validation and `Subdoc::Validator`
  all use it (it can be disabled with `disable_token_fast_path` for
  differential testing).
- **Differential Verification**: Invariant tests run both matchers side
  by side on a few thousand random documents, paths and search options,
  and compare every field of the results (`SUBJSON_TEST_ITERS` and
  `SUBJSON_TEST_SEED` select more iterations or another seed).

---

## Performance Characteristics

- **No Tree**: Path matching and container inspection operate directly
  on the document buffer, without building a tree or allocating nodes
  (only `ARRAY_REMOVE_FIRST` and `ARRAY_REMOVE_ALL` copy the remaining
  elements to an output buffer).
- **High Throughput**: With SIMD block classification and branchless
  mask operations, `subjson-bench` on an Apple M4 Pro (`-O2`, 256 KiB
  documents) scans arrays of primitives at about 13 GiB/s, arrays of
  objects at about 10 GiB/s and long strings at about 29 GiB/s, while
  `ARRAY_REMOVE_ALL` with many matching elements processes about 2
  GiB/s.
- **Early Termination**: Traversal stops immediately once the target
  path or array element is resolved; remaining portions of the document
  are never inspected.

---

## Input Requirements

- **Document Buffer**: The buffer supplied to `Operation::set_doc()` must be
  valid JSON. The library does not validate the whole document upfront and only
  scans as far as necessary to evaluate the requested path. Any malformed
  syntax in uninspected regions of the document is ignored; if invalid JSON is
  encountered along the search path, the operation fails with an appropriate
  error (such as `Error::DOC_NOTJSON`).
- **Duplicate Object Keys**: [RFC 8259, section 4](https://www.rfc-editor.org/rfc/rfc8259#section-4)
  says that "the names within an object SHOULD be unique", and warns that
  "when the names within an object are not unique, the behavior of software
  that receives such an object is unpredictable". A document with duplicate
  keys is therefore valid JSON, and subjson doesn't reject it, but clients
  should not depend on which of the members a path refers to. The current
  behaviour is that the last component of a path refers to the first member
  with the key, and an intermediate component to the first member with the
  key whose value is the kind of container the next component requires (an
  object for a key, an array for an index). A mutation only changes that
  member (the other members with the same key are left unchanged), and
  `DICT_ADD` fails with `Error::DOC_EEXISTS` when the key exists.
- **Operation Values**: Values supplied to `Operation::set_value()` are validated
  via `Operation::validate()` before mutation. Primitive operations
  (`VALUE_PRIMITIVE`) reject containers, and depth constraints are enforced.

---

## Building and Testing

`subjson` isn't built on its own: it uses CMake functions and libraries
(`platform`, `JSON_checker`, `gsl-lite`, GoogleTest and Google
Benchmark) from the Couchbase Server source tree, and is built as a part
of it (see [tlm](https://github.com/couchbase/tlm) for how to get and
build the source).

### Build
From the build directory of the Couchbase Server source tree, build the
library, the tests and the benchmarks:
```bash
ninja subjson_everything
```

### Running Tests
Execute the unit and invariant test suite:
```bash
./subjson/tests/subjson-test
```

### Running Benchmarks
Run the microbenchmarks with Google Benchmark:
```bash
./subjson/tests/subjson-bench
```

Filter specific benchmarks (e.g. array mutations and dictionary updates):
```bash
./subjson/tests/subjson-bench --benchmark_filter='ArrayAddUnique|DictUpsert'
```
