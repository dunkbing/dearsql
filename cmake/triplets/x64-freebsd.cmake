set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_CMAKE_SYSTEM_NAME FreeBSD)

# minio-cpp 0.4.0 uses sockaddr_in without <netinet/in.h>, which linux pulls in through other
# headers and freebsd does not; drop when the port includes it
if(PORT STREQUAL "minio-cpp")
    set(VCPKG_CXX_FLAGS "-include netinet/in.h")
    set(VCPKG_C_FLAGS "")
endif()
