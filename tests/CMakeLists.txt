cmake_minimum_required(VERSION 3.10)
project(AgentCTests)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include_directories(${CMAKE_SOURCE_DIR})

# Core library tests (allocator, container, cursor, string architecture)
add_executable(reflect_tests alloc_tests.cpp container_tests.cpp test_main.cpp string_architecture_tests.cpp root1_resource_broker_tests.cpp)
target_link_libraries(reflect_tests reflect gtest_main pthread)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(root1_inbox_child root1_inbox_child.cpp)
    target_link_libraries(root1_inbox_child PRIVATE reflect)
    target_sources(reflect_tests PRIVATE root1_remote_inbox_tests.cpp)
    target_compile_definitions(reflect_tests PRIVATE ROOT1_INBOX_CHILD="$<TARGET_FILE:root1_inbox_child>")
    add_dependencies(reflect_tests root1_inbox_child)
endif()
add_test(NAME reflect_tests COMMAND reflect_tests)
