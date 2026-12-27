# SPDX-License-Identifier: MIT
# Dependency: libsodium 1.0.19, SPDX-License-Identifier: ISC
# Source commit 26ea6b443361a9a95b0b3541114fb67902c2ce20. The exact offline
# archive command and the upstream copyright notice are in the build guide.
include(ExternalProject)
set(SIMPLIDFS_SODIUM_ARCHIVE "" CACHE FILEPATH "Verified local libsodium source tar")
set(_object_sodium_sha "3f1b5f289699c414ca6c2765686d970f0fce6a9f3840f2d1a8beef9b2bfedf76")

if(NOT EXISTS "${SIMPLIDFS_SODIUM_ARCHIVE}" OR IS_DIRECTORY "${SIMPLIDFS_SODIUM_ARCHIVE}")
  message(FATAL_ERROR "Set SIMPLIDFS_SODIUM_ARCHIVE to the local tar described in docs/immutable-objects.md")
endif()
file(SHA256 "${SIMPLIDFS_SODIUM_ARCHIVE}" _object_sodium_actual)
if(NOT _object_sodium_actual STREQUAL _object_sodium_sha)
  message(FATAL_ERROR "Unexpected libsodium archive SHA-256. See docs/immutable-objects.md")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SIMPLIDFS_SODIUM_ARCHIVE}")

find_program(SIMPLIDFS_OBJECT_MAKE NAMES gmake make)
if(NOT SIMPLIDFS_OBJECT_MAKE)
  message(FATAL_ERROR "The pinned object dependency requires make")
endif()
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()
# Keep compiler inputs and the static library in the same verified build.
# The local URL_HASH also checks the bytes again before extraction.
set(_object_sodium_root "${CMAKE_CURRENT_BINARY_DIR}/object-sodium-${_object_sodium_sha}")
set(SODIUM_INCLUDE_DIRS "${_object_sodium_root}/include")
set(SODIUM_LIBRARIES "${_object_sodium_root}/lib/libsodium.a")
ExternalProject_Add(simplidfs_object_sodium
  PREFIX "${_object_sodium_root}"
  URL "${SIMPLIDFS_SODIUM_ARCHIVE}"
  URL_HASH "SHA256=${_object_sodium_sha}"
  UPDATE_COMMAND ""
  PATCH_COMMAND ""
  BUILD_IN_SOURCE TRUE
  CONFIGURE_COMMAND "${CMAKE_COMMAND}" -E env "CC=${CMAKE_C_COMPILER}"
    <SOURCE_DIR>/configure --disable-shared --enable-static
    --prefix=<INSTALL_DIR> --libdir=<INSTALL_DIR>/lib
  BUILD_COMMAND "${SIMPLIDFS_OBJECT_MAKE}" -j2
    COMMAND "${SIMPLIDFS_OBJECT_MAKE}" install
  BUILD_BYPRODUCTS "${SODIUM_LIBRARIES}"
  INSTALL_COMMAND ""
  LOG_CONFIGURE ON
  LOG_BUILD ON
)
