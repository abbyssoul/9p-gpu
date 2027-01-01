# All but main(), for the tests
add_library(${PROJECT_NAME}_core STATIC
        config.cpp
        daemon.cpp
        log.cpp
        signals.cpp
        threadPool.cpp
    )
target_compile_features(${PROJECT_NAME}_core PUBLIC cxx_std_23)
target_include_directories(${PROJECT_NAME}_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(${PROJECT_NAME}_core
        PUBLIC libapsio::libapsio liblogq::liblogq
        PRIVATE libkvic::libkvic
    )

add_executable(${PROJECT_NAME} main.cpp)
target_link_libraries(${PROJECT_NAME} PRIVATE
        ${PROJECT_NAME}_core
        libclime::libclime
        -Wl,-z,relro,-z,now
    )
target_compile_definitions(${PROJECT_NAME}_core PRIVATE GPUD_VERSION="${GPUD_FULL_VERSION}")
target_compile_definitions(${PROJECT_NAME} PRIVATE
        GPUD_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
        GPUD_VERSION_MINOR=${PROJECT_VERSION_MINOR}
        GPUD_VERSION_PATCH=${PROJECT_VERSION_PATCH}
        GPUD_PRE_RELEASE="${GPUD_PRE_RELEASE}"
    )

install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR} COMPONENT daemon)
