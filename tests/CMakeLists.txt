cb_add_test_executable(subjson-test t_array_scan.cc t_invariants.cc t_jsonsl_fast_path.cc t_jsonsl_util.cc t_match.cc t_ops.cc t_path.cc t_uescape.cc t_validate.cc)
# Includes the jsonsl source (which is also included by subjson's headers)
set_source_files_properties(t_jsonsl_fast_path.cc t_jsonsl_util.cc
                            PROPERTIES SKIP_UNITY_BUILD_INCLUSION 1)
target_link_libraries(subjson-test subjson JSON_checker GTest::gtest GTest::gtest_main)
cb_enable_unity_build(subjson-test)
add_sanitizers(subjson-test)
add_test(NAME subjson-all-tests COMMAND subjson-test)

cb_add_test_executable(subjson-bench subjson_bench.cc jsonsl_bench.cc)
target_link_libraries(subjson-bench subjson benchmark::benchmark)

cb_add_test_executable(subjson-file-bench subjson_file_bench.cc)
target_link_libraries(subjson-file-bench subjson benchmark::benchmark)
