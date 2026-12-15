cmake_minimum_required(VERSION 3.20)
project(heisentrap CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "heisentrap needs Linux with glibc. On Windows, build it inside WSL.")
endif()
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
find_package(Threads REQUIRED)

# The tool looks for the runtime library in its own folder.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

set(map ${CMAKE_SOURCE_DIR}/src/runtime/exports.map)
add_library(runtime SHARED src/runtime/scheduler.cpp src/runtime/hooks_pthread.cpp src/runtime/hooks_memory.cpp)
set_target_properties(runtime PROPERTIES OUTPUT_NAME heisentrap LINK_DEPENDS ${map})
target_compile_options(runtime PRIVATE -Wall -Wextra)
target_link_options(runtime PRIVATE -Wl,--version-script=${map})

add_executable(heisentrap src/cli/main.cpp src/cli/runner.cpp src/cli/trace.cpp src/cli/shrink.cpp src/cli/report.cpp)
target_compile_options(heisentrap PRIVATE -Wall -Wextra)
add_dependencies(heisentrap runtime)

# Instruments a target: ThreadSanitizer's compiler pass, but heisentrap's library.
function(heisentrap_instrument target)
  target_compile_options(${target} PRIVATE -fsanitize=thread -g)
  target_link_libraries(${target} PRIVATE runtime)
endfunction()

# Each example is built twice: normally (to see how rarely it fails) and instrumented.
file(GLOB examples CONFIGURE_DEPENDS examples/*.cpp)
foreach(source ${examples})
  get_filename_component(name ${source} NAME_WE)
  add_executable(plain_${name} ${source})
  add_executable(${name} ${source})
  heisentrap_instrument(${name})
  foreach(target plain_${name} ${name})
    target_compile_options(${target} PRIVATE -UNDEBUG)  # the examples rely on assert
    target_link_libraries(${target} PRIVATE Threads::Threads)
    set_target_properties(${target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/examples)
  endforeach()
endforeach()

enable_testing()
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(NAME end_to_end COMMAND Python3::Interpreter ${CMAKE_SOURCE_DIR}/tests/test_heisentrap.py ${CMAKE_BINARY_DIR})
