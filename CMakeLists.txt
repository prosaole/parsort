cmake_minimum_required(VERSION 3.13)
project(parsort C CXX)
execute_process(COMMAND git describe --always --dirty --abbrev=10
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR} OUTPUT_VARIABLE PARSORT_GIT
  OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT PARSORT_GIT)
  # no git (e.g. a GitHub tarball): VERSION is filled in by 'git archive'
  # (export-subst in .gitattributes)
  if(EXISTS ${CMAKE_SOURCE_DIR}/VERSION)
    file(STRINGS ${CMAKE_SOURCE_DIR}/VERSION PARSORT_GIT LIMIT_COUNT 1)
  endif()
  if(NOT PARSORT_GIT OR PARSORT_GIT MATCHES "Format:")
    set(PARSORT_GIT unknown)
  else()
    string(SUBSTRING "${PARSORT_GIT}" 0 10 _h)
    string(REGEX REPLACE "^[0-9a-f]+ " "" _d "${PARSORT_GIT}")
    set(PARSORT_GIT "${_h} (tarball, ${_d})")
  endif()
endif()
add_compile_definitions(PARSORT_GIT="${PARSORT_GIT}")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wextra")
set(CMAKE_CXX_FLAGS_RELEASE "-O2 -g")
set(CMAKE_C_FLAGS_RELEASE "-O2 -g")

option(PARSORT_SANITIZE "Build with ASan/UBSan" OFF)
if(PARSORT_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

find_package(Threads REQUIRED)
find_package(OpenMP REQUIRED)

file(GLOB TLX_SOURCES ${CMAKE_SOURCE_DIR}/third_party/parallel-string-sorting/tlx/tlx/*.cpp
                      ${CMAKE_SOURCE_DIR}/third_party/parallel-string-sorting/tlx/tlx/*/*.cpp)
add_library(tlx_min STATIC ${TLX_SOURCES})
target_include_directories(tlx_min PUBLIC ${CMAKE_SOURCE_DIR}/third_party/parallel-string-sorting/tlx)
target_compile_options(tlx_min PRIVATE -w)
target_link_libraries(tlx_min PUBLIC Threads::Threads)

add_executable(parsort
  src/main.cpp
  src/options.cpp
  src/compare.cpp
  src/io.cpp
  src/md5.cpp
  src/phase.cpp
  src/debug.cpp
  src/tmpfiles.cpp
  src/extsort.cpp
  src/piperead.cpp
  src/keyenc.cpp
  src/engine.cpp
  src/gnulib/strnumcmp.c)
target_include_directories(parsort PRIVATE src)
target_link_libraries(parsort PRIVATE Threads::Threads tlx_min)
if(OpenMP_CXX_FOUND)
  target_link_libraries(parsort PRIVATE OpenMP::OpenMP_CXX)
endif()

enable_testing()
add_test(NAME differential-quick
         COMMAND ${CMAKE_SOURCE_DIR}/test/run-diff.sh $<TARGET_FILE:parsort> quick)

# unit test: normalized key encoding preserves GNU sort order
add_executable(unit_keyenc test/unit_keyenc.cpp src/options.cpp src/compare.cpp
               src/keyenc.cpp src/md5.cpp src/debug.cpp src/phase.cpp src/gnulib/strnumcmp.c)
target_include_directories(unit_keyenc PRIVATE src)
add_test(NAME unit-keyenc-C COMMAND ${CMAKE_COMMAND} -E env LC_ALL=C $<TARGET_FILE:unit_keyenc> 3000)
add_test(NAME unit-keyenc-C.UTF-8 COMMAND ${CMAKE_COMMAND} -E env LC_ALL=C.UTF-8 $<TARGET_FILE:unit_keyenc> 3000)
