cmake_minimum_required(VERSION 3.16)
project(Jaco VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(JACO_ENABLE_LLVM "Build the LLVM backend (requires LLVM)" OFF)

set(JACO_RUNTIME_SOURCES
    src/Common.cpp
    src/Lexer.cpp
    src/BytecodeIO.cpp
    src/Diagnostics.cpp
    src/Parser.cpp
    src/Compiler.cpp
    src/Value.cpp
    src/Gc.cpp
    src/Vm.cpp
    src/Builtins.cpp
    src/Ffi.cpp
    src/Project.cpp
    src/AsmBackend.cpp
    src/LlvmBackend.cpp
    src/Embed.cpp
)

add_library(jaco_runtime STATIC ${JACO_RUNTIME_SOURCES})
target_include_directories(jaco_runtime PUBLIC include)
target_compile_features(jaco_runtime PUBLIC cxx_std_17)

add_executable(jaco src/Main.cpp)
target_link_libraries(jaco PRIVATE jaco_runtime)
target_compile_features(jaco PRIVATE cxx_std_17)

if (JACO_ENABLE_LLVM)
    find_package(LLVM REQUIRED CONFIG)
    target_include_directories(jaco_runtime PRIVATE ${LLVM_INCLUDE_DIRS})
    target_compile_definitions(jaco_runtime PRIVATE JACO_ENABLE_LLVM)
    target_link_libraries(jaco_runtime PRIVATE LLVM)
endif()

enable_testing()
find_package(Python3 COMPONENTS Interpreter)
if (Python3_Interpreter_FOUND)
    add_test(NAME jaco-tests
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_tests.py $<TARGET_FILE:jaco>)
    add_test(NAME jaco-error-tests
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_error_tests.py $<TARGET_FILE:jaco>)
endif()

find_program(CLANG_EXECUTABLE clang)
if (Python3_Interpreter_FOUND AND CLANG_EXECUTABLE)
    add_test(NAME jaco-differential
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/differential.py $<TARGET_FILE:jaco>)
endif()

add_executable(embed_test tests/embed_test.cpp)
target_link_libraries(embed_test PRIVATE jaco_runtime)
add_test(NAME jaco-embed COMMAND embed_test)
