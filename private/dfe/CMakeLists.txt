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

# Standalone check for the run-planning arithmetic. It links no project code, so
# it also runs on a machine that cannot build the provider itself.
option(MOONCAKE_ENABLE_DFE_TEST "Build the run-planner check" ON)

if(MOONCAKE_ENABLE_DFE_TEST)
    add_executable(dfe_run_planner_test dfe_run_planner_test.cpp)
    target_include_directories(dfe_run_planner_test PRIVATE
                               "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME dfe_run_planner_test COMMAND dfe_run_planner_test)

    add_executable(dfe_io_batch_test dfe_io_batch_test.cpp)
    target_include_directories(dfe_io_batch_test PRIVATE
                               "${MOONCAKE_STORE_INCLUDE_DIR}")
    target_link_libraries(dfe_io_batch_test PRIVATE "${CMAKE_DL_LIBS}")
    add_test(NAME dfe_io_batch_test
             COMMAND dfe_io_batch_test "$<TARGET_FILE:mooncake_dfe>")
endif()
