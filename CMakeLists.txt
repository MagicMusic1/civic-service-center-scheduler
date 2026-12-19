cmake_minimum_required(VERSION 3.10)
project(civic_service_center_scheduler C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# Official executable: exactly the ten source files of the frozen module layout.
set(CIVIC_A_SOURCES
    src/state.c
    src/ui.c
    src/request.c
    src/sim.c
)
set(CIVIC_B_SOURCES
    src/window.c
    src/schedule.c
    src/audit.c
)
set(CIVIC_C_SOURCES
    src/elevator.c
    src/storage.c
)
set(CIVIC_CORE_SOURCES ${CIVIC_A_SOURCES} ${CIVIC_B_SOURCES} ${CIVIC_C_SOURCES})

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

    # UI helpers only: no B/C symbols are needed.
    add_executable(test_ui_input tests/test_ui_input.c src/ui.c)
    target_include_directories(test_ui_input PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(test_ui_input PRIVATE -Wall -Wextra -pedantic)
    endif()
    add_test(NAME ui_input COMMAND test_ui_input)

    # Tick-driver tests link Member A's sources only; the test file itself
    # supplies small test doubles for Member B/C symbols.
    add_executable(test_tick_order tests/test_tick_order.c ${CIVIC_A_SOURCES})
    target_include_directories(test_tick_order PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(test_tick_order PRIVATE -Wall -Wextra -pedantic)
    endif()
    add_test(NAME tick_order COMMAND test_tick_order)
endif()
