# SPDX-License-Identifier: MIT
add_library(SimpliDFS_Immutable STATIC src/utilities/immutable_chunk.cpp)
if(SIMPLIDFS_OBJECT_ONLY)
  add_dependencies(SimpliDFS_Immutable simplidfs_object_sodium)
endif()
target_include_directories(SimpliDFS_Immutable PUBLIC include PRIVATE ${SODIUM_INCLUDE_DIRS})
target_link_libraries(SimpliDFS_Immutable PUBLIC ${SODIUM_LIBRARIES})
target_compile_features(SimpliDFS_Immutable PUBLIC cxx_std_17)
add_executable(simplidfs-object src/simplidfs_object.cpp)
target_link_libraries(simplidfs-object PRIVATE SimpliDFS_Immutable)

if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_program(SIMPLIDFS_PYTHON python3)
  if(NOT SIMPLIDFS_PYTHON)
    message(FATAL_ERROR "The object integration test requires Python 3")
  endif()
  # Link fault injection into a separate test process only.
  add_executable(immutable-object-faults src/simplidfs_object.cpp tests/objects/faults.cpp)
  target_link_libraries(immutable-object-faults PRIVATE SimpliDFS_Immutable
    "-Wl,--wrap=read,--wrap=write,--wrap=close,--wrap=fsync,--wrap=linkat")
  add_test(NAME ImmutableObject
    COMMAND ${SIMPLIDFS_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/tests/objects/test_objects.py
            $<TARGET_FILE:simplidfs-object> $<TARGET_FILE:immutable-object-faults>)
  add_test(NAME ImmutableObjectDependency
    COMMAND ${SIMPLIDFS_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/tests/objects/test_pinned_dependency.py
            ${CMAKE_COMMAND})
  set_tests_properties(ImmutableObject ImmutableObjectDependency PROPERTIES TIMEOUT 150)
endif()
