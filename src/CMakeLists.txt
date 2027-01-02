# Worker processes, who looks after them, and their files. Apart from the rest, so that ThreadSanitizer can have it alone
add_library(${PROJECT_NAME}_workers STATIC
        batch.cpp
        buildFile.cpp
        command.cpp
        context.cpp
        contextWaits.cpp
        ctlFile.cpp
        gpuContext.cpp
        gpuFs.cpp
        memFile.cpp
        queueFile.cpp
        replyFile.cpp
        sharedMemory.cpp
        signals.cpp
        supervisor.cpp
        workerProcess.cpp
    )
target_compile_features(${PROJECT_NAME}_workers PUBLIC cxx_std_23)
target_include_directories(${PROJECT_NAME}_workers PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(${PROJECT_NAME}_workers PUBLIC libapsio::libapsio)

# The daemon finds it relative to its own program, so both have to stay where they are, see findWorkerProgram
find_path(OPENCL_HEADERS CL/cl.h REQUIRED DOC "Headers of OpenCL, e.g. of opencl-c-headers. Its library is only needed to run")
add_executable(9p-gpu-worker worker/main.cpp worker/mockBackend.cpp worker/openCl.cpp worker/openClBackend.cpp
        worker/batches.cpp batch.cpp confinement.cpp sharedMemory.cpp)
target_include_directories(9p-gpu-worker SYSTEM PRIVATE ${OPENCL_HEADERS})
target_compile_features(9p-gpu-worker PRIVATE cxx_std_23)
target_link_libraries(9p-gpu-worker PRIVATE libsolace::libsolace Threads::Threads ${CMAKE_DL_LIBS} -Wl,-z,relro,-z,now)
set_target_properties(9p-gpu-worker PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/libexec/9p-gpu")
install(TARGETS 9p-gpu-worker RUNTIME DESTINATION libexec/9p-gpu COMPONENT daemon)

# All but main(), for the tests
add_library(${PROJECT_NAME}_core STATIC
        config.cpp
        confinement.cpp
        daemon.cpp
        log.cpp
        memoryGuard.cpp
        serviceManager.cpp
        threadPool.cpp
    )
target_compile_features(${PROJECT_NAME}_core PUBLIC cxx_std_23)
target_include_directories(${PROJECT_NAME}_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(${PROJECT_NAME}_core
        PUBLIC ${PROJECT_NAME}_workers libapsio::libapsio liblogq::liblogq
        PRIVATE libkvic::libkvic
    )

add_executable(${PROJECT_NAME} main.cpp)
add_dependencies(${PROJECT_NAME} 9p-gpu-worker)
target_link_libraries(${PROJECT_NAME} PRIVATE
        ${PROJECT_NAME}_core
        libclime::libclime
        -Wl,-z,relro,-z,now
    )
target_compile_definitions(${PROJECT_NAME} PRIVATE
        GPUD_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
        GPUD_VERSION_MINOR=${PROJECT_VERSION_MINOR}
        GPUD_VERSION_PATCH=${PROJECT_VERSION_PATCH}
        GPUD_PRE_RELEASE="${GPUD_PRE_RELEASE}"
    )

install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR} COMPONENT daemon)
