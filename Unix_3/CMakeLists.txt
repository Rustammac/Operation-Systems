cmake_minimum_required(VERSION 3.16)
project(hardlink-dedup LANGUAGES CXX)

find_package(OpenSSL REQUIRED COMPONENTS Crypto)

add_executable(hardlink-dedup main.cpp)
target_compile_features(hardlink-dedup PRIVATE cxx_std_17)
set_target_properties(hardlink-dedup PROPERTIES CXX_EXTENSIONS OFF)
target_compile_options(hardlink-dedup PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(hardlink-dedup PRIVATE OpenSSL::Crypto)

include(CTest)
if(BUILD_TESTING)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME dedup-integration
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_dedup.py"
                "$<TARGET_FILE:hardlink-dedup>")
endif()
