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

if(GPUD_BUILD_TESTS)
  enable_testing()
  add_subdirectory(test)
endif()

message(STATUS "BUILD_TYPE: ${CMAKE_BUILD_TYPE}")
message(STATUS "CXXFLAGS: ${CMAKE_CXX_FLAGS}")
message(STATUS "SANITIZE: ${SANITIZE}")
message(STATUS "COVERAGE: ${COVERAGE}")
