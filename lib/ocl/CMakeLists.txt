# A driver for the loader of OpenCL: unmodified programs use a GPU of another computer.
# It is loaded into other programs, so it shows nothing but what the loader needs, and brings its own OpenSSL
find_path(OPENCL_HEADERS CL/cl_icd.h REQUIRED)

add_library(9pgpu-ocl MODULE context.cpp memory.cpp objects.cpp platform.cpp program.cpp queue.cpp)
target_compile_features(9pgpu-ocl PRIVATE cxx_std_23)
target_include_directories(9pgpu-ocl SYSTEM PRIVATE ${OPENCL_HEADERS})
# The table has all functions there ever were
target_compile_definitions(9pgpu-ocl PRIVATE CL_TARGET_OPENCL_VERSION=300 CL_USE_DEPRECATED_OPENCL_1_0_APIS
    CL_USE_DEPRECATED_OPENCL_1_1_APIS CL_USE_DEPRECATED_OPENCL_1_2_APIS CL_USE_DEPRECATED_OPENCL_2_0_APIS)
target_link_libraries(9pgpu-ocl PRIVATE 9pgpu-client Threads::Threads -Wl,-z,relro,-z,now,-z,nodelete -Wl,--exclude-libs,ALL
    -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map)
set_target_properties(9pgpu-ocl PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
    LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/exports.map)
