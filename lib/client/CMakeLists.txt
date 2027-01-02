# A client without the kernel's: for the OpenCL driver, and programs that want less round trips than files allow
find_package(OpenSSL REQUIRED)

add_library(9pgpu-client STATIC clientConfig.cpp connection.cpp gpu.cpp stream.cpp ${PROJECT_SOURCE_DIR}/src/batch.cpp)
target_compile_features(9pgpu-client PUBLIC cxx_std_23)
target_include_directories(9pgpu-client PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(9pgpu-client PUBLIC libsolace::libsolace PRIVATE OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
set_target_properties(9pgpu-client PROPERTIES POSITION_INDEPENDENT_CODE ON)
