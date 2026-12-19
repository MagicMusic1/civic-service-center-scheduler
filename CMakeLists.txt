cmake_minimum_required(VERSION 3.10)
project(civic_service_center_scheduler C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# Official executable: exactly the ten source files of the frozen module layout.
set(CIVIC_CORE_SOURCES
    src/state.c
    src/ui.c
    src/request.c
    src/sim.c
    src/window.c
    src/schedule.c
    src/audit.c
    src/elevator.c
    src/storage.c
)

add_executable(civic_scheduler src/main.c ${CIVIC_CORE_SOURCES})
target_include_directories(civic_scheduler PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(civic_scheduler PRIVATE -Wall -Wextra -pedantic)
endif()

# Run-configuration note: Member C's storage module must resolve data/
# without guessing the IDE working directory (CLion and Dev-C++ differ).
# For this framework phase the placeholder storage does not touch files.

# Separate test executable. It is not part of the official ten-file build.
option(CIVIC_BUILD_TESTS "Build framework smoke tests" ON)
if (CIVIC_BUILD_TESTS)
    enable_testing()
    add_executable(test_framework tests/test_framework.c ${CIVIC_CORE_SOURCES})
    target_include_directories(test_framework PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(test_framework PRIVATE -Wall -Wextra -pedantic)
    endif()
    add_test(NAME framework_smoke COMMAND test_framework)
endif()
