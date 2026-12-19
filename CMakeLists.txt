cmake_minimum_required(VERSION 3.13)
project(parsort C CXX)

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

add_executable(parsort
  src/main.cpp
  src/options.cpp
  src/compare.cpp
  src/io.cpp
  src/gnulib/strnumcmp.c)
target_include_directories(parsort PRIVATE src)
target_link_libraries(parsort PRIVATE Threads::Threads)
if(OpenMP_CXX_FOUND)
  target_link_libraries(parsort PRIVATE OpenMP::OpenMP_CXX)
endif()

enable_testing()
add_test(NAME differential-quick
         COMMAND ${CMAKE_SOURCE_DIR}/test/run-diff.sh $<TARGET_FILE:parsort> quick)
