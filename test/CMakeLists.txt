set(TEST_SOURCE_FILES
        ci/teamcity_messages.cpp
        ci/teamcity_gtest.cpp
        main_gtest.cpp
        test_batch.cpp
        test_command.cpp
        test_config.cpp
        test_daemon.cpp
        test_memoryGuard.cpp
        test_nodeId.cpp
        test_signals.cpp
        test_threadPool.cpp
    )

find_package(GTest REQUIRED)

add_executable(test_${PROJECT_NAME} EXCLUDE_FROM_ALL ${TEST_SOURCE_FILES})

target_link_libraries(test_${PROJECT_NAME}
    ${PROJECT_NAME}_core
    GTest::gtest
    )

add_test(
    NAME test_${PROJECT_NAME}
    COMMAND test_${PROJECT_NAME}
    )

# Worker processes. They have a program of their own, for ThreadSanitizer
add_executable(lying-worker EXCLUDE_FROM_ALL lyingWorker.cpp)
target_include_directories(lying-worker PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(lying-worker PRIVATE cxx_std_23)
target_compile_definitions(lying-worker PRIVATE HONEST_WORKER="$<TARGET_FILE:9p-gpu-worker>")

add_executable(test_workers EXCLUDE_FROM_ALL main_gtest.cpp ci/teamcity_messages.cpp ci/teamcity_gtest.cpp
    test_workers.cpp
    test_workerRequests.cpp
    test_workerCommands.cpp
    test_workerIsolation.cpp
    test_workerLifetime.cpp
    test_ctl.cpp
    test_gpuFs.cpp
    test_mem.cpp
    test_program.cpp
    test_queue.cpp
    test_submit.cpp
    )
target_link_libraries(test_workers ${PROJECT_NAME}_workers GTest::gtest)
target_compile_definitions(test_workers PRIVATE LYING_WORKER="$<TARGET_FILE:lying-worker>")
add_dependencies(test_workers 9p-gpu-worker lying-worker)
add_test(NAME test_workers COMMAND test_workers)

# A few seconds, to see that it works. "make test-stress" takes longer
add_executable(test_workersStress EXCLUDE_FROM_ALL main_gtest.cpp ci/teamcity_messages.cpp ci/teamcity_gtest.cpp
    test_workersStress.cpp
    )
target_link_libraries(test_workersStress ${PROJECT_NAME}_workers GTest::gtest)
target_compile_definitions(test_workersStress PRIVATE LYING_WORKER="$<TARGET_FILE:lying-worker>")
add_dependencies(test_workersStress 9p-gpu-worker lying-worker)
add_test(NAME test_workersStress COMMAND test_workersStress)

# It replaces operator new, so it is a program of its own too
add_executable(test_workersAllocation EXCLUDE_FROM_ALL test_workersAllocation.cpp)
target_link_libraries(test_workersAllocation ${PROJECT_NAME}_workers)
add_dependencies(test_workersAllocation 9p-gpu-worker)
add_test(NAME test_workersAllocation COMMAND test_workersAllocation)

add_executable(test_gpuFsAllocation EXCLUDE_FROM_ALL test_gpuFsAllocation.cpp)
target_link_libraries(test_gpuFsAllocation ${PROJECT_NAME}_workers)
add_dependencies(test_gpuFsAllocation 9p-gpu-worker)
add_test(NAME test_gpuFsAllocation COMMAND test_gpuFsAllocation)

# Any bytes for what reads batches and commands, see "make fuzz". Only Clang has libFuzzer
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  add_executable(fuzz_parsers EXCLUDE_FROM_ALL fuzz/parsers.cpp ../src/batch.cpp ../src/command.cpp)
  target_include_directories(fuzz_parsers PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_compile_features(fuzz_parsers PRIVATE cxx_std_23)
  target_compile_options(fuzz_parsers PRIVATE -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all)
  target_link_options(fuzz_parsers PRIVATE -fsanitize=fuzzer,address,undefined)
  target_link_libraries(fuzz_parsers PRIVATE libapsio::libapsio)
endif()

# Not a test, see "make bench". It is only built with the tests, so that it does not get old
add_executable(bench_transfers EXCLUDE_FROM_ALL bench/transfers.cpp)
target_link_libraries(bench_transfers ${PROJECT_NAME}_workers)
add_dependencies(bench_transfers 9p-gpu-worker)

add_executable(bench_client EXCLUDE_FROM_ALL bench/client.cpp)
target_link_libraries(bench_client 9pgpu-client)

# Without a server, it only tests the settings. test/integration/test_client.py starts one
add_executable(test_client EXCLUDE_FROM_ALL main_gtest.cpp ci/teamcity_messages.cpp ci/teamcity_gtest.cpp test_client.cpp
    test_includes.cpp ../lib/ocl/includes.cpp)
target_link_libraries(test_client 9pgpu-client GTest::gtest)
add_test(NAME test_client COMMAND test_client)

# A program as any other, so it only knows the loader of OpenCL. test/integration/test_ocl.py starts a server for it
find_library(OPENCL_LOADER NAMES OpenCL libOpenCL.so.1)
if(OPENCL_LOADER)
  add_executable(test_ocl EXCLUDE_FROM_ALL main_gtest.cpp ci/teamcity_messages.cpp ci/teamcity_gtest.cpp test_ocl.cpp)
  target_compile_features(test_ocl PRIVATE cxx_std_23)
  target_link_libraries(test_ocl ${OPENCL_LOADER} GTest::gtest)
  add_dependencies(test_ocl 9pgpu-ocl)
  add_dependencies(test_${PROJECT_NAME} test_ocl)
endif()

add_dependencies(test_${PROJECT_NAME} test_client bench_client bench_transfers test_workers test_workersAllocation test_gpuFsAllocation
    test_workersStress)
