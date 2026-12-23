# 市民服务中心多资源调度与运行审计模拟系统

> 窗口排队 + 简化电梯引导（C 语言课程综合实践项目）

当前状态：**规则冻结 v1.1 的 A/B/C/D 全部模块均已实现并通过测试**。`main` 分支保持可编译、可运行。规则依据见[规则冻结_v1.1.md](规则冻结_v1.1.md)。

## 项目内容

本项目模拟一个 5 层市民服务中心的一楼办事大厅：4 个服务窗口 W1–W4 受理社保、医保、户政和企业服务/综合专窗四类业务，1 部客梯 E1 按操作员登记的引导任务独立运行。

- **业务请求录入**：业务类型、到达时间、紧急程度，最多 500 条；到达时间必须是 08:00–18:00 之间的整分钟。
- **窗口状态管理**：空闲、办理中、暂停、检修；支持办理中暂停待生效、待生效暂停取消、恢复、开始/结束检修，窗口不可用时其等待请求自动改派。
- **调度规则**：按业务技能匹配，按“工作量 → 队列长度 → 窗口编号”分配窗口；同窗口按有效紧急程度（等待每满 10 分钟 +1，封顶 3）、到达时间、编号选择下一条；等待满 30 分钟的超时请求不再参与调度。
- **电梯引导（简化版）**：操作员登记引导任务的目标楼层、方向与占用状态，容量 8 人；只做任务级状态机，不做轿厢或楼层物理仿真。
- **异常处理**：窗口暂停、电梯检修、电梯超载（记录超载次数并拒绝）、请求等待超时、18:00 停止新录入、收厅冻结。
- **审计统计**：平均等待时间、最长等待时间（仅统计 DONE 样本）、窗口利用率、总利用率、电梯空驶次数、超载次数，以及按业务类型的 DONE/TIMEOUT/平均等待。
- **文件保存**：`data/requests.txt` 请求快照、`data/resources.txt` 资源快照、`data/run.log` 追加运行日志；两个快照文件必须成对存在并通过校验才能恢复。

系统使用虚拟时钟（1 tick = 5 秒，1 分钟 = 12 tick）统一推进窗口排队与电梯运行，不跨日。08:00 对应 tick 0，18:00 对应 tick 7200。`18:00` 起不再接受新请求和新引导任务；每个 tick 末尾检查，只有时间已到 18:00 且没有未完成请求（SCHEDULED/WAITING/SERVING）和未完成引导任务（WAITING/RUNNING）时才自动收厅。收厅后只允许查看、审计、保存和退出。

本项目只做教学模拟，不接入真实政务或银行业务，不采集姓名、证件号、手机号、金额等个人信息，不使用随机推荐或 AI，也不包含多线程、动画、地图、账户或真实交易。

## 实现状态

| 模块 | 负责人 | 文件 | 实现内容 |
|---|---|---|---|
| 公共接口与共享状态 | A | `include/bank.h`、`src/state.c` | 常量、数据结构、函数声明与模块契约；新营业日状态初始化 |
| 请求管理与输入辅助 | A | `src/request.c`、`src/ui.c` | 请求录入校验与列表、按时间释放、等待超时、有效紧急度与排序、时间/整数/范围输入校验 |
| 主流程与时钟 | A | `src/sim.c`、`src/main.c` | tick 驱动顺序、收厅判定、主菜单与各子菜单分发；启动时定位工程根 |
| 窗口与调度 | B | `src/window.c`、`src/schedule.c` | 窗口状态机与计时、待生效暂停/取消/改派、调度分配与开始办理、窗口菜单 |
| 文件保存与运行日志 | C | `src/storage.c` | 快照成对读写与校验、启动恢复、路径定位、追加日志、数据管理菜单 |
| 电梯引导与运行审计 | D | `src/elevator.c`、`src/audit.c` | 简化电梯状态机、任务录入/超载/检修、电梯菜单、审计汇总与报表 |

源码规模（含空行与注释）：10 个 `src/*.c` 共 4,772 行，`include/bank.h` 522 行；C 测试文件与测试辅助头共 4,090 行（不含 `tests/independent_v2/` 下的独立验收脚本）。

> 2026-12-23 分工调整：成员为 A 赵博闻、B 李晟尉、C 吴泽楷、D 张晓琳（新增）。D 接手原 B 负责的 `src/audit.c` 与原 C 负责的 `src/elevator.c`；B 保留 `src/window.c`、`src/schedule.c`，C 保留 `src/storage.c`，A 负责的文件不变。各人对自己模块的正式代码、测试与说明负责；逐文件、逐函数的划分见 [代码块拆分.md](代码块拆分.md)。

### 运行行为摘要

- 主菜单：`1` 请求管理、`2` 推进时间、`3` 窗口管理、`4` 审计统计、`5` 电梯引导、`6` 数据管理、`0` 退出。（说明：本次只更新说明文档；程序英文界面中的分组字母暂未改动，例如 `Audit statistics (B)`、`Elevator guidance (C)`，负责人以上表四人分工为准。）
- 每个 tick 的固定顺序：窗口计时 `window_account_tick` → `nowTick++` → 释放到期请求 `req_release_due` → 办结到期业务 `window_complete_services` → 等待超时 `req_timeout_waiting` → 调度 `schedule_dispatch` → 电梯 `elevator_tick` → 收厅判定。
- 保存时机：请求录入成功并完成当次调度后保存一次；推进时间结束后（即使被收厅提前中断）保存一次；窗口命令、引导任务录入、电梯检修起止成功后各保存一次。失败的输入/操作只记日志，不保存。
- 日志：`data/run.log` 按 `[HH:MM:SS] 事件 字段=值` 追加，时间由虚拟时钟换算。
- `storage.c` 每次操作都通过当前工作目录或程序路径向上查找同时包含 `CMakeLists.txt` 和 `include/bank.h` 的工程根，再读写该根目录下的 `data/`。因此 CLion 从构建目录运行、Dev-C++ 从源码目录运行，都能读写项目根下的同一份数据；如果把 exe 单独复制到工程树外运行且当前目录也不是工程目录，程序会明确报错而不是悄悄读写别处。

## 测试与验证

测试分为 8 个独立程序，CMake 为每个测试创建独立的 CWD 沙箱（含工程标记文件和 `data/` 目录），运行 `ctest` 不会改动仓库的 `data/`：

| 测试程序 | 检查数 | 覆盖内容 |
|---|---:|---|
| `test_framework` | 249 | A 侧框架单元测试：状态、请求校验/释放/超时/老化排序、时钟格式化、主循环分发等（窗口/电梯等依赖用测试桩） |
| `test_ui_input` | 32 | 输入去空白、整数/范围循环、超长行、EOF、`HH:MM` 解析 |
| `test_tick_order` | 106 | tick 顺序与调用次数、收厅边界（窗口/电梯等依赖用测试桩） |
| `test_window_schedule` | 204 | 窗口合法/非法转移、待生效暂停/取消/改派、调度平局与老化排序、T22 老化不绕过超时 |
| `test_elevator` | 218 | 电梯任务校验顺序、超载、空驶计数、同层/上下行、满载/容量、FIFO、检修、500 上限与 18:00 截止 |
| `test_audit` | 151 | 仅 DONE 样本的等待统计、窗口/总利用率分母、零分母 N/A、按业务类型统计、手算时间线 |
| `test_storage` | 174 | T18 缺失/截断/格式错误/校验失败不装半份数据、复杂快照往返、MOVING_EMPTY/MOVING_LOADED/DAY_CLOSED 快照、日志时间戳 |
| `test_system` | 169 | 收厅边界 T16、18:00 到达请求、分钟内收厅、SERVING 不超时、混合请求/电梯生命周期与审计 |

合计 **1303 个检查，全部通过**。本机实测：

- GCC 15.2.0（CLion 2026.2.2 内置 MinGW）与 GCC 9.2.0（Embarcadero Dev-C++ 6.3 的 TDM-GCC-64）均以 `-std=c99 -Wall -Wextra -pedantic-errors` 编译 10 个主程序源文件和 8 个测试目标，无警告；两侧测试输出均为 0 failure(s)。
- CMake 4.3.1 + Ninja + GCC 15.2.0：配置并构建主程序与 8 个测试目标成功；`ctest` 在独立构建目录与 CLion 构建目录的结果均为 `100% tests passed, 0 tests failed out of 8`。
- CLion 2026.2.2：完整代码重新加载 CMake 后构建并运行，交互完成请求录入（SOCIAL、08:00、加急）→窗口列表→审计→电梯列表→保存→退出，退出码 0；`ctest --test-dir cmake-build-debug` 为 8/8 Passed。
- Embarcadero Dev-C++ 6.3：打开 `civic_scheduler.dev` 后项目树列出 10 个单元，F9 重新编译完整工程成功（输出约 388 KB，1.34s），F10 启动主菜单（无快照时按新营业日启动）并以返回码 0 退出。
- 交互脚本 `tests/cli_smoke_input.txt` 在干净 `data/` 下用 GCC 15 与 GCC 9 两版可执行文件各跑一遍，退出码均为 0，覆盖请求录入、窗口暂停/取消/检修、时间推进、电梯任务、审计、保存/重载/日志、18:00 收厅及收厅后拒绝；结束后 `data/requests.txt` 显示 2 条 DONE 请求，`resources.txt` 为 `nowTick 7200`、`dayClosed 1`。

- 截图/答辩演示脚本 `tests/screenshot_demo_input.txt`（39 行）在干净 `data/` 下用 GCC 15 与 GCC 9 两版可执行文件各跑一遍，退出码均为 0，两版输出逐字节一致（194 行，标准错误为空）；审计结果为 DONE=5、TIMEOUT=0、平均等待 1.20 分钟、最长等待 6.00 分钟、电梯空驶 1 次，详见 [tests/截图测试样例说明.md](tests/截图测试样例说明.md)。

- 独立验收测试样例 v2：`tests/independent_v2/run_independent_tests_v2.py`（914 行，外部提供、原样收入）在两套 GCC 环境下各运行一次，退出码均为 0，均 10/10 项通过；白盒/性质检查 1,165,985 个、0 失败，5 天确定性模糊测试完成 692 个请求、记录 596 次超时、55 次保存/重载往返；两份原始输出逐字节一致（964 字节）。该脚本仅用于独立验证，不参与 CMake/Dev-C++ 构建；测试样例、原始输出和可直接写入报告的文字见 [tests/独立验收测试样例说明_v2.md](tests/独立验收测试样例说明_v2.md)。

### 已知限制与环境说明

- 本机安装的 Dev-C++ 是 **6.3（TDM-GCC 9.2.0）**，不是课程模板示例中的 Dev-C++ 5.4.0 / MinGW 4.7.2；5.4.0 未安装也未验证。6.3 通过不等同于 5.4.0 通过，若需在 5.4.0 上提交应另做实测。
- 程序界面、菜单、提示、日志和读写文件中的协议字段均为英文 ASCII，避免旧编译器/控制台编码问题；源代码为 UTF-8（无 BOM），请用支持 UTF-8 的编辑器打开。
- 开发环境和编译产物不提交到 Git；快照和日志在运行时生成，`data/` 下只跟踪 `.gitkeep`。
- 课程报告与答辩视频尚未包含在本仓库中；答辩演示文稿见 [docs/综合实践答辩PPT.pptx](docs/综合实践答辩PPT.pptx)（当前仍为分工调整前的 3 人版，待同步为 4 人版）。

## 文档

| 文档 | 内容 |
|---|---|
| [项目内容与框架.docx](docs/项目内容与框架.docx) | 面向报告/答辩的项目内容、框架结构、模块边界、实现与验证说明 |
| [综合实践答辩PPT.pptx](docs/综合实践答辩PPT.pptx) | 答辩演示文稿（13 页，分工调整前的 3 人版，待同步为 4 人版） |
| [devcpp-fullscreen-run.png](docs/screenshots/devcpp-fullscreen-run.png) | Dev-C++ 6.3 全屏运行截图（`src/sim.c` 的 tick 循环、底部编译摘要和 `Process exited ... with return value 0`；1920×1200，未裁剪） |
| [代码块拆分.md](代码块拆分.md) | 按成员、文件、函数整理代码块与行号，含总体流程、测试索引和报告摘录建议 |
| [规则冻结_v1.1.md](规则冻结_v1.1.md) | **当前唯一编码与验收依据**：背景、业务表、时间基准、窗口/电梯规则、审计口径、持久化与测试场景 |
| [三人分工与接口约定_v0.1.md](三人分工与接口约定_v0.1.md) | 原三人分工、文件归属、共享状态、接口契约与分阶段集成顺序（历史文档；现行四人分工见 [代码块拆分.md](代码块拆分.md) 与本 README） |
| [需求与范围_v0.1.md](需求与范围_v0.1.md) | 需求背景和控制范围；冲突条款以规则冻结 v1.1 为准 |
| [定位与规则边界_v0.1.md](定位与规则边界_v0.1.md) | 项目定位、命名讨论和“两条资源线 + 共享运行框架”的边界 |
| [场景细化与规则强化_草案_v0.2.md](场景细化与规则强化_草案_v0.2.md) | 背景细化与 S1/S2/S3 规则的讨论记录（已采纳项以 v1.1 为准） |
| [规则冻结_v1.0.md](规则冻结_v1.0.md) | 历史版本，已被 v1.1 取代 |

## 目录结构

```text
include/bank.h           公共接口：常量、数据结构、函数声明与模块契约
src/main.c               程序入口与主菜单（A）
src/state.c              全局状态初始化、重置与查找（A）
src/ui.c                 输入校验、时间/枚举/状态显示辅助（A）
src/request.c            业务请求录入、列表、释放、超时、紧急度排序（A）
src/sim.c                tick 推进、收厅判定与流程编排（A）
src/window.c             窗口状态机、计时、待生效暂停/改派与窗口菜单（B）
src/schedule.c           调度分配与开始办理（B）
src/audit.c              审计汇总与审计菜单（D）
src/elevator.c           简化电梯状态机、任务与检修菜单（D）
src/storage.c            快照读写校验、运行日志与数据菜单（C）
data/                    运行期快照与日志目录（只跟踪 .gitkeep，运行文件不入库）
tests/test_framework.c   A 侧框架测试（249 个检查，内含窗口/电梯等测试桩）
tests/test_ui_input.c    输入辅助测试（32 个检查）
tests/test_tick_order.c  tick 顺序测试（106 个检查，内含窗口/电梯等测试桩）
tests/test_window_schedule.c  窗口与调度测试（204 个检查）
tests/test_elevator.c    电梯测试（218 个检查）
tests/test_audit.c       审计测试（151 个检查）
tests/test_storage.c     存储测试（174 个检查）
tests/test_system.c      系统集成测试（169 个检查）
tests/test_support.h     测试辅助宏与计数
tests/cli_smoke_input.txt 交互脚本样例（stdin 输入）
tests/screenshot_demo_input.txt 截图/答辩演示样例的 stdin 输入脚本（39 行）
tests/截图测试样例说明.md      截图样例的场景、预期输出与运行方法
tests/independent_v2/    独立验收测试 v2 脚本与两套 GCC 的原始输出
tests/独立验收测试样例说明_v2.md 独立验收测试样例（报告用）
docs/                    项目说明文档、答辩 PPT 与后续报告、图表、截图
CMakeLists.txt           CLion / CMake 构建脚本（C99；主程序 + 8 个测试目标）
civic_scheduler.dev      Dev-C++ 工程文件（10 个编译单元）
README.md                本文件
代码块拆分.md            按成员、文件和函数整理的代码块索引（含行号与报告摘录建议）
```

## 构建与运行

公共代码按保守的 C99 写法编写，无编译器扩展、无 `conio.h`/`system("cls")`/`gets`/`fflush(stdin)` 等平台或未定义行为依赖。

### CLion（推荐）

1. 用 CLion 打开仓库根目录，等待 CMake 项目加载完成（本机验证环境：CLion 2026.2.2，CMake 4.3.1，Ninja，GCC 15.2.0）。
2. 运行配置选择 `civic_scheduler`，点击运行；控制台出现 `Choose:` 后先点击运行控制台，再输入菜单编号。
3. 单元测试目标为 `test_framework`、`test_ui_input`、`test_tick_order`、`test_window_schedule`、`test_elevator`、`test_audit`、`test_storage`、`test_system`；可在终端执行 `ctest --test-dir cmake-build-debug --output-on-failure`，应看到 8 个测试全部通过。
4. **工作目录注意**：CLion 的运行工作目录通常是构建目录，Dev-C++ 通常是源码目录。程序已通过 `storage_set_program_path` 与工程标记文件定位根目录，两处运行都会读写项目根的 `data/`；命令行单独运行时的说明见下文。

### Dev-C++

1. 打开 `civic_scheduler.dev`（10 个编译单元应全部出现在项目树中），选择可用编译器（本机为 TDM-GCC 9.2.0 64-bit Release）。
2. 按 F9 编译工程，按 F10 运行；运行菜单输入 `0` 正常退出。使用 Dev-C++ 运行时会按程序所在工程根读写 `data/`，测试后注意清理运行期快照和日志。
3. 建议在编译选项中保留 `-std=c99` 设置。课程模板的示例环境为 Dev-C++ 5.4.0；本机仅有 6.3，5.4.0 的兼容性仍需另行实测。

### 命令行（已安装 GCC 且 `gcc` 在 PATH 中）

```sh
gcc -std=c99 -Wall -Wextra -pedantic -Iinclude src/main.c src/state.c src/ui.c src/request.c src/sim.c src/window.c src/schedule.c src/audit.c src/elevator.c src/storage.c -o civic_scheduler.exe
.\civic_scheduler.exe
```

在仓库根编译出的 `civic_scheduler.exe` 可直接从仓库根运行。若 exe 在工作目录之外（例如 `cmake-build-debug/`），程序会从 exe 所在目录向上寻找工程标记文件。

### 自动测试（CMake / CTest）

```sh
cmake -S . -B cmake-build-debug -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build cmake-build-debug
ctest --test-dir cmake-build-debug --output-on-failure
```

需要让 CMake 找到可用的 C 编译器与 Ninja。本机 CLion 自带的 CMake/Ninja/MinGW 路径可在 CLion 安装目录的 `bin/cmake`、`bin/ninja`、`bin/mingw` 下找到。`CIVIC_BUILD_TESTS=OFF` 可只构建主程序。

也可以不通过 CMake 单独编译三个 A 侧测试（它们不读写 `data/`）：

```sh
gcc -std=c99 -Wall -Wextra -pedantic -Iinclude tests/test_framework.c src/state.c src/ui.c src/request.c src/sim.c -o test_framework.exe
gcc -std=c99 -Wall -Wextra -pedantic -Iinclude tests/test_ui_input.c src/ui.c -o test_ui_input.exe
gcc -std=c99 -Wall -Wextra -pedantic -Iinclude tests/test_tick_order.c src/state.c src/ui.c src/request.c src/sim.c -o test_tick_order.exe
```

五个读写状态/文件的完整模块测试（`test_window_schedule`、`test_elevator`、`test_audit`、`test_storage`、`test_system`）需要在一个同时包含 `CMakeLists.txt` 和 `include/bank.h` 的工程根目录内运行，推荐直接使用上面的 CMake/CTest（会自动创建沙箱），不要在仓库根直接运行它们，以免污染 `data/`。

### 交互脚本烟雾测试

`tests/cli_smoke_input.txt` 是完整的交互脚本，覆盖请求录入、窗口暂停/取消/检修、时间推进、电梯任务、审计、保存/重载、18:00 收厅及收厅后拒绝。请在仓库根且 `data/` 下没有旧快照时运行：

```powershell
Get-Content tests\cli_smoke_input.txt | .\civic_scheduler.exe
```

cmd 下可执行 `civic_scheduler.exe < tests\cli_smoke_input.txt`。脚本会修改 `data/`，运行结束后如看到 `Snapshots saved to data.`、`Current time: 18:00:00. The center is now closed.`，且退出码为 0，即与当前版本预期一致。复跑前请删除 `data/requests.txt`、`data/resources.txt`、`data/run.log`（保留 `.gitkeep`），否则程序会按已有快照续业，输入序列不再匹配。

### 截图与答辩演示测试样例

`tests/screenshot_demo_input.txt` 是面向全屏截图和答辩演示的正常流程样例（39 行输入）：08:00 录入五条请求占满 W1–W4 并使 #5 在 W1 排队，提交两个电梯引导任务，推进 15 分钟到 08:15，输出审计并保存退出。预期审计结果为五条请求全部 DONE，平均等待 1.20 分钟，最长等待 6.00 分钟，窗口利用率分别为 80.00% / 53.33% / 80.00% / 100.00%，总利用率 78.33%，电梯空驶 1 次、引导任务完成 2 个。运行前同样需要清空 `data/` 旧运行文件，结束后清理。完整步骤、预期输出与全屏截图摆放建议见 [tests/截图测试样例说明.md](tests/截图测试样例说明.md)。

按该样例在 Dev-C++ 6.3（TDM-GCC 9.2.0）中实际运行并保存的全屏截图见 [docs/screenshots/devcpp-fullscreen-run.png](docs/screenshots/devcpp-fullscreen-run.png)。截图拍摄于程序退出后的暂停提示处，画面中源码、编译摘要和运行退出信息同时可见；审计报表已在退出前随控制台滚动到屏幕上方，完整审计数值见本节与样例说明。

## 后续工作

- 在课程模板指定的 Dev-C++ 5.4.0 / MinGW 4.7.2 上补做一次完整构建与运行验证（本机仅有 6.3 / GCC 9.2）。
- 按课程报告模板整理每人任务分工、设计思想、代码行数、带注释的代码章节、验证结果与心得体会，并制作 PPT 与 ≤10 分钟、每人出镜的答辩视频。
- 需要继续新增功能时，仍按“分支 → 提交 → Pull Request → 至少一人 Review → 合并”的流程协作，不直接修改他人负责的文件。

## 协作约定

- `main` 分支保持可编译、可运行；功能开发走独立分支并通过 Pull Request 合并。
- 每个人只修改自己负责的文件；公共接口变更先更新 `include/bank.h` 并通知全组。
- 不提交 IDE 配置、编译产物、`.exe`、运行日志、含个人信息的材料或课程参考 PDF；`data/` 下仅保留 `.gitkeep`。
