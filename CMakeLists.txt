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

# Built-in test executables use their own CWD sandboxes (marker files plus
# data/) created below, so running ctest never touches the repository's
# data/ directory, regardless of the IDE working directory.

function(civic_enable_warnings target_name)
    if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target_name} PRIVATE -Wall -Wextra -pedantic)
    endif()
endfunction()

# Create a disposable working directory that looks like a project root to
# storage.c (CMakeLists.txt, include/bank.h and data/ must exist). The
# storage tests run inside this directory, never in the source tree.
function(civic_make_sandbox test_name out_var)
    set(_sandbox "${CMAKE_CURRENT_BINARY_DIR}/test_sandboxes/${test_name}")
    file(REMOVE_RECURSE "${_sandbox}")
    file(MAKE_DIRECTORY "${_sandbox}/include" "${_sandbox}/data")
    file(WRITE "${_sandbox}/CMakeLists.txt" "marker file for CWD sandbox\n")
    file(WRITE "${_sandbox}/include/bank.h" "/* marker file for CWD sandbox */\n")
    set(${out_var} "${_sandbox}" PARENT_SCOPE)
endfunction()

# Test executables are not part of the official ten-file build.
option(CIVIC_BUILD_TESTS "Build all test executables" ON)
if (CIVIC_BUILD_TESTS)
    enable_testing()

    # A-side unit tests. test_framework.c supplies inert stubs for B/C and
    # storage, so it links only Member A's sources.
    add_executable(test_framework tests/test_framework.c ${CIVIC_A_SOURCES})
    target_include_directories(test_framework PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    civic_enable_warnings(test_framework)
    add_test(NAME framework_smoke COMMAND test_framework)

    # UI helpers only: no B/C symbols are needed.
    add_executable(test_ui_input tests/test_ui_input.c src/ui.c)
    target_include_directories(test_ui_input PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    civic_enable_warnings(test_ui_input)
    add_test(NAME ui_input COMMAND test_ui_input)

    # Tick-driver tests link Member A's sources only; the test file itself
    # supplies small test doubles for Member B/C symbols.
    add_executable(test_tick_order tests/test_tick_order.c ${CIVIC_A_SOURCES})
    target_include_directories(test_tick_order PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    civic_enable_warnings(test_tick_order)
    add_test(NAME tick_order COMMAND test_tick_order)

    # Window/scheduling tests (Member B logic exercised through public helpers).
    add_executable(test_window_schedule tests/test_window_schedule.c ${CIVIC_CORE_SOURCES})
    target_include_directories(test_window_schedule PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    civic_enable_warnings(test_window_schedule)
    civic_make_sandbox(window_schedule window_schedule_sandbox)
    add_test(NAME window_schedule COMMAND test_window_schedule
             WORKING_DIRECTORY "${window_schedule_sandbox}")

    # Elevator tick/entry/maintenance tests (Member C logic).
    add_executable(test_elevator tests/test_elevator.c ${CIVIC_CORE_SOURCES})
    target_include_directories(test_elevator PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    civic_enable_warnings(test_elevator)
    civic_make_sandbox(elevator elevator_sandbox)
    add_test(NAME elevator COMMAND test_elevator
             WORKING_DIRECTORY "${elevator_sandbox}")

    # Audit formula tests (Member B logic).
    add_executable(test_audit tests/test_audit.c ${CIVIC_CORE_SOURCES})
    target_include_directories(test_audit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    civic_enable_warnings(test_audit)
    civic_make_sandbox(audit audit_sandbox)
    add_test(NAME audit COMMAND test_audit
             WORKING_DIRECTORY "${audit_sandbox}")

    # Snapshot validation, persistence and log tests (Member C logic).
    add_executable(test_storage tests/test_storage.c ${CIVIC_CORE_SOURCES})
    target_include_directories(test_storage PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    civic_enable_warnings(test_storage)
    civic_make_sandbox(storage storage_sandbox)
    add_test(NAME storage COMMAND test_storage
             WORKING_DIRECTORY "${storage_sandbox}")

    # End-to-end tick pipeline, closing boundary and mixed lifecycle.
    add_executable(test_system tests/test_system.c ${CIVIC_CORE_SOURCES})
    target_include_directories(test_system PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    civic_enable_warnings(test_system)
    civic_make_sandbox(system system_sandbox)
    add_test(NAME system COMMAND test_system
             WORKING_DIRECTORY "${system_sandbox}")
endif()
