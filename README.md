# 市民服务中心多资源调度与运行审计模拟系统

> 窗口排队 + 简化电梯引导（C 语言课程综合实践项目）

当前处于**阶段 0：可运行框架**。规则已冻结为 v1.1；A 负责的请求、时钟与主流程已经实现，**B（窗口调度与审计）和 C（电梯与文件保存）目前仍是占位实现**：主菜单 3–6 只打印提示，数据文件保存和运行日志尚未接入。最终业务功能见[规则冻结_v1.1.md](规则冻结_v1.1.md)。

## 项目内容

本项目模拟一个 5 层市民服务中心的一楼办事大厅：4 个服务窗口 W1–W4 受理社保、医保、户政和企业服务/综合专窗四类业务，1 部客梯 E1 按操作员登记的引导任务独立运行。

- **业务请求录入**：业务类型、到达时间、紧急程度，最多 500 条。
- **窗口状态管理**：空闲、办理中、暂停、检修；支持待生效暂停、恢复与改派。
- **调度规则**：按业务技能、预计办理时间与当前队列长度分配窗口；同窗口等待请求按有效紧急程度（含等待老化）、到达时间和编号排序。
- **电梯引导（简化版）**：操作员登记目标楼层、方向与占用状态，只做任务级模拟，不做轿厢/楼层物理仿真。
- **异常处理**：窗口暂停、电梯检修、电梯超载、请求等待超时（30 分钟）。
- **审计统计**：平均等待时间、最长等待时间、窗口利用率、电梯空驶次数，以及按业务类型汇总。
- **文件保存**：请求记录、资源状态和运行日志（`data/requests.txt`、`data/resources.txt`、`data/run.log`），两个快照文件必须同时存在才能恢复。

系统使用虚拟时钟（1 tick = 5 秒）统一推进窗口排队与电梯运行，不跨日；`18:00` 后停收新请求和新引导任务，待未完成请求和引导任务都结束后收厅并冻结。系统只做教学模拟，不接入真实政务或银行业务，不采集姓名、证件号、手机号、金额等个人信息，不使用随机推荐或 AI，也不包含多线程、动画、地图、账户或真实交易。

## 当前框架状态

| 模块 | 负责人 | 文件 | 当前状态 |
|---|---|---|---|
| 公共接口与共享状态 | A | `include/bank.h`、`src/state.c` | 已实现；结构体、常量、函数声明与状态初始化/查找完成 |
| 请求管理 | A | `src/request.c`、`src/ui.c` | 已实现录入校验、列表、按时间释放、等待超时、有效紧急度与排序比较 |
| 主流程与时钟 | A | `src/sim.c`、`src/main.c` | 已实现 tick 驱动顺序、收厅判定、主菜单与各子菜单入口 |
| 窗口调度与审计 | B | `src/window.c`、`src/schedule.c`、`src/audit.c` | **占位**：接口已固定，功能未实现 |
| 电梯引导与文件保存 | C | `src/elevator.c`、`src/storage.c` | **占位**：接口已固定，功能未实现；`storage_load` 仅重置为空营业日，`storage_save` 返回失败，`log_event` 为空 |

因此当前框架运行时：新营业日提示会出现；菜单 3、4、5、6 会打印 `[MODULE B/C - PLACEHOLDER] ... not implemented yet`；添加请求或推进时间后可能出现 `Warning: snapshot could not be saved; state remains in memory.`。当前推进时间只会触发请求释放和等待超时，请求不会因 B 的调度而进入办理、完成，也不会生成日志；这是占位阶段的预期行为，不代表模拟规则已全部实现。

A 侧的输入辅助已完善：输入行会去掉首尾空格/制表符/回车，超长行丢弃剩余部分并重新提示，EOF 与读错误会正确结束输入；相关行为由 `tests/test_ui_input.c` 覆盖。

`tests/test_framework.c` 目前覆盖 A 模块的框架测试，共 249 个检查；`tests/test_ui_input.c` 覆盖输入辅助，共 32 个检查；`tests/test_tick_order.c` 用 B/C 的最小测试桩验证 tick 驱动顺序、调用次数、收厅边界和日志，共 106 个检查。三者合计 387 个检查，B、C 的正式业务逻辑测试将在对应模块实现后补充。

## 文档

| 文档 | 内容 |
|---|---|
| [项目内容与框架.docx](docs/项目内容与框架.docx) | 面向报告/答辩的项目内容、框架结构、模块边界与当前进展说明 |
| [规则冻结_v1.1.md](规则冻结_v1.1.md) | **当前唯一编码与验收依据**：背景、业务表、时间基准、窗口/电梯规则、审计口径、持久化与测试场景 |
| [三人分工与接口约定_v0.1.md](三人分工与接口约定_v0.1.md) | 三人分工、文件归属、共享状态、接口契约与分阶段集成顺序 |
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
src/window.c             窗口状态管理与窗口菜单（B，占位）
src/schedule.c           调度分配（B，占位）
src/audit.c              审计统计与审计菜单（B，占位）
src/elevator.c           简化电梯逻辑与电梯菜单（C，占位）
src/storage.c            快照读写、运行日志与数据菜单（C，占位）
data/                    运行期快照与日志目录（只跟踪 .gitkeep，运行文件不入库）
tests/test_framework.c   A 模块框架烟雾测试（249 个检查）
tests/test_ui_input.c    A 模块输入辅助单元测试（32 个检查）
tests/test_tick_order.c  A 模块 tick 驱动顺序测试（106 个检查，内含 B/C 测试桩）
tests/cli_smoke_input.txt 交互脚本样例（stdin 输入）
docs/                    项目说明文档与后续报告、图表、截图
CMakeLists.txt           CLion / CMake 构建脚本（C99；主程序 + 可选测试目标）
civic_scheduler.dev      Dev-C++ 工程文件（10 个编译单元）
README.md                本文件
```

## 构建与运行

源码按保守的 C99 兼容写法编写，公共代码在 GCC 15.2.0（CLion 内置 MinGW）和 GCC 9.2.0（Embarcadero Dev-C++ 6.3 的 TDM-GCC-64）下以 `-std=c99 -Wall -Wextra -pedantic-errors` 编译，均无警告。

### CLion（推荐）

1. 用 CLion 打开仓库根目录，等待 CMake 项目加载完成（本机验证环境：CLion 2026.2.2，CMake 4.3.1，Ninja，GCC 15.2.0）。
2. 运行配置选择 `civic_scheduler`，点击运行；控制台出现 `Choose:` 后先点击运行控制台，再输入菜单编号。
3. 单元测试目标为 `test_framework`、`test_ui_input`、`test_tick_order`；也可在终端执行 `ctest --test-dir cmake-build-debug --output-on-failure`，应看到 3 个测试全部通过。
4. **工作目录注意**：CLion 的运行工作目录与 Dev-C++ 可能不同（本机验证时 CLion 默认在构建目录，Dev-C++ 在源码目录）。因此 `storage.c` 必须自行解析 `data/` 的位置，不能依赖某个 IDE 的默认当前目录；当前占位版尚未采用任何数据目录，正式实现时需同时用两个 IDE 验证。

### Dev-C++

1. 打开 `civic_scheduler.dev`（10 个单元应全部出现在项目树中），选择可用编译器（本机为 TDM-GCC 9.2.0 64-bit Release）。
2. 按 F9 编译工程，按 F10 运行；本机已验证编译通过，运行后输入 `0` 正常退出。
3. 建议在编译选项中保留 `-std=c99` 设置。课程模板的示例环境为 Dev-C++ 5.4.0；本机未安装 5.4.0（仅有 6.3），因此 6.3 通过不等同于 5.4.0 已验证，最终如需在该版本提交必须另做一次实测。

### 命令行（已安装 GCC 且 `gcc` 在 PATH 中）

```sh
gcc -std=c99 -Wall -Wextra -pedantic -Iinclude src/main.c src/state.c src/ui.c src/request.c src/sim.c src/window.c src/schedule.c src/audit.c src/elevator.c src/storage.c -o civic_scheduler.exe
gcc -std=c99 -Wall -Wextra -pedantic -Iinclude tests/test_framework.c src/state.c src/ui.c src/request.c src/sim.c src/window.c src/schedule.c src/audit.c src/elevator.c src/storage.c -o test_framework.exe
./test_framework.exe
gcc -std=c99 -Wall -Wextra -pedantic -Iinclude tests/test_ui_input.c src/ui.c -o test_ui_input.exe
test_ui_input.exe
gcc -std=c99 -Wall -Wextra -pedantic -Iinclude tests/test_tick_order.c src/state.c src/ui.c src/request.c src/sim.c -o test_tick_order.exe
test_tick_order.exe
```

Windows 下把 `./test_framework.exe` 换成 `test_framework.exe` 即可。`test_ui_input` 会在当前目录写一个临时输入文件并在结束时删除，请在可写目录运行；`test_tick_order` 中的 B/C 函数只是测试桩，不代表正式模块已实现。CLion 自带 CMake 也可直接配置，但需保证所用生成器与编译器可用。

### 烟雾测试与交互脚本

`tests/cli_smoke_input.txt` 是手工交互脚本，可按菜单顺序验证当前框架行为。程序从标准输入读取菜单和字段；若用 cmd，可执行 `civic_scheduler.exe < tests\cli_smoke_input.txt`，若用 PowerShell，可用 `Get-Content tests\cli_smoke_input.txt | .\civic_scheduler.exe`。占位阶段脚本结束后请求状态与列表可作回归对照，B/C 实现后需按规则冻结书重新编写预期结果。

## 后续工作

- **B**：实现 `window_account_tick`、`window_complete_services`、`schedule_dispatch`、窗口/审计菜单，并覆盖窗口暂停/检修/改派、调度、统计与相应测试（T1–T14 等）。
- **C**：实现 `elevator_tick`、电梯菜单、快照读写与日志，解决运行工作目录差异；补充引导任务、超载、持久化与测试（T15–T20 等）。
- **A**：与 B/C 对接后完善流程与集成测试，补齐 T4/T21/T22/T23 的跨模块验证，整理报告、答辩和演示材料。
- 在每个功能完成后，按“分支 → 提交 → Pull Request → 至少一人 Review → 合并”的流程协作，不直接修改他人负责的文件。

## 协作约定

- `main` 分支保持可编译、可运行；功能开发走独立分支并通过 Pull Request 合并。
- 每个人只修改自己负责的文件；公共接口变更先更新 `include/bank.h` 并通知全组。
- 不提交 IDE 配置、编译产物、`.exe`、运行日志、含个人信息的材料或课程参考 PDF；`data/` 下仅保留 `.gitkeep`。
