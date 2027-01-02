# The .deb packages: "cpack -G DEB" in a build for the prefix /usr. packaging/build.sh does that.
set(GPUD_PACKAGE_VERSION "${PROJECT_VERSION}" CACHE STRING "Version of the packages, such as 1.0.0~rc1")

set(PACKAGING_DIR "${CMAKE_CURRENT_SOURCE_DIR}/packaging")
set(DOCUMENTS_DIR "${CMAKE_INSTALL_DATAROOTDIR}/doc")
set(CPACK_COMPONENTS_ALL daemon)
# conanfile.py collects the licenses of the libraries that the programs contain. packaging/build.sh fails without them
set(LICENSES_DIR "${CMAKE_BINARY_DIR}/generators/licenses")
install(FILES packaging/debian/daemon/copyright DESTINATION ${DOCUMENTS_DIR}/9p-gpu COMPONENT daemon)
install(FILES "${LICENSES_DIR}/daemon/THIRD-PARTY-LICENSES" DESTINATION ${DOCUMENTS_DIR}/9p-gpu COMPONENT daemon OPTIONAL)
if(GPUD_BUILD_CLIENT)
  list(APPEND CPACK_COMPONENTS_ALL client)
  install(FILES packaging/debian/client/copyright DESTINATION ${DOCUMENTS_DIR}/9p-gpu-client COMPONENT client)
  install(FILES "${LICENSES_DIR}/client/THIRD-PARTY-LICENSES" DESTINATION ${DOCUMENTS_DIR}/9p-gpu-client
    COMPONENT client OPTIONAL)
endif()

set(CPACK_GENERATOR DEB)
set(CPACK_PACKAGE_VENDOR "Ivan Ryabov")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "")  # Or it is put before the descriptions of both
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/abbyssoul/9p-gpu")
set(CPACK_PACKAGING_INSTALL_PREFIX "${CMAKE_INSTALL_PREFIX}")
set(CPACK_PACKAGE_VERSION "${GPUD_PACKAGE_VERSION}")
set(CPACK_STRIP_FILES ON)
set(CPACK_DEB_COMPONENT_INSTALL ON)
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_RELEASE 1)
set(CPACK_DEBIAN_PACKAGE_MAINTAINER "Ivan Ryabov <abbyssoul@users.noreply.github.com>")
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_CONTROL_STRICT_PERMISSION ON)

set(CPACK_DEBIAN_DAEMON_PACKAGE_NAME 9p-gpu)
set(CPACK_DEBIAN_DAEMON_PACKAGE_SECTION net)
set(CPACK_DEBIAN_DAEMON_PACKAGE_DEPENDS "systemd, openssl")
# Only looked for when a context starts. A driver of OpenCL is needed too, and nobody else can know which
set(CPACK_DEBIAN_DAEMON_PACKAGE_RECOMMENDS "ocl-icd-libopencl1 | libopencl1")
set(CPACK_DEBIAN_DAEMON_PACKAGE_SUGGESTS "9p-gpu-client")
set(CPACK_COMPONENT_DAEMON_DESCRIPTION "GPUs over the network, as files
Exports GPUs of this computer with the 9P protocol and TLS 1.3, in the style of
Plan 9. Other computers mount them, and then compile and run OpenCL kernels by
writing to files.

It needs an OpenCL driver for the GPU, such as that of ROCm or NVIDIA.")
set(CPACK_DEBIAN_DAEMON_PACKAGE_CONTROL_EXTRA
  "${PACKAGING_DIR}/debian/daemon/postinst;${PACKAGING_DIR}/debian/daemon/prerm;${PACKAGING_DIR}/debian/daemon/postrm")

set(CPACK_DEBIAN_CLIENT_PACKAGE_NAME 9p-gpu-client)
set(CPACK_DEBIAN_CLIENT_PACKAGE_SECTION net)
# The same program is in both
set(CPACK_DEBIAN_CLIENT_PACKAGE_CONFLICTS apsiod-client)
set(CPACK_COMPONENT_CLIENT_DESCRIPTION "mount GPUs of other computers
mount.9ps connects the 9P client of the Linux kernel to a server over TLS, which
that can not do by itself. With it, GPUs that 9p-gpud exports are files of this
computer, which needs neither a GPU nor a driver. There are examples.")

set(CPACK_PRE_BUILD_SCRIPTS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/debian-files.cmake")
include(CPack)
