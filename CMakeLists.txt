cmake_minimum_required(VERSION 3.20)
# A Conan build passes the version on the command line. Standalone builds can do the same.
set(GPUD_CORE_VERSION "0.1.0")
if(GPUD_VERSION)
  string(REGEX MATCH "^[0-9]+[.][0-9]+[.][0-9]+" GPUD_CORE_VERSION "${GPUD_VERSION}")
endif()
string(REGEX REPLACE "^[0-9]+[.][0-9]+[.][0-9]+-?" "" GPUD_PRE_RELEASE "${GPUD_VERSION}")
set(GPUD_FULL_VERSION "${GPUD_CORE_VERSION}")
if(GPUD_PRE_RELEASE)
  string(APPEND GPUD_FULL_VERSION "-${GPUD_PRE_RELEASE}")
endif()
project(9p-gpud VERSION "${GPUD_CORE_VERSION}"
  DESCRIPTION "Synthetic 9P filesystem server for remote GPU compute"
  LANGUAGES CXX
)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "9p-gpud runs on Linux only")
endif()

option(COVERAGE "Generate coverage data" OFF)
option(SANITIZE "Enable 'sanitize' compiler flag" OFF)
option(GPUD_THREAD_SANITIZER "Look for races. Libraries that were built without it can cause false alarms" OFF)
option(PROFILE "Enable profile information" OFF)
option(GPUD_BUILD_TESTS "Build unit tests (requires GTest)" ON)
option(GPUD_BUILD_CLIENT "Build mount.9ps (requires OpenSSL and 9p-serial)" OFF)
set(GPUD_MOUNT_HELPER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/deps/9p-serial" CACHE PATH "Sources of 9p-serial")

include(cmake/compile_flags.cmake)
include(GNUInstallDirs)
if(GPUD_THREAD_SANITIZER)
  add_compile_options(-fsanitize=thread)
  add_link_options(-fsanitize=thread)
endif()

find_package(Threads REQUIRED)
find_package(libapsio CONFIG REQUIRED)
find_package(libclime CONFIG REQUIRED)
find_package(libkvic CONFIG REQUIRED)
find_package(liblogq CONFIG REQUIRED)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

set(CMAKE_POSITION_INDEPENDENT_CODE ON)
include(CheckPIESupported)
check_pie_supported()

add_subdirectory(src)
add_subdirectory(lib/client)
add_subdirectory(lib/ocl)
# It only uses files, and nothing of this project. Built so that it stays right, and so that test/vm can run it
add_executable(example_sgemm examples/sgemm.cpp)
target_link_options(example_sgemm PRIVATE -static-libstdc++ -static-libgcc)
if(GPUD_BUILD_CLIENT)
  add_subdirectory(client)
endif()

if(GPUD_BUILD_TESTS)
  enable_testing()
  add_subdirectory(test)
endif()

# ---------------------------------
# Installation
# ---------------------------------
set(GPUD_UNIT_DIR "lib/systemd/system" CACHE STRING "Directory for the systemd unit. Empty: do not install it")
set(GPUD_SYSUSERS_DIR "lib/sysusers.d" CACHE STRING "Directory for the account of the daemon. Empty: do not install it")

configure_file(systemd/9p-gpud.service.in 9p-gpud.service @ONLY)
install(PROGRAMS scripts/9p-gpu-keys DESTINATION ${CMAKE_INSTALL_SBINDIR} COMPONENT daemon)
install(FILES man/9p-gpud.8 man/9p-gpu-keys.8 DESTINATION ${CMAKE_INSTALL_MANDIR}/man8 COMPONENT daemon)
install(FILES man/9p-gpud.conf.5 DESTINATION ${CMAKE_INSTALL_MANDIR}/man5 COMPONENT daemon)
# Not with the documents, which minimal systems leave out, such as Ubuntu's
install(FILES docs/example.conf DESTINATION ${CMAKE_INSTALL_DATADIR}/9p-gpu/examples RENAME 9p-gpud.conf COMPONENT daemon)
if(GPUD_UNIT_DIR)
  install(FILES "${CMAKE_CURRENT_BINARY_DIR}/9p-gpud.service" DESTINATION ${GPUD_UNIT_DIR} COMPONENT daemon)
endif()
if(GPUD_SYSUSERS_DIR)
  install(FILES systemd/9p-gpu.sysusers DESTINATION ${GPUD_SYSUSERS_DIR} RENAME 9p-gpu.conf COMPONENT daemon)
endif()

include(cmake/packages.cmake)

message(STATUS "BUILD_TYPE: ${CMAKE_BUILD_TYPE}")
message(STATUS "CXXFLAGS: ${CMAKE_CXX_FLAGS}")
message(STATUS "SANITIZE: ${SANITIZE}")
message(STATUS "COVERAGE: ${COVERAGE}")
