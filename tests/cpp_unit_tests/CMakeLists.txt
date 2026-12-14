find_package(Catch2 3 QUIET CONFIG)
if(NOT TARGET Catch2::Catch2WithMain)
  if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
  endif()
  FetchContent_Declare(Catch2
    URL https://github.com/catchorg/Catch2/archive/refs/tags/v3.16.0.tar.gz
    URL_HASH SHA256=0957cae5821b17ce07f0833aaa52b5137643a8382203221f363a8303c109af34)
  message(STATUS "Fetching Catch2 for C++ unit tests...")
  FetchContent_MakeAvailable(Catch2)
  set_property(DIRECTORY "${catch2_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL YES)
endif()

set(TEST_NAMES
  test_hslab_boundaries
  test_string_utils
)

foreach(test IN LISTS TEST_NAMES)
  add_executable(${test} ${test}.cpp)
  target_link_libraries(${test} PRIVATE Catch2::Catch2WithMain opensd_core)
  add_test(NAME ${test} COMMAND ${test})
endforeach()
