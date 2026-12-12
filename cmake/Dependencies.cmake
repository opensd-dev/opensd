set(FETCHCONTENT_QUIET OFF CACHE BOOL "Suppress dependency download output")
include(FetchContent)

# Support older dependencies with CMake 4.
if(NOT DEFINED CMAKE_POLICY_VERSION_MINIMUM)
  set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
endif()

# Prefer compatible installations. Keep downloaded sources in the build tree.
find_package(fmt 8 QUIET CONFIG)
if(NOT TARGET fmt::fmt-header-only)
  FetchContent_Declare(fmt
    GIT_REPOSITORY https://github.com/fmtlib/fmt.git
    GIT_TAG 11.0.2
    GIT_PROGRESS TRUE
    GIT_SHALLOW TRUE)
  message(STATUS "Fetching fmt...")
  FetchContent_MakeAvailable(fmt)
  set_property(DIRECTORY "${fmt_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL YES)
endif()

set(PYBIND11_FINDPYTHON ON)
find_package(pybind11 2.10 QUIET CONFIG)
if(NOT TARGET pybind11::embed)
  FetchContent_Declare(pybind11
    GIT_REPOSITORY https://github.com/pybind/pybind11.git
    GIT_TAG v3.0.1
    GIT_PROGRESS TRUE
    GIT_SHALLOW TRUE)
  message(STATUS "Fetching pybind11...")
  FetchContent_MakeAvailable(pybind11)
  set_property(DIRECTORY "${pybind11_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL YES)
endif()

find_package(pugixml QUIET CONFIG)
if(NOT TARGET pugixml::pugixml)
  FetchContent_Declare(pugixml
    GIT_REPOSITORY https://github.com/zeux/pugixml.git
    GIT_TAG 7c66cf7b06c322edfa3811021f915da0041fec0a
    GIT_PROGRESS TRUE)
  message(STATUS "Fetching pugixml...")
  FetchContent_MakeAvailable(pugixml)
  set_property(DIRECTORY "${pugixml_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL YES)
endif()

# CoolProp pins its own dependencies as Git submodules, including Eigen.
set(COOLPROP_STATIC_LIBRARY ON CACHE BOOL "Build static CoolProp library" FORCE)
set(PYTHON_EXECUTABLE "${Python_EXECUTABLE}")
FetchContent_Declare(coolprop
  GIT_REPOSITORY https://github.com/CoolProp/CoolProp.git
  GIT_TAG f6eb03742f9430f8dbf9e5a950b2d914b9edc0d1
  GIT_PROGRESS TRUE
  GIT_SUBMODULES_RECURSE TRUE)
message(STATUS "Fetching CoolProp and its dependencies...")
FetchContent_MakeAvailable(coolprop)
set_property(DIRECTORY "${coolprop_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL YES)
