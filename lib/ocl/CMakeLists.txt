# A driver for the loader of OpenCL: unmodified programs use a GPU of another computer.
# It is loaded into other programs, so it shows nothing but what the loader needs, and brings its own OpenSSL
find_path(OPENCL_HEADERS CL/cl_icd.h REQUIRED)

add_library(9pgpu-ocl MODULE context.cpp includes.cpp memory.cpp objects.cpp platform.cpp program.cpp queue.cpp)
target_compile_features(9pgpu-ocl PRIVATE cxx_std_23)
target_include_directories(9pgpu-ocl SYSTEM PRIVATE ${OPENCL_HEADERS})
# The table has all functions there ever were
target_compile_definitions(9pgpu-ocl PRIVATE CL_TARGET_OPENCL_VERSION=300 CL_USE_DEPRECATED_OPENCL_1_0_APIS
    CL_USE_DEPRECATED_OPENCL_1_1_APIS CL_USE_DEPRECATED_OPENCL_1_2_APIS CL_USE_DEPRECATED_OPENCL_2_0_APIS)
target_link_libraries(9pgpu-ocl PRIVATE 9pgpu-client Threads::Threads -Wl,-z,relro,-z,now,-z,nodelete -Wl,--exclude-libs,ALL
    -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map)
set_target_properties(9pgpu-ocl PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
    LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/exports.map)

# The loader reads this file, which names the driver. No other program needs to find it
set(NINEPGPU_OCL_DIR "${CMAKE_INSTALL_LIBDIR}/9p-gpu")
file(CONFIGURE OUTPUT 9pgpu.icd CONTENT "${CMAKE_INSTALL_PREFIX}/${NINEPGPU_OCL_DIR}/lib9pgpu-ocl.so\n" @ONLY)
install(TARGETS 9pgpu-ocl LIBRARY DESTINATION ${NINEPGPU_OCL_DIR} COMPONENT opencl)
# Loaders only look in /etc. The package has it there, see cmake/debian-files.cmake
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/9pgpu.icd DESTINATION etc/OpenCL/vendors COMPONENT opencl)
install(FILES ${PROJECT_SOURCE_DIR}/man/9p-gpu-client.conf.5 DESTINATION ${CMAKE_INSTALL_MANDIR}/man5 COMPONENT opencl)
