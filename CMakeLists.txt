cmake_minimum_required(VERSION 3.16)
project(matching_engine CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_library(lob INTERFACE)
target_include_directories(lob INTERFACE include)

add_executable(tests tests/order_book_tests.cpp)
target_link_libraries(tests PRIVATE lob)

add_executable(benchmark bench/benchmark.cpp)
target_link_libraries(benchmark PRIVATE lob)

if(MSVC)
  add_compile_options(/W4)
else()
  add_compile_options(-Wall -Wextra)
endif()

enable_testing()
add_test(NAME order_book_tests COMMAND tests)
