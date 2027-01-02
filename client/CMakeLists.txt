# mount.9ps, which mounts over TLS with the 9P client of the kernel. It comes from https://github.com/abbyssoul/9p-serial, see
# ci/fetch-mount-helper.sh. It is GPL, and the daemon is not: never link one with the other
enable_language(C)

set(MOUNT_HELPER_DIR "${GPUD_MOUNT_HELPER_DIR}/mount-helper")
if(NOT EXISTS "${MOUNT_HELPER_DIR}/mount_9ps.c")
  message(FATAL_ERROR "There is no 9p-serial at '${GPUD_MOUNT_HELPER_DIR}'. Run ci/fetch-mount-helper.sh, "
    "or set GPUD_MOUNT_HELPER_DIR")
endif()
file(STRINGS "${MOUNT_HELPER_DIR}/Makefile" MOUNT_HELPER_VERSION REGEX "^VERSION ")
string(REGEX REPLACE "^VERSION *[?]= *" "" MOUNT_HELPER_VERSION "${MOUNT_HELPER_VERSION}")

find_package(OpenSSL REQUIRED)

add_executable(mount.9ps ${MOUNT_HELPER_DIR}/mount_9ps.c ${MOUNT_HELPER_DIR}/error.c ${MOUNT_HELPER_DIR}/mount.c
  ${MOUNT_HELPER_DIR}/net.c ${MOUNT_HELPER_DIR}/options.c ${MOUNT_HELPER_DIR}/p9check.c ${MOUNT_HELPER_DIR}/relay.c
  ${MOUNT_HELPER_DIR}/tls.c)
set_target_properties(mount.9ps PROPERTIES C_STANDARD 11)
target_compile_definitions(mount.9ps PRIVATE MOUNT9P_VERSION="${MOUNT_HELPER_VERSION}")
# It talks to the network, as root for a moment
target_compile_options(mount.9ps PRIVATE
  -fstack-protector-strong -U_FORTIFY_SOURCE $<$<NOT:$<CONFIG:Debug>>:-D_FORTIFY_SOURCE=2>)
target_link_libraries(mount.9ps PRIVATE OpenSSL::SSL OpenSSL::Crypto -Wl,-z,relro,-z,now)

install(TARGETS mount.9ps RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR} COMPONENT client)
install(FILES ${MOUNT_HELPER_DIR}/mount.9ps.8 DESTINATION ${CMAKE_INSTALL_MANDIR}/man8 COMPONENT client)
# Not with the documents, which minimal systems leave out, such as Ubuntu's
install(PROGRAMS ${PROJECT_SOURCE_DIR}/examples/vec_add.sh ${PROJECT_SOURCE_DIR}/examples/sgemm.py
  ${PROJECT_SOURCE_DIR}/examples/batch.py
  DESTINATION ${CMAKE_INSTALL_DATADIR}/9p-gpu-client/examples COMPONENT client)
install(FILES ${PROJECT_SOURCE_DIR}/examples/sgemm.cpp DESTINATION ${CMAKE_INSTALL_DATADIR}/9p-gpu-client/examples COMPONENT client)
