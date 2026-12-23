# 市民服务中心多资源调度与运行审计模拟系统（方案 E）的 CMake 构建配置。
# 结构约定：
#   - 正式可执行文件 civic_scheduler 由 src/main.c 和 A/B/C/D 四位成员负责的
#     九个模块源文件组成，一共十个源文件；测试文件不进入正式构建。
#   - 语言标准固定为 ISO C99 并禁止编译器扩展，与课程要求的
#     -std=c99 -Wall -Wextra -pedantic-errors 保持一致。
#   - 测试统一注册到 CTest；需要读写数据的测试在构建目录下的独立沙箱中运行，
#     不会触碰源码树里的 data/ 目录。
cmake_minimum_required(VERSION 3.10)
project(civic_service_center_scheduler C)

# 只接受 ISO C99：C_STANDARD_REQUIRED 拒绝编译器回退到更旧的 C 标准，
# C_EXTENSIONS OFF 关闭 GNU 扩展（效果相当于 -std=c99 而不是 -std=gnu99），
# 避免代码无意间依赖 GCC/MSVC 的方言而无法在其他环境编译。
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# 正式可执行文件的源文件分组，变量名沿用早期分类，成员分工以本注释为准：
# 成员 A 负责状态、输入输出、请求管理与 tick 驱动（state/ui/request/sim）；
# 成员 B 负责窗口与调度（window/schedule）；成员 C 负责持久化（storage）；
# 成员 D 负责电梯与审计（elevator/audit）；下方 B/C 变量列表仍含旧归类文件。
# 新增或删减正式源文件时必须同步修改这里，保证正式构建恰为冻结的十个文件。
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
# 把上述源文件列表合并为一个列表，供正式程序以及需要真实 B/C/D 模块的集成测试复用；
# 仅链接 A 模块的单元测试不会使用这个列表，而是只引用 CIVIC_A_SOURCES。
set(CIVIC_CORE_SOURCES ${CIVIC_A_SOURCES} ${CIVIC_B_SOURCES} ${CIVIC_C_SOURCES})

# 正式程序：入口为 src/main.c，加上全部九个业务/基础模块源文件。
add_executable(civic_scheduler src/main.c ${CIVIC_CORE_SOURCES})
target_include_directories(civic_scheduler PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
# 对 GNU/Clang 打开完整常用警告，尽早暴露未使用参数、符号比较、隐式类型转换等问题；
# MSVC 不识别这些选项，因此只在 GNU/Clang 系列编译器下添加（PRIVATE 限定只影响本目标）。
if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(civic_scheduler PRIVATE -Wall -Wextra -pedantic)
endif()

# 内置测试可执行文件各自使用本文件下方创建的独立工作目录沙箱（包含标记文件与
# data/ 目录），因此无论 IDE 或 ctest 从哪个目录启动测试，都不会读写仓库真实的
# data/ 目录，也不会因当前目录不同而找错工程根。

# 为指定测试目标添加与正式程序一致的编译警告选项。
# 参数 target_name：已由 add_executable 创建的测试目标名；
# 仅在 GNU/Clang 下生效，其它编译器静默跳过（不产生无效选项）。
function(civic_enable_warnings target_name)
    if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target_name} PRIVATE -Wall -Wextra -pedantic)
    endif()
endfunction()

# 创建一个“看起来像工程根目录”的一次性沙箱目录，供 storage.c 与集成测试使用：
# storage.c 通过当前目录（或程序所在目录）中是否同时存在 CMakeLists.txt 与
# include/bank.h 来定位工程根，并在其下读写 data/ 下的快照和日志。
# 参数 test_name：沙箱名称，同时作为测试名；out_var：接收沙箱绝对路径的父作用域变量。
# 每次配置都会先删除再重建该目录（位于构建目录的 test_sandboxes/ 下），
# 因此测试初始状态固定，且永远不会在源码树里生成 data/ 文件。
function(civic_make_sandbox test_name out_var)
    set(_sandbox "${CMAKE_CURRENT_BINARY_DIR}/test_sandboxes/${test_name}")
    # 删除上次配置/测试留下的内容，保证每次都是全新沙箱。
    file(REMOVE_RECURSE "${_sandbox}")
    # data/ 目录必须预先存在：storage.c 保存时直接在其中写快照和日志。
    file(MAKE_DIRECTORY "${_sandbox}/include" "${_sandbox}/data")
    # 两个标记文件只需存在且内容无关紧要；bank.h 用合法注释包裹，避免被认为是坏头文件。
    file(WRITE "${_sandbox}/CMakeLists.txt" "marker file for CWD sandbox\n")
    file(WRITE "${_sandbox}/include/bank.h" "/* marker file for CWD sandbox */\n")
    # 通过父作用域变量把路径带回调用处，供 add_test 的 WORKING_DIRECTORY 使用。
    set(${out_var} "${_sandbox}" PARENT_SCOPE)
endfunction()

# 测试目标不属于正式十文件构建，默认开启以便直接运行 ctest；
# 如只需提交用正式程序，可用 -DCIVIC_BUILD_TESTS=OFF 关闭全部测试目标。
option(CIVIC_BUILD_TESTS "Build all test executables" ON)
if (CIVIC_BUILD_TESTS)
    # 注册测试并生成 ctest 所需的配置；下面每个 add_test 都对应一个测试可执行文件。
    enable_testing()

    # A 模块框架冒烟测试（状态默认值、UI 格式化、请求校验/释放/超时/老化、sim 驱动）。
    # test_framework.c 自己提供了非 A 模块的空桩函数，所以只链接 A 的四个源文件，
    # 不把真实 B/C/D 行为带入本测试。
    add_executable(test_framework tests/test_framework.c ${CIVIC_A_SOURCES})
    target_include_directories(test_framework PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    civic_enable_warnings(test_framework)
    add_test(NAME framework_smoke COMMAND test_framework)

    # 控制台输入辅助函数测试：只依赖 src/ui.c，不需要 B/C/D 符号。
    add_executable(test_ui_input tests/test_ui_input.c src/ui.c)
    target_include_directories(test_ui_input PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    civic_enable_warnings(test_ui_input)
    add_test(NAME ui_input COMMAND test_ui_input)

    # tick 驱动顺序与边界测试：只链接 A 的源文件；测试文件为 B/C/D 符号提供最小替身，
    # 用来观察 window_account_tick、window_complete_services、schedule_dispatch、
    # elevator_tick 的调用顺序、调用次数和收厅时刻，不验证真实 B/C/D 业务规则。
    add_executable(test_tick_order tests/test_tick_order.c ${CIVIC_A_SOURCES})
    target_include_directories(test_tick_order PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    civic_enable_warnings(test_tick_order)
    add_test(NAME tick_order COMMAND test_tick_order)

    # 窗口与调度测试（B 模块逻辑，通过公开命令级函数驱动）。
    # 会加载/保存快照，因此在独立沙箱工作目录中运行，避免写入源码树 data/。
    add_executable(test_window_schedule tests/test_window_schedule.c ${CIVIC_CORE_SOURCES})
    target_include_directories(test_window_schedule PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    civic_enable_warnings(test_window_schedule)
    civic_make_sandbox(window_schedule window_schedule_sandbox)
    add_test(NAME window_schedule COMMAND test_window_schedule
             WORKING_DIRECTORY "${window_schedule_sandbox}")

    # 电梯推进/录入/检修测试（D 模块逻辑），同样在独立沙箱中运行。
    add_executable(test_elevator tests/test_elevator.c ${CIVIC_CORE_SOURCES})
    target_include_directories(test_elevator PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    civic_enable_warnings(test_elevator)
    civic_make_sandbox(elevator elevator_sandbox)
    add_test(NAME elevator COMMAND test_elevator
             WORKING_DIRECTORY "${elevator_sandbox}")

    # 审计统计公式测试（D 模块逻辑，覆盖平均等待、利用率、分业务统计等口径）；
    # 使用全量核心源文件并运行在沙箱中，防止初始化/保存逻辑误写源码树。
    add_executable(test_audit tests/test_audit.c ${CIVIC_CORE_SOURCES})
    target_include_directories(test_audit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    civic_enable_warnings(test_audit)
    civic_make_sandbox(audit audit_sandbox)
    add_test(NAME audit COMMAND test_audit
             WORKING_DIRECTORY "${audit_sandbox}")

    # 快照校验、持久化与日志测试（C 模块逻辑）：沙箱提供模拟工程根和 data/，
    # 以便 storage.c 在隔离目录中完成保存、加载、损坏文件拒绝等场景。
    add_executable(test_storage tests/test_storage.c ${CIVIC_CORE_SOURCES})
    target_include_directories(test_storage PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    civic_enable_warnings(test_storage)
    civic_make_sandbox(storage storage_sandbox)
    add_test(NAME storage COMMAND test_storage
             WORKING_DIRECTORY "${storage_sandbox}")

    # 端到端集成测试：完整 tick 流水线、收厅边界以及混合业务生命周期；
    # 链接全部核心模块并在沙箱中运行，验证 A/B/C/D 协同行为。
    add_executable(test_system tests/test_system.c ${CIVIC_CORE_SOURCES})
    target_include_directories(test_system PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    civic_enable_warnings(test_system)
    civic_make_sandbox(system system_sandbox)
    add_test(NAME system COMMAND test_system
             WORKING_DIRECTORY "${system_sandbox}")
endif()
