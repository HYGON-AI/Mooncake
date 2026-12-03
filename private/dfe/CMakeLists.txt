add_library(mooncake_dfe SHARED mooncake_dfe_extension.cpp)

target_include_directories(mooncake_dfe
                           PRIVATE "${MOONCAKE_STORE_INCLUDE_DIR}")

# No glog, no project headers: the provider depends only on libc and pthread so
# the master can load it without pulling in the client stack.
target_link_libraries(mooncake_dfe PRIVATE pthread)

set_target_properties(
    mooncake_dfe
    PROPERTIES OUTPUT_NAME mooncake_dfe
               VERSION 1.0.0
               SOVERSION 1
               CXX_VISIBILITY_PRESET hidden
               VISIBILITY_INLINES_HIDDEN ON)

install(TARGETS mooncake_dfe
        LIBRARY DESTINATION "${MOONCAKE_PRIVATE_EXT_INSTALL_DIR}")

# Provider self-checks: a standalone planner test that links no project code,
# plus an ABI-level test that loads the built provider. Both run under ctest.
option(MOONCAKE_ENABLE_DFE_TEST "Build the DFE provider self-checks" ON)

if(MOONCAKE_ENABLE_DFE_TEST)
    add_executable(dfe_run_planner_test dfe_run_planner_test.cpp)
    target_include_directories(dfe_run_planner_test PRIVATE
                               "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME dfe_run_planner_test COMMAND dfe_run_planner_test)

    add_executable(dfe_io_batch_test dfe_io_batch_test.cpp)
    target_include_directories(dfe_io_batch_test PRIVATE
                               "${MOONCAKE_STORE_INCLUDE_DIR}")
    target_link_libraries(dfe_io_batch_test PRIVATE "${CMAKE_DL_LIBS}")
    # The generator expression only expands to a path; it does not order the
    # build, so depend on the provider explicitly to avoid loading a stale .so.
    add_dependencies(dfe_io_batch_test mooncake_dfe)
    # The failure-injection cases need rlimits/mmap; when those are unavailable
    # the test exits 77 and ctest reports SKIP rather than a false pass.
    add_test(NAME dfe_io_batch_test
             COMMAND dfe_io_batch_test "$<TARGET_FILE:mooncake_dfe>")
    set_tests_properties(dfe_io_batch_test PROPERTIES SKIP_RETURN_CODE 77)
endif()
