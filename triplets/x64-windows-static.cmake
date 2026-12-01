# Overlay of vcpkg's x64-windows-static triplet that pins the compiler toolset.
#
# The projects are built with PlatformToolset v143. Without this, vcpkg builds the dependencies
# with the newest toolset installed; on a machine that also has a newer Visual Studio (GitHub's
# windows-latest has VS 2026) the libraries then call STL helpers the v143 runtime library lacks,
# e.g. "unresolved external symbol __std_rotate" when linking against gtest.
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE static)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_PLATFORM_TOOLSET v143)
