#include "bank.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>

/*
 * 文件：src/storage.c（C 成员负责）
 * 模块主题：快照持久化、运行日志与数据管理菜单，对应《规则冻结_v1.1.md》
 *           第 7 节“文件保存与加载”。
 *
 * 主要职责：
 *   1. 快照保存：把内存中的全部模拟状态写入工程根下的 data/requests.txt
 *      与 data/resources.txt（固定字段顺序的文本格式）。
 *   2. 快照加载：严格解析并完整校验两个文件，全部通过后才整体替换内存中
 *      的共享全局变量；任何一步失败都不改动原有内存状态。
 *   3. 运行日志：向 data/run.log 追加“[HH:MM:SS] 消息”一行，只用于运行
 *      审计，不参与状态恢复。
 *   4. 数据管理菜单：手动保存、重新加载、查看日志末尾最多 20 行。
 *
 * 时间口径（与 bank.h 一致）：1 tick = 5 秒，08:00 为 tick 0，
 * 12 tick = 1 分钟，7200 tick 即 18:00（ENTRY_CLOSE_TICK）。
 *
 * 工程根目录定位（每次操作都重新查找、不缓存，因此程序不依赖启动时的
 * 当前工作目录，也不依赖 IDE 的运行设置）：
 *   1. 先从当前目录出发，逐级向上（最多 64 层）查找同时可读
 *      CMakeLists.txt 与 include/bank.h 的目录；
 *   2. 若找不到，再以 storage_set_program_path() 保存的可执行文件路径
 *      （main 传入的 argv[0]）所在目录为起点逐级向上查找；
 *   3. 都失败则在 stderr 报错并返回失败。
 * 找到的根目录与 REQ_FILE、RES_FILE、LOG_FILE 等相对路径拼接；若根就是
 * 当前目录，则直接使用相对路径（详见 storage_join_path）。
 *
 * 快照格式 v1（字段顺序固定，一条记录占一行，字段之间以空白分隔）：
 *   requests.txt（请求表，路径见 REQ_FILE）
 *     CIVIC_REQUESTS 1
 *     count <N>                        N = 请求记录条数，0..MAX_REQUESTS
 *     request <id> <type> <arrivalTick> <urgency> <durationTick>
 *             <state> <windowId> <serviceStartTick> <finishTick>
 *     ...                              共 N 条 request 记录
 *     END_REQUESTS
 *   resources.txt（时钟与共享资源，路径见 RES_FILE）
 *     CIVIC_RESOURCES 1
 *     nowTick <N>
 *     dayClosed <0|1>
 *     nextRequestId <N>
 *     nextGuideTaskId <N>
 *     windows 4
 *     window <index> <status> <pausePending> <currentRequestId>
 *            <completedCount> <busyTicks> <pausedTicks> <maintTicks>
 *     ...                              共 WINDOW_COUNT（= 4）条 window 记录
 *     elevator <floor> <targetFloor> <direction> <occupancy> <status>
 *              <capacity> <emptyRunCount> <overloadCount>
 *     guideCount <N>                   N = 引导任务记录条数，0..MAX_GUIDE_TASKS
 *     guide <id> <fromFloor> <toFloor> <count> <state>
 *     ...                              共 N 条 guide 记录
 *     END_RESOURCES
 * 解析非常严格：版本/数量等固定标记必须精确匹配，每条记录的字段个数与
 * 顺序固定，整数之后不允许再有多余字符；读取使用 512 字节行缓冲，
 * 超长行直接判为格式错误；END_* 结束标记之后必须立即到达文件末尾
 * （多余的空行或内容都拒绝）。语法解析只负责把字段读成整数，取值范围、
 * 引用关系与状态不变量由 storage_validate_snapshot() 统一做完整校验。
 *
 * 与每个 tick 处理顺序的关系（规则 5.1，有助于理解各校验不变量的来源）：
 *   window_account_tick → nowTick++ → req_release_due →
 *   window_complete_services → req_timeout_waiting → schedule_dispatch →
 *   elevator_tick → 收厅判定。
 * 因此一个由程序保存的合法状态中：已到点的 SCHEDULED 必已释放；到达
 * finishTick 的 SERVING 必已转 DONE；等满 30 分钟的 WAITING 必已转
 * TIMEOUT；18:00 后两类任务都清空时必已收厅。校验函数中若干“时间边界”
 * 拒绝条件正来源于此：只接受程序自身可能产生的状态。
 *
 * 加载的原子性（重要不变量）：
 *   两个文件先解析到模块内的临时快照 storage_scratch，再对合并结果做
 *   完整语义校验；全部通过后才由 storage_commit() 一次性写回全局状态。
 *   打开文件、解析、校验任一步失败都只向 stderr 打印原因并返回失败，
 *   绝不会把一半数据装进内存，也不会破坏原有内存状态（菜单“重新加载”
 *   失败时继续使用原状态）；加载过程不调度窗口、不保存快照。
 *   只有启动路径（storage_load）在两个快照都不存在时才按“新营业日”处理：
 *   调用 state_reset() 并写一条 NEW_DAY 日志。菜单“重新加载”传入
 *   allowNewDay = 0，缺文件按加载失败处理，不会悄悄开启新营业日。
 *
 * 保存约定：
 *   本模块不在业务操作后自动保存；由发起命令的一层在状态变更成功后调用
 *   一次 storage_save()（规则 5.2、7.3）。保存失败只返回 -1 并在 stderr
 *   说明原因，不修改内存状态。写入采用 "w" 模式直接覆盖，中途失败可能
 *   留下不完整文件，下次加载会被严格校验拒绝。
 */

/* 路径类缓冲区容量（字节）：用于工程根、快照路径、日志路径等；路径被
 * 截断时 storage_join_path() 返回 0，调用方按失败处理。 */
#define STORAGE_PATH_MAX 1024
/* 单行/单条日志消息缓冲区容量（字节），同时也是快照解析的一行上限。 */
#define STORAGE_LINE_MAX 512
/* 加载/校验失败原因文本缓冲区容量（字节）。 */
#define STORAGE_ERROR_MAX 256
/* 合法 nowTick 的安全上界：18:00（ENTRY_CLOSE_TICK）之后再多容纳
 * MAX_REQUESTS 条请求、每条都按最长业务时长 SERVICE_TICKS_ENTERPRISE
 * 计算。它只用于拒绝明显异常的超大时间值；按规则 2，默认参数下正常
 * 收厅必然发生在当日 24:00 之前，远小于这个上界。 */
#define STORAGE_MAX_TICK (ENTRY_CLOSE_TICK + MAX_REQUESTS * SERVICE_TICKS_ENTERPRISE)

/* 工程根下的数据文件相对路径：请求快照。 */
#define REQ_FILE "data/requests.txt"
/* 工程根下的数据文件相对路径：资源（时钟/窗口/电梯/引导任务）快照。 */
#define RES_FILE "data/resources.txt"
/* 工程根下的运行日志相对路径：只追加，不参与状态恢复。 */
#define LOG_FILE "data/run.log"

/* 加载时使用的临时快照：把 requests.txt 与 resources.txt 解析出的内容
 * 先放在这里，等两部分都解析成功并通过 storage_validate_snapshot()
 * 的完整校验后，才由 storage_commit() 复制到共享全局变量。
 * “失败不改内存”的约束就由“先写入本结构、校验通过后再提交”来保证。
 * 字段说明（与文件中的记录一一对应）：
 *   nowTick          当前虚拟时钟（tick，从 08:00 起算；1 tick = 5 秒）
 *   dayClosed        是否已收厅（0 = 营业中，1 = 已收厅冻结）
 *   nextRequestId    下一条请求将使用的编号（必须等于 requestCount + 1）
 *   nextGuideTaskId  下一条引导任务将使用的编号（= guideTaskCount + 1）
 *   requestCount     请求记录条数（0..MAX_REQUESTS，含已完成/超时记录）
 *   requests         请求记录数组，只有前 requestCount 项有效
 *   windows          4 个服务窗口的状态与累计计时
 *   elevator         唯一客梯 E1 的全部字段
 *   guideTaskCount   引导任务记录条数（0..MAX_GUIDE_TASKS，含已完成记录）
 *   guideTasks       引导任务数组，只有前 guideTaskCount 项有效 */
typedef struct {
    int nowTick;
    int dayClosed;
    int nextRequestId;
    int nextGuideTaskId;
    int requestCount;
    Request requests[MAX_REQUESTS];
    ServiceWindow windows[WINDOW_COUNT];
    Elevator elevator;
    int guideTaskCount;
    GuideTask guideTasks[MAX_GUIDE_TASKS];
} StorageSnapshot;

/* 每次加载尝试复用的临时快照：解析结果先放这里，校验全部通过后才由
 * storage_commit() 提交。每次加载前都会先 memset 清零，避免上一次的
 * 残留字段影响本次校验；仅本文件可见，业务代码不能直接读写它。 */
static StorageSnapshot storage_scratch;
/* main 通过 storage_set_program_path() 传入的可执行文件路径（argv[0]），
 * 作为“当前目录向上找不到工程根”时的备用线索；空串表示没有线索。
 * 参数为空、空串或长度达到容量时会被清空（不收下不完整的路径）。 */
static char storage_program_path[STORAGE_PATH_MAX];

/* 函数：storage_set_error
 * 用途：按 printf 风格格式串把失败原因写入调用者提供的 err 缓冲区。
 * 参数：
 *   err     错误文本缓冲区；为 NULL，或 errCap 为 0 时直接返回（调用者
 *           不需要原因文本）。
 *   errCap  缓冲区容量（字节，含字符串结束符）；超出容量时 vsnprintf
 *           自动截断并保证以字符串结束符结尾。
 *   fmt     格式串；其后为对应的可变参数。
 * 返回值：无。
 * 副作用：只可能写入/截断 err；不修改模拟状态、不访问文件、不写日志、
 *         不调度窗口、不保存快照。 */
static void storage_set_error(char *err, size_t errCap, const char *fmt, ...)
{
    va_list ap;

    /* 未提供错误缓冲区（或容量为 0）：调用方不需要原因文本，直接返回。 */
    if (err == 0 || errCap == 0) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(err, errCap, fmt, ap);
    va_end(ap);
}

/* 解析/校验失败时的统一出口：先把原因写入当前函数的 err/errCap，然后
 * return 0 表示失败。只可在返回 0/1 成功标志、且作用域内有 err 与
 * errCap 的解析/校验函数中使用（storage_parse_* 与 storage_validate_snapshot）。
 * 之所以用宏，是为了让这些函数在深层分支里一行完成“写原因并返回”。 */
#define STORAGE_REJECT(...) do { \
    storage_set_error(err, errCap, __VA_ARGS__); \
    return 0; \
} while (0)

/* 函数：storage_set_program_path
 * 用途：保存 main 传入的可执行文件路径（argv[0]），作为当前目录向上
 *       找不到工程根时的备用查找起点。
 * 参数：programPath 可执行文件路径，可为 NULL。NULL、空串，或长度
 *       达到/超过 storage_program_path 容量时，清空已保存的路径并返回
 *       （宁可没有线索，也不保存可能被截断的错误路径）。
 * 返回值：无。
 * 副作用：修改本模块静态变量 storage_program_path；不访问文件、
 *         不修改模拟状态、不调度窗口、不写日志、不保存快照。 */
void storage_set_program_path(const char *programPath)
{
    /* 空线索、空串或放不下完整路径时一律清空：绝不保存可能被截断的路径。 */
    if (programPath == 0 || programPath[0] == '\0' ||
        strlen(programPath) >= sizeof(storage_program_path)) {
        storage_program_path[0] = '\0';
        return;
    }
    strcpy(storage_program_path, programPath);
}

/* 函数：storage_file_readable
 * 用途：探测 path 指向的文件当前能否以二进制只读方式打开。
 * 参数：path 文件路径（调用方保证非空且长度可放入缓冲区）。
 * 返回值：1 = 能打开（随后立即关闭）；0 = 打不开（不存在、无权限等）。
 * 副作用：只做一次打开/关闭探测，不读写内容；不修改状态、不写日志、
 *         不保存快照、不调度窗口。 */
static int storage_file_readable(const char *path)
{
    FILE *fp = fopen(path, "rb");

    if (fp == 0) {
        return 0;
    }
    fclose(fp);
    return 1;
}

/* 函数：storage_join_path
 * 用途：把可选的根目录 root 与相对路径 relative 拼接成完整路径写入 out。
 * 参数：
 *   out/outSize 输出缓冲区及容量（字节）。
 *   root        工程根：NULL、空串或 "." 表示当前目录，此时直接输出
 *               relative；其他情况在 root 与 relative 之间补一个 '/'；
 *               若 root 已以斜杠或反斜杠结尾则不再重复添加；形如 "C:"
 *               的盘符前缀会被拼成 "C:/..."。
 *   relative    相对路径，例如 REQ_FILE（"data/requests.txt"）。
 * 返回值：1 = 拼接成功且完整放入 out；0 = 放不下（被截断）或 snprintf
 *         返回错误。
 * 副作用：只写 out；不访问文件、不修改状态、不写日志、不保存快照。 */
static int storage_join_path(char *out, size_t outSize,
                             const char *root, const char *relative)
{
    int n;

    if (root == 0 || root[0] == '\0' || strcmp(root, ".") == 0) {
        n = snprintf(out, outSize, "%s", relative);
    } else {
        size_t len = strlen(root);
        if (root[len - 1] == '/' || root[len - 1] == '\\') {
            n = snprintf(out, outSize, "%s%s", root, relative);
        } else {
            /* root 末尾不是路径分隔符（包括形如 "C:" 的盘符前缀）：补一个 '/' 再拼接。 */
            n = snprintf(out, outSize, "%s/%s", root, relative);
        }
    }
    return n > 0 && (size_t)n < outSize;
}

/* 函数：storage_has_root_markers
 * 用途：判断 root 是否像工程根目录——它下面同时能打开 CMakeLists.txt 与
 *       include/bank.h 两个“根目录标记文件”。
 * 参数：root 候选目录（可为 ""、"."、相对路径或绝对路径）。
 * 返回值：1 = 两个标记文件都可读；0 = 任一相对路径拼接失败或不可读。
 * 副作用：只做只读打开探测；不修改文件、模拟状态或日志、不保存快照。 */
static int storage_has_root_markers(const char *root)
{
    char makefile[STORAGE_PATH_MAX];
    char header[STORAGE_PATH_MAX];

    if (!storage_join_path(makefile, sizeof(makefile), root, "CMakeLists.txt") ||
        !storage_join_path(header, sizeof(header), root, "include/bank.h")) {
        return 0;
    }
    return storage_file_readable(makefile) && storage_file_readable(header);
}

/* 函数：storage_find_root_from_cwd
 * 用途：以当前工作目录为起点逐级向上查找工程根目录。
 *       不调用非标准的 getcwd()/chdir()，只用相对路径实现：候选目录
 *       依次为 "."、".."、"../.."……最多向上 64 层，每层用
 *       storage_has_root_markers() 探测两个标记文件是否都可读。
 * 参数：root/rootSize 输出缓冲区；命中当前目录时写入空串 ""，
 *       命中上层目录时写入相对路径（如 ".."、"../.."）。
 * 返回值：1 = 找到并写出 root；0 = 64 层内未找到（或路径拼不下）。
 * 副作用：只写 root；不改变进程的当前工作目录，不修改模拟状态、
 *         不写运行日志、不保存快照。 */
static int storage_find_root_from_cwd(char *root, size_t rootSize)
{
    char candidate[STORAGE_PATH_MAX];
    char next[STORAGE_PATH_MAX];
    int depth;

    strcpy(candidate, ".");
    for (depth = 0; depth < 64; ++depth) {
        int n;

        /* 当前候选目录具备两个根标记文件：视为工程根；"." 写成空串，
         * 其余写成相对路径（如 ".."）。 */
        if (storage_has_root_markers(candidate)) {
            if (strcmp(candidate, ".") == 0) {
                root[0] = '\0';
            } else {
                snprintf(root, rootSize, "%s", candidate);
            }
            return 1;
        }
        /* 继续向上一层："." 先变 ".."，之后每轮在末尾追加 "/.."。 */
        if (strcmp(candidate, ".") == 0) {
            n = snprintf(next, sizeof(next), "..");
        } else {
            n = snprintf(next, sizeof(next), "%s/..", candidate);
        }
        /* 更长的相对路径已放不进缓冲区：放弃，不能用被截断的路径继续查找。 */
        if (n < 0 || (size_t)n >= sizeof(next)) {
            break;
        }
        strcpy(candidate, next);
    }
    return 0;
}

/* 函数：storage_find_root_from_program_dir
 * 用途：当前目录向上找不到工程根时的备用方案：以
 *       storage_set_program_path() 保存的可执行文件路径为线索，取其
 *       所在目录，再逐级向上查找根目录。例如 argv[0] 为
 *       ".../build/app.exe" 时，起点为 ".../build"。
 * 参数：root/rootSize 输出缓冲区；命中时写出目录路径（统一用 '/' 分隔）。
 * 返回值：1 = 找到并写出 root；0 = 没有路径线索、路径过长，
 *         或最多 64 层内仍未找到。
 * 副作用：只写 root；不改变当前工作目录、不修改状态、不写日志、不保存。 */
static int storage_find_root_from_program_dir(char *root, size_t rootSize)
{
    char copy[STORAGE_PATH_MAX];
    char dir[STORAGE_PATH_MAX];
    char *slash;
    size_t i;
    size_t length;

    if (storage_program_path[0] == '\0') {
        return 0;
    }
    length = strlen(storage_program_path);
    if (length >= sizeof(copy)) {
        return 0;
    }
    strcpy(copy, storage_program_path);
    /* 把路径分隔符统一成 '/'，这样只需处理一种分隔符；随后用最后一个
     * '/' 切出可执行文件所在目录。 */
    for (i = 0; i < length; ++i) {
        if (copy[i] == '\\') {
            copy[i] = '/';
        }
    }
    slash = strrchr(copy, '/');
    if (slash == 0) {
        return 0; /* 路径中没有 '/'（例如只给了 "app.exe"）：没有目录线索，放弃。 */
    }
    /* 可执行文件直接位于根目录（如 "/app"）：所在目录就是 "/"。 */
    if (slash == copy) {
        dir[0] = '/';
        dir[1] = '\0';
    } else {
        /* 截掉最后一个 '/' 及其后的文件名，得到所在目录；若结果恰为
         * 盘符 "C:"（如来自 "C:/app"），则补成 "C:/"。 */
        size_t dirLength = (size_t)(slash - copy);
        if (dirLength >= sizeof(dir)) {
            return 0;
        }
        memcpy(dir, copy, dirLength);
        dir[dirLength] = '\0';
        if (dirLength == 2 && dir[1] == ':') {
            dir[2] = '/';
            dir[3] = '\0';
        }
    }

    /* 从可执行文件所在目录开始，逐级向上查找，最多 64 层；每层都要求
     * 能打开两个根标记文件。 */
    for (i = 0; i < 64; ++i) {
        if (storage_has_root_markers(dir)) {
            snprintf(root, rootSize, "%s", dir);
            return 1;
        }
        /* 已到 "/"：再向上仍是 "/"，停止，避免死循环。 */
        if (strcmp(dir, "/") == 0) {
            break;
        }
        /* 已到盘符根目录 "X:/"（长度为 3 且形如盘符加斜杠）：停止。 */
        if (strlen(dir) == 3 && dir[1] == ':' && dir[2] == '/') {
            break;
        }
        /* 找最后一个 '/'，去掉当前目录路径的最后一段，准备向上一级。 */
        slash = strrchr(dir, '/');
        if (slash == 0) {
            break;
        }
        if (slash == dir) {
            dir[0] = '/';
            dir[1] = '\0';
        } else {
            *slash = '\0';
            /* 截短后若恰好变成 "."，再往上已没有意义，停止。 */
            if (strcmp(dir, ".") == 0) {
                break;
            }
            if (strlen(dir) == 2 && dir[1] == ':') {
                /* 截短后恰为盘符前缀 "C:"（如原来 "C:/app"）时不在这里停止：下一轮会把标记文件拼成 "C:/CMakeLists.txt"，即检查盘符根目录。 */
            }
        }
    }
    return 0;
}

/* 函数：storage_resolve_root
 * 用途：定位工程根目录。查找顺序为“当前目录及其祖先”→“可执行文件所在
 *       目录及其祖先”。本函数不做缓存，每次保存/加载/写日志/看日志都会
 *       重新调用，因此程序不依赖启动时的工作目录，也不依赖 IDE 设置。
 * 参数：root/rootSize 输出缓冲区；成功时写入可交给 storage_join_path()
 *       使用的根路径（可能是 ""、"." 形式的相对路径，或绝对路径）。
 * 返回值：1 = 找到根目录；0 = 两处都未找到（同时向 stderr 打印提示，
 *         说明需要 CMakeLists.txt 与 include/bank.h 两个标记文件）。
 * 副作用：可能向 stderr 输出错误；不修改模拟状态、不写运行日志、
 *         不调度窗口、不保存快照。 */
static int storage_resolve_root(char *root, size_t rootSize)
{
    if (storage_find_root_from_cwd(root, rootSize)) {
        return 1;
    }
    if (storage_find_root_from_program_dir(root, rootSize)) {
        return 1;
    }
    fprintf(stderr, "Storage error: cannot locate project root "
            "(need CMakeLists.txt and include/bank.h).\n");
    return 0;
}

/* ------------------------------------------------------------------ */
/* 严格按行读取与快照语法解析                                         */
/* ------------------------------------------------------------------ */

/* 函数：storage_read_line_raw
 * 用途：从 fp 读取一行到 line，并去掉行尾换行符（兼容 LF 与 CRLF）。
 * 参数：fp 已打开的文件；line 输出缓冲区；cap 缓冲区容量（字节）。
 * 返回值：
 *    1 = 成功读到一行（行尾换行符及其前面可能的回车符已去掉）；
 *    0 = 正常读到文件末尾而没有更多内容；
 *   -1 = 读取失败（ferror(fp) 为真）；
 *   -2 = 行过长：fgets 已经填满缓冲区（cap-1 个字符）却没有遇到换行符，
 *          且文件还未到末尾（说明该行至少还有一个字符没读入）。
 * 说明：最后一行可以没有换行符——只要 fgets 返回内容且已到 EOF 就按
 *       正常一行接受（仅去掉可能存在的行尾回车符）；文件是否多出内容由
 *       解析层的 END_* 与 EOF 检查把关。
 * 副作用：从 fp 消耗一行输入并写 line；不修改模拟状态、不写日志、不保存。 */
static int storage_read_line_raw(FILE *fp, char *line, size_t cap)
{
    size_t length;

    if (fgets(line, (int)cap, fp) == 0) {
        return ferror(fp) ? -1 : 0;
    }
    length = strlen(line);
    if (length > 0 && line[length - 1] == '\n') {
        line[--length] = '\0';
        if (length > 0 && line[length - 1] == '\r') {
            line[--length] = '\0';
        }
    } else {
        /* 没有读到换行符：若还没到 EOF 说明这一行太长（返回 -2）；
         * 否则是文件的最后一行，允许缺少行尾换行符。 */
        if (!feof(fp)) {
            return -2;
        }
        /* 最后一行即使没有换行符，仍去掉可能存在的行尾回车符。 */
        if (length > 0 && line[length - 1] == '\r') {
            line[--length] = '\0';
        }
    }
    return 1;
}

/* 函数：storage_parse_read_line
 * 用途：读取下一条快照记录行并维护行号，把 EOF、行过长、读错误分别
 *       转成对应的失败原因写入 err（错误文本本身保持英文 ASCII）。
 * 参数：
 *   fp       已打开的快照文件。
 *   line/cap 行缓冲区及容量（调用方传入 STORAGE_LINE_MAX）。
 *   lineNo   当前已成功读取的行号（输入/输出）：成功读取后先加 1；
 *            失败时保持为最后一条成功读取的行号。
 *   err/errCap 错误文本缓冲区及容量。
 * 返回值：1 = 成功读到一行（*lineNo 已递增）；0 = 失败（已写 err）。
 * 失败分类：到达 EOF；行过长（报告第 lineNo+1 行）；读取错误（报告
 *   near line lineNo+1）。
 * 副作用：消耗输入、更新 *lineNo 与 err；不修改模拟状态、不写日志、不保存。 */
static int storage_parse_read_line(FILE *fp, char *line, size_t cap,
                                   int *lineNo, char *err, size_t errCap)
{
    int r = storage_read_line_raw(fp, line, cap);

    if (r == 1) {
        (*lineNo)++;
        return 1;
    }
    if (r == 0) {
        storage_set_error(err, errCap, "unexpected end of file after line %d", *lineNo);
    } else if (r == -2) {
        storage_set_error(err, errCap, "line %d is too long", *lineNo + 1);
    } else {
        storage_set_error(err, errCap, "read error near line %d", *lineNo + 1);
    }
    return 0;
}

/* 函数：storage_check_eof
 * 用途：在读到 END_REQUESTS/END_RESOURCES 之后，检查文件是否“恰好结束”，
 *       防止文件尾夹带程序无法识别的多余内容。
 * 参数：fp 快照文件；err/errCap 错误文本缓冲区及容量。
 * 返回值：1 = 紧接着就是干净的 EOF；0 = 后面还有内容（含空行）、
 *         超长内容或读错误，并已在 err 中说明。
 * 说明：END_* 之后多出的空行同样算“多余内容”（读到一条长度为 0 的记录），
 *       因此快照文件在 END_* 那一行的换行符之后不允许再有任何字节。
 * 副作用：可能再读一行（并消耗该行）；不修改模拟状态、不写日志、不保存。 */
static int storage_check_eof(FILE *fp, char *err, size_t errCap)
{
    char line[STORAGE_LINE_MAX];
    int r = storage_read_line_raw(fp, line, sizeof(line));

    if (r == 0) {
        return 1;
    }
    if (r == 1) {
        storage_set_error(err, errCap, "extra content after the end marker");
    } else if (r == -2) {
        storage_set_error(err, errCap, "extra content after the end marker (line too long)");
    } else {
        storage_set_error(err, errCap, "read error after the end marker");
    }
    return 0;
}

/* 函数：storage_parse_requests
 * 用途：按固定语法严格解析 requests.txt，把请求记录写入临时快照 s。
 * 期望格式（一条记录一行，详见文件头的快照格式 v1 说明）：
 *   CIVIC_REQUESTS 1
 *   count <N>
 *   request <id> <type> <arrivalTick> <urgency> <durationTick>
 *           <state> <windowId> <serviceStartTick> <finishTick>   × N
 *   END_REQUESTS
 * 参数：
 *   fp     已打开的 requests.txt（文本模式）。
 *   s      临时快照。本函数写入 s->requestCount 与 s->requests[0..N-1]；
 *          不检查其它字段，也不改动全局状态。
 *   err/errCap 错误文本缓冲区及容量。
 * 返回值：1 = 语法解析成功；0 = 失败，err 中给出第几行、什么错误。
 * 解析要点（有意从严）：
 *   - 第 1 行必须精确等于 "CIVIC_REQUESTS 1"，版本不符直接拒绝；
 *   - count 必须是 0..MAX_REQUESTS 的整数，行尾不允许多余字符；
 *   - 每条 request 必须恰好包含 9 个十进制整数（多一个字符都不行），
 *     本层只做语法读入；id 连续、取值范围、状态与字段一致性等留给
 *     storage_validate_snapshot() 检查；
 *   - 记录条数必须与 count 完全一致，随后必须是 END_REQUESTS，
 *     之后必须立即到文件末尾（由 storage_check_eof 检查）。
 * 副作用：只写 s 与 err；不修改全局内存、不调度窗口、不写日志、
 *         不保存快照。 */
static int storage_parse_requests(FILE *fp, StorageSnapshot *s,
                                  char *err, size_t errCap)
{
    char line[STORAGE_LINE_MAX];
    int lineNo = 0;
    int used = 0;
    int count = 0;
    int i;

    /* 第 1 行：固定版本标记，必须逐字符一致。 */
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    if (strcmp(line, "CIVIC_REQUESTS 1") != 0) {
        STORAGE_REJECT("requests.txt line 1: expected 'CIVIC_REQUESTS 1'");
    }
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    /* 第 2 行 count <N>：N 为 0..MAX_REQUESTS 的整数；用 %n 记录解析
     * 结束位置并检查其后直到行尾没有多余字符。 */
    used = 0;
    if (sscanf(line, "count %d%n", &count, &used) != 1 ||
        line[used] != '\0' || count < 0 || count > MAX_REQUESTS) {
        STORAGE_REJECT("requests.txt line 2: invalid count");
    }
    s->requestCount = count;

    /* 按 count 逐条读请求记录：本层只检查“request + 9 个整数”的语法，
     * 不检查取值范围与状态一致性（留给语义校验）。 */
    for (i = 0; i < count; ++i) {
        int id, type, arrivalTick, urgency, durationTick;
        int state, windowId, serviceStartTick, finishTick;

        if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
            return 0;
        }
        used = 0;
        if (sscanf(line,
                   "request %d %d %d %d %d %d %d %d %d%n",
                   &id, &type, &arrivalTick, &urgency, &durationTick,
                   &state, &windowId, &serviceStartTick, &finishTick,
                   &used) != 9 || line[used] != '\0') {
            STORAGE_REJECT("requests.txt line %d: invalid request record", lineNo);
        }
        s->requests[i].id = id;
        s->requests[i].type = type;
        s->requests[i].arrivalTick = arrivalTick;
        s->requests[i].urgency = urgency;
        s->requests[i].durationTick = durationTick;
        s->requests[i].state = state;
        s->requests[i].windowId = windowId;
        s->requests[i].serviceStartTick = serviceStartTick;
        s->requests[i].finishTick = finishTick;
    }

    /* 记录之后必须紧跟 END_REQUESTS。 */
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    if (strcmp(line, "END_REQUESTS") != 0) {
        STORAGE_REJECT("requests.txt line %d: expected END_REQUESTS", lineNo);
    }
    /* 结束标记之后必须立即到达文件末尾。 */
    if (!storage_check_eof(fp, err, errCap)) {
        return 0;
    }
    return 1;
}

/* 函数：storage_parse_resources
 * 用途：按固定语法严格解析 resources.txt，把时钟、窗口、电梯与引导任务
 *       写入临时快照 s（只做语法解析，不做语义校验）。
 * 期望格式（一条记录一行，字段顺序固定，详见文件头）：
 *   CIVIC_RESOURCES 1
 *   nowTick <N>
 *   dayClosed <0|1>
 *   nextRequestId <N>
 *   nextGuideTaskId <N>
 *   windows 4
 *   window <index> <status> <pausePending> <currentRequestId>
 *          <completedCount> <busyTicks> <pausedTicks> <maintTicks>   × 4
 *   elevator <floor> <targetFloor> <direction> <occupancy> <status>
 *            <capacity> <emptyRunCount> <overloadCount>
 *   guideCount <N>
 *   guide <id> <fromFloor> <toFloor> <count> <state>                 × N
 *   END_RESOURCES
 * 参数：
 *   fp     已打开的 resources.txt。
 *   s      临时快照；写入 nowTick、dayClosed、nextRequestId、
 *          nextGuideTaskId、windows[0..WINDOW_COUNT-1]、elevator、
 *          guideTaskCount 与 guideTasks[0..N-1]。
 *   err/errCap 错误文本缓冲区及容量。
 * 返回值：1 = 语法解析成功；0 = 失败，err 中说明第几行、哪类记录有误。
 * 校验要点：
 *   - 第 1 行必须精确等于 "CIVIC_RESOURCES 1"；窗口数量行必须精确等于
 *     "windows 4"（对应 WINDOW_COUNT = 4），防止文件与程序窗口数不一致；
 *   - 4 条 window 记录的 index 必须依次为 0、1、2、3，否则视为错位；
 *   - guideCount 必须在 0..MAX_GUIDE_TASKS 之间，之后恰好有这么多条 guide；
 *   - 各整数行都要求整数之后没有多余字符；取值范围、窗口状态与请求/电梯
 *     的引用一致性等由 storage_validate_snapshot() 统一检查；
 *   - END_RESOURCES 之后必须立即 EOF。
 * 副作用：只写 s 与 err；不修改全局内存、不调度窗口、不写日志、
 *         不保存快照。 */
static int storage_parse_resources(FILE *fp, StorageSnapshot *s,
                                   char *err, size_t errCap)
{
    char line[STORAGE_LINE_MAX];
    int lineNo = 0;
    int used = 0;
    int i;

    /* 第 1 行：固定版本标记 "CIVIC_RESOURCES 1"。 */
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    if (strcmp(line, "CIVIC_RESOURCES 1") != 0) {
        STORAGE_REJECT("resources.txt line 1: expected 'CIVIC_RESOURCES 1'");
    }
    /* 以下四行依次是 nowTick、dayClosed、nextRequestId、nextGuideTaskId：
     * 每行都是“字段名 + 整数”，且整数之后不允许再有多余字符。 */
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    used = 0;
    if (sscanf(line, "nowTick %d%n", &s->nowTick, &used) != 1 ||
        line[used] != '\0') {
        STORAGE_REJECT("resources.txt line %d: invalid nowTick", lineNo);
    }
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    used = 0;
    if (sscanf(line, "dayClosed %d%n", &s->dayClosed, &used) != 1 ||
        line[used] != '\0') {
        STORAGE_REJECT("resources.txt line %d: invalid dayClosed", lineNo);
    }
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    used = 0;
    if (sscanf(line, "nextRequestId %d%n", &s->nextRequestId, &used) != 1 ||
        line[used] != '\0') {
        STORAGE_REJECT("resources.txt line %d: invalid nextRequestId", lineNo);
    }
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    used = 0;
    if (sscanf(line, "nextGuideTaskId %d%n", &s->nextGuideTaskId, &used) != 1 ||
        line[used] != '\0') {
        STORAGE_REJECT("resources.txt line %d: invalid nextGuideTaskId", lineNo);
    }
    /* 窗口数量行：必须精确等于 "windows 4"，与 WINDOW_COUNT（= 4）一致。 */
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    if (strcmp(line, "windows 4") != 0) {
        STORAGE_REJECT("resources.txt line %d: expected 'windows 4'", lineNo);
    }

    /* 依次读取 4 条 window 记录：index 必须恰好等于循环下标 i（0..3），
     * 用来发现记录错位或缺失。 */
    for (i = 0; i < WINDOW_COUNT; ++i) {
        int index, status, pending, currentId, completed;
        int busy, paused, maint;

        if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
            return 0;
        }
        used = 0;
        if (sscanf(line,
                   "window %d %d %d %d %d %d %d %d%n",
                   &index, &status, &pending, &currentId, &completed,
                   &busy, &paused, &maint, &used) != 8 ||
            line[used] != '\0' || index != i) {
            STORAGE_REJECT("resources.txt line %d: invalid window record", lineNo);
        }
        s->windows[i].status = status;
        s->windows[i].pausePending = pending;
        s->windows[i].currentRequestId = currentId;
        s->windows[i].completedCount = completed;
        s->windows[i].busyTicks = busy;
        s->windows[i].pausedTicks = paused;
        s->windows[i].maintTicks = maint;
    }

    /* 电梯记录：一行 8 个整数，依次为当前层、目标层、方向、占用人数、
     * 状态、容量、空驶次数、超载次数。 */
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    used = 0;
    if (sscanf(line,
               "elevator %d %d %d %d %d %d %d %d%n",
               &s->elevator.floor, &s->elevator.targetFloor,
               &s->elevator.direction, &s->elevator.occupancy,
               &s->elevator.status, &s->elevator.capacity,
               &s->elevator.emptyRunCount, &s->elevator.overloadCount,
               &used) != 8 || line[used] != '\0') {
        STORAGE_REJECT("resources.txt line %d: invalid elevator record", lineNo);
    }

    /* 引导任务条数：必须在 0..MAX_GUIDE_TASKS 之间。 */
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    used = 0;
    if (sscanf(line, "guideCount %d%n", &s->guideTaskCount, &used) != 1 ||
        line[used] != '\0' || s->guideTaskCount < 0 ||
        s->guideTaskCount > MAX_GUIDE_TASKS) {
        STORAGE_REJECT("resources.txt line %d: invalid guideCount", lineNo);
    }
    /* 按 guideCount 逐条读取引导任务：id、出发层、目标层、人数、状态。 */
    for (i = 0; i < s->guideTaskCount; ++i) {
        int id, fromFloor, toFloor, count, state;

        if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
            return 0;
        }
        used = 0;
        if (sscanf(line, "guide %d %d %d %d %d%n",
                   &id, &fromFloor, &toFloor, &count, &state, &used) != 5 ||
            line[used] != '\0') {
            STORAGE_REJECT("resources.txt line %d: invalid guide task record", lineNo);
        }
        s->guideTasks[i].id = id;
        s->guideTasks[i].fromFloor = fromFloor;
        s->guideTasks[i].toFloor = toFloor;
        s->guideTasks[i].count = count;
        s->guideTasks[i].state = state;
    }
    /* 结束标记必须为 END_RESOURCES。 */
    if (!storage_parse_read_line(fp, line, sizeof(line), &lineNo, err, errCap)) {
        return 0;
    }
    if (strcmp(line, "END_RESOURCES") != 0) {
        STORAGE_REJECT("resources.txt line %d: expected END_RESOURCES", lineNo);
    }
    /* 结束标记之后必须立即到达文件末尾。 */
    if (!storage_check_eof(fp, err, errCap)) {
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* 对已解析快照做完整语义校验                                         */
/* ------------------------------------------------------------------ */

/* 函数：storage_direction_to
 * 用途：根据出发层与目标层计算电梯应有的运行方向，用于快照校验时
 *       判断 elevator.direction 是否与 floor/targetFloor 一致。
 * 参数：fromFloor 当前楼层、toFloor 目标楼层（有效值 1..FLOOR_COUNT）。
 * 返回值：toFloor > fromFloor → ELEVATOR_DIR_UP；toFloor < fromFloor →
 *         ELEVATOR_DIR_DOWN；两层相等 → ELEVATOR_DIR_IDLE。
 * 副作用：无；不修改任何状态、不写日志、不调度、不保存快照。 */
static int storage_direction_to(int fromFloor, int toFloor)
{
    if (toFloor > fromFloor) {
        return ELEVATOR_DIR_UP;
    }
    if (toFloor < fromFloor) {
        return ELEVATOR_DIR_DOWN;
    }
    return ELEVATOR_DIR_IDLE;
}

/* 函数：storage_validate_snapshot
 * 用途：对已解析完整的临时快照做全量语义校验，是“合法运行状态”所有
 *       不变量的集中检查点（规则 7.2 的校验清单）。解析阶段读到的原始
 *       整数必须全部通过这里，才允许提交到内存。
 * 参数：
 *   s      待校验的临时快照（两份文件均已解析成功后的结果）。
 *   err/errCap 失败原因缓冲区及容量。
 * 返回值：1 = 全部不变量成立；0 = 发现违规，err 中写明
 *         "validation: ..." 的具体原因（错误文本保持英文 ASCII）。
 * 校验内容（按代码顺序）：
 *   1. 全局字段：nowTick、dayClosed、请求/引导任务条数与“下一个 id”；
 *   2. 窗口自身字段：状态、pausePending、currentRequestId、计时累计；
 *   3. 请求逐条校验：id、类型、紧急度、时长、到达时间、窗口编号，以及
 *      按状态区分的不变量（SCHEDULED/WAITING/SERVING/DONE/TIMEOUT）；
 *   4. 窗口与请求交叉校验：SERVING 窗口必须恰好有一个正在办理的请求，
 *      非 SERVING 窗口不能有；completedCount 必须等于该窗口 DONE 数；
 *   5. 引导任务：id、楼层、人数、状态；收厅后不得有未完成任务；
 *      最多一个 RUNNING；
 *   6. 电梯自身字段及其与 RUNNING 引导任务的状态一致性；
 *   7. 18:00 及以后仍“营业中”的状态必须留有未完成工作（否则应已自动收厅）。
 * 设计原则：宁可拒绝加载，也不接受程序自身不可能产生的状态，避免把
 *           损坏或手工改坏的快照带进后续调度。
 * 副作用：只读 s、只写 err；不修改快照或全局状态，不访问文件、不写日志、
 *         不调度窗口、不保存快照。 */
static int storage_validate_snapshot(const StorageSnapshot *s,
                                     char *err, size_t errCap)
{
    int w;
    int i;
    int doneCount[WINDOW_COUNT];
    int servingCount[WINDOW_COUNT];
    int runningCount = 0;
    int waitingCount = 0;
    const GuideTask *runningTask = 0;
    const Elevator *e = &s->elevator;

    /* 统计量初始化：doneCount[w] 统计窗口 w 的 DONE 请求数，用于核对
     * completedCount；servingCount[w] 统计窗口 w 的 SERVING 请求数；
     * runningCount/waitingCount 统计引导任务中 RUNNING/WAITING 的数量；
     * runningTask 指向唯一的 RUNNING 任务（最多一个）；e 为电梯只读指针。 */
    for (w = 0; w < WINDOW_COUNT; ++w) {
        doneCount[w] = 0;
        servingCount[w] = 0;
    }

    /* nowTick 必须在 0..STORAGE_MAX_TICK 之间：负数无意义，超过安全上界
     * 视为文件异常。 */
    if (s->nowTick < 0 || s->nowTick > STORAGE_MAX_TICK) {
        STORAGE_REJECT("validation: nowTick out of range");
    }
    /* dayClosed 只能是 0（营业中）或 1（已收厅）。 */
    if (s->dayClosed != 0 && s->dayClosed != 1) {
        STORAGE_REJECT("validation: dayClosed must be 0 or 1");
    }
    /* 营业中的日期，nowTick 必须落在整分钟边界（12 tick 的倍数）：
     * 未收厅时的命令与时间推进都只在整分钟发生（规则 2）。 */
    if (s->dayClosed == 0 && s->nowTick % TICKS_PER_MINUTE != 0) {
        STORAGE_REJECT("validation: an open day must be on a whole minute");
    }
    /* 已收厅则时间必须已经到达 18:00（7200 tick）。收厅那一 tick 不要求
     * 整分钟（例如电梯可能在 :05 才完成最后一单），所以这里只查下限。 */
    if (s->dayClosed == 1 && s->nowTick < ENTRY_CLOSE_TICK) {
        STORAGE_REJECT("validation: closed before 18:00");
    }
    /* 请求条数必须在 0..MAX_REQUESTS 之间（含 DONE/TIMEOUT 历史记录）。 */
    if (s->requestCount < 0 || s->requestCount > MAX_REQUESTS) {
        STORAGE_REJECT("validation: requestCount out of range");
    }
    /* 成功录入才分配 id、失败不消耗 id、记录从不删除，因此保存时请求 id
     * 必为 1..requestCount 连续编号，下一个 id 必须恰好是 requestCount + 1。 */
    if (s->nextRequestId != s->requestCount + 1) {
        STORAGE_REJECT("validation: nextRequestId does not match stored requests");
    }
    /* 引导任务条数必须在 0..MAX_GUIDE_TASKS 之间，口径与请求相同。 */
    if (s->guideTaskCount < 0 || s->guideTaskCount > MAX_GUIDE_TASKS) {
        STORAGE_REJECT("validation: guideTaskCount out of range");
    }
    /* 引导任务 id 同理：保存时必为 1..guideTaskCount 连续编号，下一个 id
     * 必须恰好是 guideTaskCount + 1。 */
    if (s->nextGuideTaskId != s->guideTaskCount + 1) {
        STORAGE_REJECT("validation: nextGuideTaskId does not match stored guide tasks");
    }

    /* 先校验窗口自身字段（此时还不引用请求表）：状态、待生效暂停、
     * 当前请求编号、完成数与三项计时累计。 */
    for (w = 0; w < WINDOW_COUNT; ++w) {
        const ServiceWindow *win = &s->windows[w];
        long long counted;

        /* status 必须是 WindowStatus 枚举内的值（IDLE/SERVING/PAUSED/MAINTENANCE）。 */
        if (win->status < WINDOW_IDLE || win->status > WINDOW_MAINTENANCE) {
            STORAGE_REJECT("validation: window W%d has an invalid status", w + 1);
        }
        /* pausePending 只能是 0 或 1。 */
        if (win->pausePending != 0 && win->pausePending != 1) {
            STORAGE_REJECT("validation: window W%d has an invalid pausePending", w + 1);
        }
        /* 待生效暂停只对 SERVING 窗口有意义：空闲/暂停/检修的窗口不允许
         * 挂着 1（规则 3.3 中 pausePending 只在办理中出现）。 */
        if (win->status != WINDOW_SERVING && win->pausePending != 0) {
            STORAGE_REJECT("validation: window W%d has a pending pause while not serving", w + 1);
        }
        /* SERVING 窗口必须正好服务请求表 1..requestCount 中的一条请求。 */
        if (win->status == WINDOW_SERVING) {
            if (win->currentRequestId < 1 || win->currentRequestId > s->requestCount) {
                STORAGE_REJECT("validation: window W%d is SERVING without a valid current request", w + 1);
            }
        } else if (win->currentRequestId != -1) {
            /* 非 SERVING 窗口不能挂着当前请求：currentRequestId 必须为 -1。 */
            STORAGE_REJECT("validation: window W%d is not SERVING but has a current request", w + 1);
        }
        /* 完成数与三项计时累计均不得为负。 */
        if (win->completedCount < 0 || win->busyTicks < 0 ||
            win->pausedTicks < 0 || win->maintTicks < 0) {
            STORAGE_REJECT("validation: window W%d has a negative counter", w + 1);
        }
        /* 单项计时不能超过已经流逝的总 tick 数 nowTick；转成 long long
         * 比较，避免极端值比较时溢出。 */
        if ((long long)win->busyTicks > s->nowTick ||
            (long long)win->pausedTicks > s->nowTick ||
            (long long)win->maintTicks > s->nowTick) {
            STORAGE_REJECT("validation: window W%d accounting exceeds nowTick", w + 1);
        }
        /* 三项计时之和也不能超过 nowTick：每个 tick 一个窗口只可能计入
         * busy/paused/maint 之一（IDLE 不计时），所以合计最多等于流逝的
         * tick 总数。 */
        counted = (long long)win->busyTicks + win->pausedTicks + win->maintTicks;
        if (counted > s->nowTick) {
            STORAGE_REJECT("validation: window W%d accounted more ticks than elapsed", w + 1);
        }
    }

    /* 逐条校验请求记录及其随状态而变的不变量。 */
    for (i = 0; i < s->requestCount; ++i) {
        const Request *r = &s->requests[i];

        /* id 必须为 1..requestCount 的连续编号：数组顺序即编号顺序。 */
        if (r->id != i + 1) {
            STORAGE_REJECT("validation: request ids must be 1..%d in order", s->requestCount);
        }
        /* type 必须是 RequestType 的有效枚举值。 */
        if (r->type < 0 || r->type >= REQ_TYPE_COUNT) {
            STORAGE_REJECT("validation: request #%d has an invalid type", r->id);
        }
        /* urgency 必须是 1..MAX_URGENCY（1 普通、2 优先、3 绿色通道）。 */
        if (r->urgency < 1 || r->urgency > MAX_URGENCY) {
            STORAGE_REJECT("validation: request #%d has an invalid urgency", r->id);
        }
        /* durationTick 必须等于该业务类型在规则表中的固定办理时长
         * （由 req_service_ticks(type) 给出）。 */
        if (r->durationTick != req_service_ticks(r->type)) {
            STORAGE_REJECT("validation: request #%d has a duration that does not match its type", r->id);
        }
        /* arrivalTick 合法范围 0..ENTRY_CLOSE_TICK（08:00..18:00），
         * 并且必须落在整分钟上（到达时间按 HH:MM 录入）。 */
        if (r->arrivalTick < 0 || r->arrivalTick > ENTRY_CLOSE_TICK ||
            r->arrivalTick % TICKS_PER_MINUTE != 0) {
            STORAGE_REJECT("validation: request #%d has an invalid arrivalTick", r->id);
        }
        /* windowId 只能为 -1（未分配）或 0..WINDOW_COUNT-1（W1..W4）。 */
        if (r->windowId < -1 || r->windowId >= WINDOW_COUNT) {
            STORAGE_REJECT("validation: request #%d has an invalid windowId", r->id);
        }

        /* 状态一：SCHEDULED（已预约、尚未到到达时间）。
         *   - 已收厅后不能还有未来请求（18:00 起不再录入，收厅前所有
         *     SCHEDULED 都已到点释放）；
         *   - arrivalTick 必须严格晚于 nowTick；
         *   - 尚未分配/开始/结束，windowId、serviceStartTick、finishTick
         *     必须全为 -1。 */
        if (r->state == REQ_STATE_SCHEDULED) {
            if (s->dayClosed) {
                STORAGE_REJECT("validation: closed day still has a SCHEDULED request");
            }
            if (r->arrivalTick <= s->nowTick) {
                STORAGE_REJECT("validation: request #%d is SCHEDULED but not in the future", r->id);
            }
            if (r->windowId != -1 || r->serviceStartTick != -1 || r->finishTick != -1) {
                STORAGE_REJECT("validation: request #%d has fields inconsistent with SCHEDULED", r->id);
            }
        } else if (r->state == REQ_STATE_WAITING) {
            /* 状态二：WAITING（已到达、等待窗口，或已预分配窗口但未开始）。
             *   - 收厅后不应再有等待请求；
             *   - arrivalTick <= nowTick；
             *   - 若已等满 WAIT_TIMEOUT_TICKS（360 tick = 30 分钟），按规则它
             *     早该在某个 tick 被改成 TIMEOUT，因此差值必须严格小于阈值；
             *   - 尚未开始办理，serviceStartTick 与 finishTick 必须为 -1。 */
            if (s->dayClosed) {
                STORAGE_REJECT("validation: closed day still has a WAITING request");
            }
            if (r->arrivalTick > s->nowTick) {
                STORAGE_REJECT("validation: request #%d is WAITING before its arrival", r->id);
            }
            if (s->nowTick - r->arrivalTick >= WAIT_TIMEOUT_TICKS) {
                STORAGE_REJECT("validation: request #%d is WAITING past the timeout", r->id);
            }
            if (r->serviceStartTick != -1 || r->finishTick != -1) {
                STORAGE_REJECT("validation: request #%d has start/finish fields while WAITING", r->id);
            }
            /* windowId >= 0 表示已预分配给该窗口：
             *   - 窗口必须支持这类业务（技能匹配，由 req_window_can_serve 判断）；
             *   - 窗口必须是 IDLE 或 SERVING 且 pausePending == 0：窗口一旦
             *     暂停或检修，已分配给它的 WAITING 请求会立即解除分配
             *     （windowId 改回 -1），所以合法状态中已分配请求不会挂在
             *     不可用窗口上。 */
            if (r->windowId >= 0) {
                const ServiceWindow *win = &s->windows[r->windowId];
                if (!req_window_can_serve(r->type, r->windowId)) {
                    STORAGE_REJECT("validation: request #%d is assigned to a window without the skill", r->id);
                }
                if ((win->status != WINDOW_IDLE && win->status != WINDOW_SERVING) ||
                    win->pausePending != 0) {
                    STORAGE_REJECT("validation: request #%d is assigned to an unavailable window", r->id);
                }
            }
        } else if (r->state == REQ_STATE_SERVING) {
            /* 状态三：SERVING（正在某窗口办理中）。
             *   - 收厅后不应还在办理；
             *   - windowId 必须有效且该窗口具备相应技能；
             *   - serviceStartTick 不能早于到达时间，也不能晚于当前时间；
             *   - finishTick 必须严格等于开始时刻 + 办理时长；
             *   - 当前时刻必须尚未到达 finishTick：到达 finishTick 的那一 tick
             *     已由 window_complete_services 结束并转 DONE，所以营业状态中
             *     不会出现 nowTick >= finishTick 的 SERVING；
             *   - 对应窗口必须处于 SERVING 且 currentRequestId 恰为本请求；
             *   - 累计该窗口的 SERVING 请求数，供后面的交叉校验使用。 */
            if (s->dayClosed) {
                STORAGE_REJECT("validation: closed day still has a SERVING request");
            }
            if (r->windowId < 0 || !req_window_can_serve(r->type, r->windowId)) {
                STORAGE_REJECT("validation: request #%d is SERVING on an invalid window", r->id);
            }
            if (r->serviceStartTick < r->arrivalTick || r->serviceStartTick > s->nowTick) {
                STORAGE_REJECT("validation: request #%d has an invalid serviceStartTick", r->id);
            }
            if (r->finishTick != r->serviceStartTick + r->durationTick) {
                STORAGE_REJECT("validation: request #%d has an invalid finishTick", r->id);
            }
            if (s->nowTick >= r->finishTick) {
                STORAGE_REJECT("validation: request #%d is SERVING after its finishTick", r->id);
            }
            if (s->windows[r->windowId].status != WINDOW_SERVING ||
                s->windows[r->windowId].currentRequestId != r->id) {
                STORAGE_REJECT("validation: request #%d does not match its window's current request", r->id);
            }
            servingCount[r->windowId]++;
        } else if (r->state == REQ_STATE_DONE) {
            /* 状态四：DONE（已办完，终态，收厅后允许保留）。
             *   - windowId 必须有效且具备技能；
             *   - 开始时刻不能早于到达时刻；
             *   - finishTick 必须等于开始时刻 + 办理时长；
             *   - 完成时刻不能晚于 nowTick（不能“未来已完成”）；
             *   - 累计该窗口的 DONE 数，用于核对 completedCount。 */
            if (r->windowId < 0 || !req_window_can_serve(r->type, r->windowId)) {
                STORAGE_REJECT("validation: DONE request #%d has an invalid window", r->id);
            }
            if (r->serviceStartTick < r->arrivalTick) {
                STORAGE_REJECT("validation: DONE request #%d started before its arrival", r->id);
            }
            if (r->finishTick != r->serviceStartTick + r->durationTick) {
                STORAGE_REJECT("validation: DONE request #%d has an invalid finishTick", r->id);
            }
            if (r->finishTick > s->nowTick) {
                STORAGE_REJECT("validation: DONE request #%d finishes in the future", r->id);
            }
            doneCount[r->windowId]++;
        } else if (r->state == REQ_STATE_TIMEOUT) {
            /* 状态五：TIMEOUT（等待超时，终态，收厅后允许保留）。
             *   - 必须已经到达（arrivalTick <= nowTick）；
             *   - 确实已等待满 30 分钟（nowTick - arrivalTick >= WAIT_TIMEOUT_TICKS）；
             *   - 从未开始办理：windowId/serviceStartTick/finishTick 必须全为 -1。 */
            if (r->arrivalTick > s->nowTick ||
                s->nowTick - r->arrivalTick < WAIT_TIMEOUT_TICKS) {
                STORAGE_REJECT("validation: TIMEOUT request #%d has not waited long enough", r->id);
            }
            if (r->windowId != -1 || r->serviceStartTick != -1 || r->finishTick != -1) {
                STORAGE_REJECT("validation: request #%d has fields inconsistent with TIMEOUT", r->id);
            }
        } else {
            /* 五种状态之外的值一律视为非法。 */
            STORAGE_REJECT("validation: request #%d has an invalid state", r->id);
        }
    }

    /* 窗口与请求的交叉校验：SERVING 窗口必须恰好对应一条 SERVING 请求；
     * 非 SERVING 窗口不能有 SERVING 请求；completedCount 必须等于该窗口
     * 的 DONE 请求条数（两者都从请求表正向统计得到）。 */
    for (w = 0; w < WINDOW_COUNT; ++w) {
        const ServiceWindow *win = &s->windows[w];

        if (win->status == WINDOW_SERVING) {
            if (servingCount[w] != 1) {
                STORAGE_REJECT("validation: window W%d must have exactly one SERVING request", w + 1);
            }
        } else if (servingCount[w] != 0) {
            STORAGE_REJECT("validation: window W%d is not SERVING but has a SERVING request", w + 1);
        }
        if (win->completedCount != doneCount[w]) {
            STORAGE_REJECT("validation: window W%d completedCount does not match DONE requests", w + 1);
        }
    }

    /* 引导任务逐条校验：id 连续、楼层/人数/状态合法；收厅后不能还有
     * WAITING 或 RUNNING 任务；同时统计两类未完成任务数，供电梯状态校验。 */
    for (i = 0; i < s->guideTaskCount; ++i) {
        const GuideTask *task = &s->guideTasks[i];

        /* 引导任务 id 与请求同理：必须为 1..guideTaskCount 连续编号。 */
        if (task->id != i + 1) {
            STORAGE_REJECT("validation: guide task ids must be 1..%d in order", s->guideTaskCount);
        }
        /* 出发层与目标层都必须在 1..FLOOR_COUNT 之间，且不能同层。 */
        if (task->fromFloor < 1 || task->fromFloor > FLOOR_COUNT ||
            task->toFloor < 1 || task->toFloor > FLOOR_COUNT ||
            task->fromFloor == task->toFloor) {
            STORAGE_REJECT("validation: guide task #%d has invalid floors", task->id);
        }
        /* 人数必须在 1..ELEVATOR_CAPACITY（8 人）；超载任务不会被创建，
         * 文件中不应出现 count > 8 的记录。 */
        if (task->count < 1 || task->count > ELEVATOR_CAPACITY) {
            STORAGE_REJECT("validation: guide task #%d has an invalid count", task->id);
        }
        /* 状态只能是 WAITING、RUNNING 或 DONE。 */
        if (task->state < GUIDE_TASK_WAITING || task->state > GUIDE_TASK_DONE) {
            STORAGE_REJECT("validation: guide task #%d has an invalid state", task->id);
        }
            /* 收厅时两类任务都必须清空：仍有 WAITING 任务即非法。 */
        if (task->state == GUIDE_TASK_WAITING) {
            if (s->dayClosed) {
                STORAGE_REJECT("validation: closed day still has a WAITING guide task");
            }
            waitingCount++;
        } else if (task->state == GUIDE_TASK_RUNNING) {
            /* 收厅后不允许还有 RUNNING 任务。 */
            if (s->dayClosed) {
                STORAGE_REJECT("validation: closed day still has a RUNNING guide task");
            }
            runningCount++;
            runningTask = task;
        }
    }
    /* 电梯一次只执行一个引导任务：RUNNING 任务最多一个。 */
    if (runningCount > 1) {
        STORAGE_REJECT("validation: more than one guide task is RUNNING");
    }

    /* 电梯自身字段校验：容量固定为 ELEVATOR_CAPACITY；楼层在有效范围内；
     * 方向、状态在枚举范围内；占用人数 0..capacity；空驶与超载计数非负。 */
    /* 容量是规则常量，必须等于 ELEVATOR_CAPACITY（规则冻结为 8 人），
     * 防止加载到被改过容量的文件。 */
    if (e->capacity != ELEVATOR_CAPACITY) {
        STORAGE_REJECT("validation: elevator capacity must be %d", ELEVATOR_CAPACITY);
    }
    /* 当前楼层与目标楼层都必须在 1..FLOOR_COUNT。 */
    if (e->floor < 1 || e->floor > FLOOR_COUNT ||
        e->targetFloor < 1 || e->targetFloor > FLOOR_COUNT) {
        STORAGE_REJECT("validation: elevator floor out of range");
    }
    /* direction 只能是 IDLE、UP 或 DOWN。 */
    if (e->direction < ELEVATOR_DIR_IDLE || e->direction > ELEVATOR_DIR_DOWN) {
        STORAGE_REJECT("validation: invalid elevator direction");
    }
    /* status 只能是 IDLE、MOVING_EMPTY、MOVING_LOADED 或 MAINTENANCE。 */
    if (e->status < ELEVATOR_IDLE || e->status > ELEVATOR_MAINTENANCE) {
        STORAGE_REJECT("validation: invalid elevator status");
    }
    /* 占用人数必须为 0..capacity。 */
    if (e->occupancy < 0 || e->occupancy > e->capacity) {
        STORAGE_REJECT("validation: elevator occupancy out of range");
    }
    /* 空驶次数与超载次数都是累计值，不得为负。 */
    if (e->emptyRunCount < 0 || e->overloadCount < 0) {
        STORAGE_REJECT("validation: negative elevator counter");
    }

    /* 电梯状态与其字段、引导任务必须相互一致（规则 4.3 的状态机）：
     * 下面按 IDLE、MAINTENANCE、MOVING_EMPTY、MOVING_LOADED 四种状态，
     * 分别检查各自必须满足的字段组合及与 RUNNING 任务的关系。 */
    if (e->status == ELEVATOR_IDLE) {
        /* IDLE：不得有 RUNNING 任务，空轿厢（occupancy = 0），目标层等于当前层且方向 IDLE；允许仍有 WAITING 任务等待后续 tick 接单。 */
        if (runningCount != 0 || e->occupancy != 0 ||
            e->targetFloor != e->floor || e->direction != ELEVATOR_DIR_IDLE) {
            STORAGE_REJECT("validation: IDLE elevator is inconsistent with its tasks or fields");
        }
    } else if (e->status == ELEVATOR_MAINTENANCE) {
        /* MAINTENANCE：不得有任何 RUNNING 或 WAITING 任务（开始检修要求无未完成任务，检修中又禁止录入新任务），空轿厢，目标层等于当前层且方向 IDLE。 */
        if (runningCount != 0 || waitingCount != 0 || e->occupancy != 0 ||
            e->targetFloor != e->floor || e->direction != ELEVATOR_DIR_IDLE) {
            STORAGE_REJECT("validation: MAINTENANCE elevator has tasks or invalid fields");
        }
    } else if (e->status == ELEVATOR_MOVING_EMPTY) {
        /* MOVING_EMPTY：空载去接人。唯一 RUNNING 任务，空轿厢；目标层等于该任务的出发层且与当前层不同；方向与 floor→targetFloor 一致。 */
        if (runningCount != 1 || runningTask == 0 || e->occupancy != 0 ||
            e->targetFloor == e->floor ||
            e->direction != storage_direction_to(e->floor, e->targetFloor) ||
            runningTask->fromFloor != e->targetFloor) {
            STORAGE_REJECT("validation: MOVING_EMPTY elevator is inconsistent with its RUNNING task");
        }
    } else if (e->status == ELEVATOR_MOVING_LOADED) {
        /* MOVING_LOADED：载客去目的地。唯一 RUNNING 任务；occupancy 等于任务人数；目标层等于任务的 toFloor 且与当前层不同；方向与 floor→targetFloor 一致。 */
        if (runningCount != 1 || runningTask == 0 ||
            e->occupancy != runningTask->count ||
            e->targetFloor != runningTask->toFloor ||
            e->targetFloor == e->floor ||
            e->direction != storage_direction_to(e->floor, e->targetFloor)) {
            STORAGE_REJECT("validation: MOVING_LOADED elevator is inconsistent with its RUNNING task");
        }
    }

    /* 收厅一致性：按规则 2 与 5.1，每个 tick 末尾都会判断“nowTick >= 18:00
     * 且请求表没有 SCHEDULED/WAITING/SERVING、引导任务表没有
     * WAITING/RUNNING”时自动把 dayClosed 置 1。快照只在命令完成（或时间
     * 推进在收厅处被中断）之后保存，因此若文件显示 18:00 及以后仍未收厅，
     * 就必然还存在未完成工作；否则是程序不可能产生的状态（例如被手工
     * 改成未收厅）。下面先查请求表，再查引导任务表，任何一项未完成即合法。 */
    /* 只检查“营业中且已到 18:00 或之后”的快照。 */
    if (s->dayClosed == 0 && s->nowTick >= ENTRY_CLOSE_TICK) {
        int unfinished = 0;

        for (i = 0; i < s->requestCount; ++i) {
            int state = s->requests[i].state;
            if (state == REQ_STATE_SCHEDULED || state == REQ_STATE_WAITING ||
                state == REQ_STATE_SERVING) {
                unfinished = 1;
                break;
            }
        }
        /* 请求表已无未完成项：继续检查引导任务表。 */
        if (!unfinished) {
            for (i = 0; i < s->guideTaskCount; ++i) {
                int state = s->guideTasks[i].state;
                if (state == GUIDE_TASK_WAITING || state == GUIDE_TASK_RUNNING) {
                    unfinished = 1;
                    break;
                }
            }
        }
        /* 两类任务都为空却仍未收厅：程序不可能保存出这种状态，拒绝加载。 */
        if (!unfinished) {
            STORAGE_REJECT("validation: an open day at/after 18:00 has no unfinished work");
        }
    }

    return 1;
}

/* ------------------------------------------------------------------ */
/* 加载与提交                                                         */
/* ------------------------------------------------------------------ */

/* 函数：storage_commit
 * 用途：把已通过完整校验的临时快照 s 一次性复制到共享全局状态，完成
 *       “加载成功才替换内存”的提交步骤。
 * 参数：s 已校验通过的临时快照（只读）。
 * 返回值：无。
 * 副作用：
 *   - 覆盖 nowTick、dayClosed、nextRequestId、nextGuideTaskId、
 *     requestCount、guideTaskCount、requests[]、windows[]、elevator、
 *     guideTasks[] 等全局状态；
 *   - 请求数组与引导任务数组先用 memset 整体清零，再只复制前
 *     requestCount/guideTaskCount 项，保证旧状态中超出新条数的残留记录
 *     被清掉（不会出现“条数变少但尾部还剩旧记录”的脏数据）；
 *     windows 用 memcpy 整体复制，elevator 用结构体赋值整体复制；
 *   - 不再校验、不写文件、不写日志、不调度窗口、不保存快照。
 * 调用前提：只由 storage_load_internal() 在解析与校验全部通过后调用。 */
static void storage_commit(const StorageSnapshot *s)
{
    int i;

    nowTick = s->nowTick;
    dayClosed = s->dayClosed;
    nextRequestId = s->nextRequestId;
    nextGuideTaskId = s->nextGuideTaskId;
    requestCount = s->requestCount;
    guideTaskCount = s->guideTaskCount;
    /* 清空整个请求数组后再复制有效前缀，防止旧状态中超出新条数的残留记录。 */
    memset(requests, 0, sizeof(requests));
    for (i = 0; i < s->requestCount; ++i) {
        requests[i] = s->requests[i];
    }
    /* 四个窗口始终全部有效：直接整体覆盖。 */
    memcpy(windows, s->windows, sizeof(windows));
    elevator = s->elevator;
    /* 引导任务数组同样先清零再复制有效前缀。 */
    memset(guideTasks, 0, sizeof(guideTasks));
    for (i = 0; i < s->guideTaskCount; ++i) {
        guideTasks[i] = s->guideTasks[i];
    }
}

/* 函数：storage_load_internal
 * 用途：加载两个快照文件并恢复内存状态，是 storage_load（启动）与数据
 *       菜单“重新加载”共用的内部实现。
 * 参数：
 *   allowNewDay 是否允许“两个快照文件都不存在时按新营业日初始化”：
 *               - 非 0（启动路径 storage_load 传 1）：两文件都不存在时调用
 *                 state_reset() 回到初始营业状态，写一条 NEW_DAY 日志，
 *                 返回 1；
 *               - 0（菜单“重新加载”传 0）：两文件都不存在按失败处理
 *                 （返回 -1），不会在菜单里悄悄开启新营业日。
 * 返回值（与 bank.h 约定一致）：
 *    0 = 两个文件都存在、解析与校验全部通过并已替换内存状态；
 *    1 = 仅 allowNewDay 非 0 时：两个文件都不存在，已按新营业日重置；
 *   -1 = 失败：找不到工程根、路径过长、文件打不开、只缺一个文件、
 *        解析失败或语义校验失败；此时内存状态保持原样，不会部分加载。
 * 处理流程：
 *   1. 重新定位工程根，拼出 data/requests.txt 与 data/resources.txt；
 *   2. 分别以只读方式打开；用 errno 区分“文件不存在（ENOENT）”与
 *      “其他打开错误（如无权限）”：前者记为缺失，后者直接失败；
 *   3. 两个都缺 → 按 allowNewDay 决定新营业日或失败；只缺一个 → 报
 *      “快照对不完整”并失败（绝不拿半个快照继续运行）；
 *   4. 清零 storage_scratch，先解析 requests.txt、再解析 resources.txt、
 *      最后整体语义校验；任一步失败只打印 "Load failed: ..."；
 *   5. 全部通过后 storage_commit() 提交，并写一条 LOAD_OK 日志
 *      （其中 nowTick 等字段取自已恢复的新状态）。
 * 副作用：
 *   - 成功：替换全部共享状态，追加一条 LOAD_OK 日志；不调度窗口、
 *     不保存快照（加载本身不产生新快照）；
 *   - 两文件都缺且 allowNewDay：调用 state_reset()（其他模块完成状态
 *     复位）并追加一条 NEW_DAY 日志；不调度窗口、不保存快照；
 *   - 失败：只向 stderr 输出原因，不改内存、不写运行日志；
 *   - 无论成功失败，已打开的 FILE* 都会在 cleanup 处关闭。 */
static int storage_load_internal(int allowNewDay)
{
    char root[STORAGE_PATH_MAX];
    char requestsPath[STORAGE_PATH_MAX];
    char resourcesPath[STORAGE_PATH_MAX];
    char error[STORAGE_ERROR_MAX];
    FILE *requestsFile = 0;
    FILE *resourcesFile = 0;
    int missingRequests = 0;
    int missingResources = 0;
    int savedErrno;
    int result = -1;

    /* 清空错误缓冲；error 只在解析/校验失败时写入。 */
    error[0] = '\0';
    /* 定位工程根；失败时 storage_resolve_root 已向 stderr 打印原因。
     * 若数据文件相对路径长到放不下，也直接失败返回。 */
    if (!storage_resolve_root(root, sizeof(root))) {
        return -1;
    }
    if (!storage_join_path(requestsPath, sizeof(requestsPath), root, REQ_FILE) ||
        !storage_join_path(resourcesPath, sizeof(resourcesPath), root, RES_FILE)) {
        fprintf(stderr, "Load failed: data file path is too long.\n");
        return -1;
    }

    /* 以只读方式打开请求快照。先清 errno 再判断返回值，以便区分
     * “文件不存在”（ENOENT，记为缺失，稍后与资源文件一起判定）和
     * “其他打开错误”（如无权限，立即打印原因并失败）。
     * 请求文件缺失时这里先不返回，要等资源文件也检查完再决定是
     * “新营业日”还是“快照对不完整”。 */
    errno = 0;
    requestsFile = fopen(requestsPath, "r");
    if (requestsFile == 0) {
        savedErrno = errno;
        if (savedErrno == ENOENT) {
            missingRequests = 1;
        } else {
            fprintf(stderr, "Load failed: cannot open %s: %s\n",
                    requestsPath, strerror(savedErrno));
            return -1;
        }
    }
    /* 资源快照同理。注意：这里的非 ENOENT 错误要跳到 cleanup，
     * 以便关闭前面已经打开的请求文件。 */
    errno = 0;
    resourcesFile = fopen(resourcesPath, "r");
    if (resourcesFile == 0) {
        savedErrno = errno;
        if (savedErrno == ENOENT) {
            missingResources = 1;
        } else {
            fprintf(stderr, "Load failed: cannot open %s: %s\n",
                    resourcesPath, strerror(savedErrno));
            result = -1;
            goto cleanup;
        }
    }

    /* 两个快照都不存在：只有启动路径（allowNewDay 非 0）才按新营业日
     * 处理——复位状态并写一条 NEW_DAY 日志，返回 1；菜单重新加载
     * （allowNewDay 为 0）则按失败返回 -1，内存状态保持不变。 */
    if (missingRequests && missingResources) {
        if (requestsFile != 0) { fclose(requestsFile); requestsFile = 0; }
        if (resourcesFile != 0) { fclose(resourcesFile); resourcesFile = 0; }
        if (allowNewDay) {
            state_reset();
            log_event("NEW_DAY nowTick=%d", nowTick);
            return 1;
        }
        fprintf(stderr, "Load failed: both snapshot files are missing.\n");
        return -1;
    }
    /* 只缺其中一个文件：快照对不完整，拒绝加载（规则 7.2：不得把一半
     * 旧数据装进内存继续运行）。 */
    if (missingRequests || missingResources) {
        fprintf(stderr, "Load failed: snapshot pair is incomplete (%s is missing).\n",
                missingRequests ? requestsPath : resourcesPath);
        result = -1;
        goto cleanup;
    }

    /* 清零临时快照后依次解析两个文件、再做完整语义校验；任一步失败都
     * 只打印原因并跳到 cleanup，此时全局状态尚未被触碰。 */
    memset(&storage_scratch, 0, sizeof(storage_scratch));
    if (!storage_parse_requests(requestsFile, &storage_scratch, error, sizeof(error))) {
        fprintf(stderr, "Load failed: %s\n", error);
        result = -1;
        goto cleanup;
    }
    /* 解析资源文件（时钟、窗口、电梯、引导任务）。 */
    if (!storage_parse_resources(resourcesFile, &storage_scratch, error, sizeof(error))) {
        fprintf(stderr, "Load failed: %s\n", error);
        result = -1;
        goto cleanup;
    }
    /* 对两份文件合并出的临时快照做全量语义校验；通过前绝不写全局状态。 */
    if (!storage_validate_snapshot(&storage_scratch, error, sizeof(error))) {
        fprintf(stderr, "Load failed: %s\n", error);
        result = -1;
        goto cleanup;
    }

    /* 全部通过：一次性提交到全局状态，再追加加载成功日志（日志时间戳
     * 使用恢复后的 nowTick）。 */
    storage_commit(&storage_scratch);
    log_event("LOAD_OK nowTick=%d dayClosed=%d requests=%d guideTasks=%d",
              nowTick, dayClosed, requestCount, guideTaskCount);
    result = 0;

    /* 统一关闭仍打开的文件；失败路径不会执行 storage_commit，
     * 所以内存状态保持原样。 */
cleanup:
    if (requestsFile != 0) {
        fclose(requestsFile);
    }
    if (resourcesFile != 0) {
        fclose(resourcesFile);
    }
    return result;
}

/* 函数：storage_load
 * 用途：启动时的快照加载入口（对外公开，声明于 bank.h）。
 * 参数：无。
 * 返回值：0 = 加载成功并替换状态；1 = 两个快照都不存在，已按新营业日
 *         初始化（state_reset + NEW_DAY 日志）；-1 = 失败且内存保持原样
 *         （启动阶段由调用方决定报错并退出）。
 * 说明：等价于 storage_load_internal(1)，即启动时允许“新营业日”分支。
 * 副作用：见 storage_load_internal；不调度窗口、不保存快照。 */
int storage_load(void)
{
    return storage_load_internal(1);
}

/* ------------------------------------------------------------------ */
/* 保存快照                                                           */
/* ------------------------------------------------------------------ */

/* 函数：storage_write_requests
 * 用途：把当前内存中的请求表按快照格式 v1 写入 path（覆盖写）。
 * 参数：path 目标文件路径（由 storage_save 拼好，通常是 data/requests.txt）。
 * 返回值：0 = 全部内容写入、刷新并成功关闭；-1 = 打开失败，或任一
 *         fprintf/fflush/fclose 出错（已向 stderr 打印原因）。
 * 写入格式：第 1 行 "CIVIC_REQUESTS 1"，第 2 行 "count <requestCount>"，
 *   随后 requestCount 行 request 记录（每条 9 个字段），最后一行
 *   "END_REQUESTS"；字段顺序必须与解析端一致。
 * 副作用：
 *   - 以 "w" 模式打开会先清空/截断已有文件，然后直接覆盖写入（没有
 *     临时文件与原子改名）；若中途失败，可能留下残缺文件，下次加载
 *     会被严格校验拒绝；
 *   - 不修改内存状态、不写运行日志、不调度窗口、不校验字段合法性
 *     （合法性由调用方的状态不变量与加载校验保证）；
 *   - 由上层根据返回值决定提示与后续处理。 */
static int storage_write_requests(const char *path)
{
    FILE *fp = fopen(path, "w");
    int ok = 1;
    int i;

    if (fp == 0) {
        fprintf(stderr, "Storage error: cannot open %s for writing: %s\n",
                path, strerror(errno));
        return -1;
    }
    /* 文件头与请求条数；任何一次 fprintf 失败都只把 ok 置 0，末尾统一判断。 */
    if (fprintf(fp, "CIVIC_REQUESTS 1\ncount %d\n", requestCount) < 0) {
        ok = 0;
    }
    /* 逐条写请求记录，字段顺序必须与解析端和文件头说明完全一致。 */
    for (i = 0; i < requestCount; ++i) {
        const Request *r = &requests[i];
        if (fprintf(fp, "request %d %d %d %d %d %d %d %d %d\n",
                    r->id, r->type, r->arrivalTick, r->urgency,
                    r->durationTick, r->state, r->windowId,
                    r->serviceStartTick, r->finishTick) < 0) {
            ok = 0;
        }
    }
    /* 结束标记。 */
    if (fprintf(fp, "END_REQUESTS\n") < 0) {
        ok = 0;
    }
    /* 刷新缓冲并关闭文件，两者的返回值都要检查：写入错误也可能在
     * fflush/fclose 时才暴露。 */
    if (fflush(fp) != 0) {
        ok = 0;
    }
    if (fclose(fp) != 0) {
        ok = 0;
    }
    /* 任一步失败即返回 -1（不尝试删除可能写了一半的文件）。 */
    if (!ok) {
        fprintf(stderr, "Storage error: failed to write %s.\n", path);
        return -1;
    }
    return 0;
}

/* 函数：storage_write_resources
 * 用途：把当前内存中的时钟、窗口、电梯与引导任务按快照格式 v1 写入 path。
 * 参数：path 目标文件路径（通常是 data/resources.txt）。
 * 返回值：0 = 全部写入、刷新并关闭成功；-1 = 打开失败或任一写入/刷新/
 *         关闭步骤出错（已向 stderr 打印原因）。
 * 写入格式：依次为
 *   "CIVIC_RESOURCES 1"、nowTick、dayClosed、nextRequestId、
 *   nextGuideTaskId、"windows 4"、WINDOW_COUNT 条 window 记录、
 *   1 条 elevator 记录、"guideCount <N>"、N 条 guide 记录、"END_RESOURCES"；
 *   字段顺序与 storage_parse_resources() 的读取顺序一一对应。
 * 副作用：覆盖写（"w" 模式，会截断原文件），非原子；不修改内存状态、
 *         不写运行日志、不调度窗口；失败时可能留下不完整文件。 */
static int storage_write_resources(const char *path)
{
    FILE *fp = fopen(path, "w");
    int ok = 1;
    int i;

    if (fp == 0) {
        fprintf(stderr, "Storage error: cannot open %s for writing: %s\n",
                path, strerror(errno));
        return -1;
    }
    /* 先写版本头与四个全局字段，再写固定的 "windows 4"。 */
    if (fprintf(fp, "CIVIC_RESOURCES 1\n") < 0 ||
        fprintf(fp, "nowTick %d\n", nowTick) < 0 ||
        fprintf(fp, "dayClosed %d\n", dayClosed) < 0 ||
        fprintf(fp, "nextRequestId %d\n", nextRequestId) < 0 ||
        fprintf(fp, "nextGuideTaskId %d\n", nextGuideTaskId) < 0 ||
        fprintf(fp, "windows %d\n", WINDOW_COUNT) < 0) {
        ok = 0;
    }
    /* 依次写 4 个窗口，index 直接使用循环下标 i（0..WINDOW_COUNT-1）。 */
    for (i = 0; i < WINDOW_COUNT; ++i) {
        const ServiceWindow *win = &windows[i];
        if (fprintf(fp, "window %d %d %d %d %d %d %d %d\n",
                    i, win->status, win->pausePending, win->currentRequestId,
                    win->completedCount, win->busyTicks, win->pausedTicks,
                    win->maintTicks) < 0) {
            ok = 0;
        }
    }
    /* 电梯记录一行 8 个字段，顺序与解析端一致。 */
    if (fprintf(fp, "elevator %d %d %d %d %d %d %d %d\n",
                elevator.floor, elevator.targetFloor, elevator.direction,
                elevator.occupancy, elevator.status, elevator.capacity,
                elevator.emptyRunCount, elevator.overloadCount) < 0) {
        ok = 0;
    }
    /* 引导任务条数及其后的逐条记录。 */
    if (fprintf(fp, "guideCount %d\n", guideTaskCount) < 0) {
        ok = 0;
    }
    for (i = 0; i < guideTaskCount; ++i) {
        const GuideTask *task = &guideTasks[i];
        if (fprintf(fp, "guide %d %d %d %d %d\n",
                    task->id, task->fromFloor, task->toFloor,
                    task->count, task->state) < 0) {
            ok = 0;
        }
    }
    /* 结束标记。 */
    if (fprintf(fp, "END_RESOURCES\n") < 0) {
        ok = 0;
    }
    /* 刷新与关闭都必须成功；任一步出错都返回 -1。 */
    if (fflush(fp) != 0) {
        ok = 0;
    }
    if (fclose(fp) != 0) {
        ok = 0;
    }
    if (!ok) {
        fprintf(stderr, "Storage error: failed to write %s.\n", path);
        return -1;
    }
    return 0;
}

/* 函数：storage_save
 * 用途：把当前内存状态保存为 data/requests.txt 与 data/resources.txt
 *       两份快照（规则 7.3）。由各业务命令在状态变更成功后调用一次；
 *       本模块内部不会自动调用它，也不会在业务函数结束时自动保存。
 * 参数：无。
 * 返回值：0 = 两份快照都写入成功；-1 = 失败（找不到工程根、路径过长，
 *         或任一文件写入失败），具体原因已由相应函数打印到 stderr。
 * 处理流程：
 *   1. 每次调用都重新定位工程根（不缓存，不依赖当前工作目录）；
 *   2. 先写 requests.txt，成功后再写 resources.txt；前者失败立即返回，
 *      不再尝试后者（此时磁盘上可能一新一旧，加载时会靠格式与校验兜底）。
 * 副作用：
 *   - 覆盖 data/ 下两个快照文件（截断后重写），不写 run.log；
 *   - 不修改任何内存状态、不调度窗口；即使保存失败，内存状态也不变，
 *     下一次成功改变状态的命令会再次尝试保存；
 *   - 不校验当前状态是否合法（正常运行时由各模块维持不变量）。 */
int storage_save(void)
{
    char root[STORAGE_PATH_MAX];
    char requestsPath[STORAGE_PATH_MAX];
    char resourcesPath[STORAGE_PATH_MAX];

    if (!storage_resolve_root(root, sizeof(root))) {
        return -1;
    }
    if (!storage_join_path(requestsPath, sizeof(requestsPath), root, REQ_FILE) ||
        !storage_join_path(resourcesPath, sizeof(resourcesPath), root, RES_FILE)) {
        fprintf(stderr, "Storage error: data file path is too long.\n");
        return -1;
    }
    if (storage_write_requests(requestsPath) != 0) {
        return -1;
    }
    if (storage_write_resources(resourcesPath) != 0) {
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 只追加的运行日志                                                   */
/* ------------------------------------------------------------------ */

/* 函数：log_event
 * 用途：按统一格式向 data/run.log 追加一条带虚拟时间戳的日志：
 *       "[HH:MM:SS] 消息" 后换行。各业务模块用它记录规则要求的业务事件；
 *       日志只用于运行审计，不参与状态恢复。
 * 参数：
 *   fmt  printf 风格的格式串；为 NULL 时直接忽略本次调用。
 *   其后为可变参数。消息先写入 512 字节（STORAGE_LINE_MAX）的局部
 *   缓冲区，过长时由 vsnprintf 截断（不会溢出）。
 * 返回值：无。写日志失败不影响调用方的业务结果，也不会让程序崩溃。
 * 副作用与行为：
 *   - 每次调用都重新定位工程根并拼接 data/run.log 路径（不缓存）；
 *   - 以追加模式 "a" 打开：文件不存在则自动创建，存在则继续写；
 *   - 用当前全局 nowTick 经 ui_format_clock() 换算 [HH:MM:SS] 时间戳
 *     （08:00 对应 tick 0，1 tick = 5 秒）；
 *   - 每次写完立即 fflush 并 fclose，尽量保证日志落盘；
 *   - 路径过长、打开失败、写入/刷新失败、关闭失败都只在 stderr 输出
 *     "Log error: ..." 提示；本函数返回 void，不改内存状态、不调度窗口、
 *     不保存快照；日志打不开时业务照常继续。 */
void log_event(const char *fmt, ...)
{
    char message[STORAGE_LINE_MAX];
    char logPath[STORAGE_PATH_MAX];
    char clockText[16];
    char root[STORAGE_PATH_MAX];
    va_list ap;
    FILE *fp;

    /* 格式串为空：没有可记录的内容，静默忽略本次调用。 */
    if (fmt == 0) {
        return;
    }
    /* 先把可变参数格式化成最终消息文本；过长时由 vsnprintf 截断，
     * 不会越过 message 缓冲区。 */
    va_start(ap, fmt);
    vsnprintf(message, sizeof(message), fmt, ap);
    va_end(ap);
    /* 定位工程根并拼接日志路径；失败时只能提示并放弃本次日志，
     * 不能影响调用方的业务逻辑。 */
    if (!storage_resolve_root(root, sizeof(root))) {
        return;
    }
    if (!storage_join_path(logPath, sizeof(logPath), root, LOG_FILE)) {
        fprintf(stderr, "Log error: run.log path is too long.\n");
        return;
    }
    /* 以追加模式打开：文件不存在则创建，已存在则继续写。 */
    fp = fopen(logPath, "a");
    if (fp == 0) {
        fprintf(stderr, "Log error: cannot open %s: %s\n",
                logPath, strerror(errno));
        return;
    }
    /* 时间戳由当前虚拟时钟 nowTick 换算成 [HH:MM:SS]；写入或刷新失败
     * 都要在 stderr 提示。 */
    ui_format_clock(nowTick, clockText, (int)sizeof(clockText));
    if (fprintf(fp, "[%s] %s\n", clockText, message) < 0 || fflush(fp) != 0) {
        fprintf(stderr, "Log error: failed to write %s.\n", logPath);
    }
    /* 关闭失败单独提示；log_event 为 void，不影响调用方。 */
    if (fclose(fp) != 0) {
        fprintf(stderr, "Log error: failed to close %s.\n", logPath);
    }
}

/* 函数：storage_show_log_tail
 * 用途：读取 data/run.log，只显示最后 maxLines 行（数据菜单选项 3 使用）。
 * 参数：maxLines 希望显示的末尾行数；<= 0 时打印提示并返回；> 20 时
 *       按 20 处理（菜单固定传入 20，内部上限也即 20）。
 * 返回值：无。
 * 实现要点（末尾行环形缓冲）：
 *   - 顺序读入整个日志文件，每读到一个“行片段”就存入 kept[20] 环形数组，
 *     写指针 next 循环前进（(next + 1) % 20），total 记录读到的总行数；
 *   - 环形数组只保留最近 20 行，新行覆盖旧行；因此无论日志多长都只占
 *     20 × STORAGE_LINE_MAX 字节缓冲，也不需要把整个文件读进内存；
 *   - 读完后再取最后 show = min(total, maxLines) 行：next 始终是下一次
 *     写入位置，写满绕回后它指向环中当前最旧的一行，因此最后 show 行的
 *     起点为 (next - show + 20) % 20；环形缓冲尚未写满（total < 20）时
 *     该公式同样成立；
 *   - 每次 fgets 使用 512 字节缓冲并去掉行尾换行符/回车符；超过缓冲长度
 *     的物理行会被 fgets 拆成多个片段，各自按一行计数和显示。
 * 副作用：只读文件并向 stdout 打印；不修改模拟状态、不写运行日志、
 *         不调度窗口、不保存快照。
 * 输出：没有任何行时提示日志为空；否则先打印
 *       "--- Last N line(s) of data/run.log ---" 标题，再按时间先后顺序
 *       输出这 N 行（界面文本均为英文 ASCII，属于原样保留的输出，不汉化）。 */
static void storage_show_log_tail(int maxLines)
{
    char root[STORAGE_PATH_MAX];
    char logPath[STORAGE_PATH_MAX];
    char line[STORAGE_LINE_MAX];
    char kept[20][STORAGE_LINE_MAX];
    int next = 0;
    int total = 0;
    int show;
    int start;
    int i;
    FILE *fp;

    /* 请求显示的行数非正：没有可显示内容，提示后返回。 */
    if (maxLines <= 0) {
        printf("No log lines requested.\n");
        return;
    }
    /* 硬性上限 20 行，与 kept 数组的行容量一致。 */
    if (maxLines > 20) {
        maxLines = 20;
    }
    /* 定位日志路径；失败时给出提示并返回。 */
    if (!storage_resolve_root(root, sizeof(root)) ||
        !storage_join_path(logPath, sizeof(logPath), root, LOG_FILE)) {
        printf("Cannot locate data/run.log.\n");
        return;
    }
    /* 打开日志文件：不存在与其它打开错误分别给出提示。 */
    fp = fopen(logPath, "r");
    if (fp == 0) {
        if (errno == ENOENT) {
            printf("data/run.log does not exist yet.\n");
        } else {
            printf("Cannot open data/run.log: %s\n", strerror(errno));
        }
        return;
    }
    /* 逐片段读取日志：去掉行尾换行符/回车符后写入环形缓冲 kept[20]，
     * next 是下一次写入位置（写满后即当前最旧槽位），total 统计总片段数。
     * 只保留最近 20 行，因此日志再长也只占用 20 × STORAGE_LINE_MAX 字节。 */
    while (fgets(line, sizeof(line), fp) != 0) {
        size_t length = strlen(line);

        while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r')) {
            line[--length] = '\0';
        }
        snprintf(kept[next], sizeof(kept[next]), "%s", line);
        next = (next + 1) % 20;
        total++;
    }
    /* 读取出错也要提示，但仍继续显示已经成功读到的末尾行。 */
    if (ferror(fp)) {
        printf("Error while reading data/run.log.\n");
    }
    fclose(fp);
    if (total == 0) {
        printf("data/run.log is empty.\n");
        return;
    }
    /* 实际显示行数：总行数不足 maxLines 时全部显示。 */
    show = total < maxLines ? total : maxLines;
    /* next 是下一次写入位置；写满 20 行后，它正好指向环中最旧的一行。
     * 因此最后 show 行从 next 往前数第 show 个槽位开始，起点为
     * (next - show + 20) % 20；环尚未写满（total < 20）时该公式同样成立。 */
    start = (next - show + 20) % 20;
    /* 标题保持英文 ASCII（界面输出不汉化），随后按时间顺序逐行输出。 */
    printf("--- Last %d line(s) of data/run.log ---\n", show);
    for (i = 0; i < show; ++i) {
        printf("%s\n", kept[(start + i) % 20]);
    }
}

/* 函数：storage_menu
 * 用途：数据管理子菜单（规则 7 中的数据管理菜单），循环提供：
 *         1 = 手动保存两份快照；
 *         2 = 从 data/ 重新加载快照；
 *         3 = 查看 data/run.log 最后 20 行；
 *         0 = 返回上一级菜单。
 * 参数：无。
 * 返回值：无（选择 0，或输入函数因 EOF 等失败时退出菜单）。
 * 交互与行为：
 *   - 菜单文字与输入提示保持英文 ASCII（不汉化）；选项范围 0..3 由
 *     ui_input_range() 校验，输入失败（如 EOF）则直接返回，避免死循环；
 *   - 选 1：调用 storage_save()；成功提示 "Snapshots saved to data/."，
 *     失败提示保存失败且内存状态未变（保存失败不影响内存，也不重试）；
 *   - 选 2：先检查 dayClosed：已收厅禁止重新加载（收厅后状态冻结，
 *     只允许查看/审计/保存/退出），提示原因后继续菜单循环；
 *     未收厅则调用 storage_load_internal(0)：“重新加载”不允许把两个
 *     文件都不存在当作新营业日，文件缺失/损坏都按失败处理；
 *     成功才提示内存状态已被替换，失败则提示内存状态保持不变；
 *   - 选 3：调用 storage_show_log_tail(20) 显示最后 20 行日志；
 *   - 菜单本身不调度窗口；保存不写运行日志，加载成功由
 *     storage_load_internal 写 LOAD_OK；选项 2 成功替换状态后也不再保存，
 *     因为磁盘上的内容就是刚刚校验并加载的内容。
 * 副作用：按选项触发保存/加载/查看日志；可能修改全局状态（仅选 2 且
 *         加载成功时）、读写数据文件、向 stdout 输出提示；不自动保存。 */
void storage_menu(void)
{
    /* 菜单主循环：直到输入 0 或输入函数失败（如 EOF）才退出。 */
    for (;;) {
        int choice;

        printf("\n--- Data management ---\n");
        printf("1. Save snapshots (requests.txt and resources.txt)\n");
        printf("2. Reload snapshots from data/\n");
        printf("3. View the last 20 lines of data/run.log\n");
        printf("0. Back\n");
        /* 读取选项 0..3；输入函数返回失败（如输入结束）时直接退出菜单，避免死循环。 */
        if (!ui_input_range("Choose: ", 0, 3, &choice)) {
            return;
        }
        /* 选 0：返回上一级菜单。 */
        if (choice == 0) {
            return;
        }
        /* 选 1：手动保存；成功与失败分别提示，失败时内存状态不受影响。 */
        if (choice == 1) {
            if (storage_save() == 0) {
                printf("Snapshots saved to data/.\n");
            } else {
                printf("Error: snapshot save failed; the in-memory state is unchanged.\n");
            }
        } else if (choice == 2) {
            /* 选 2：重新加载。已收厅时状态冻结，禁止重新加载；未收厅时以
             * allowNewDay = 0 调用内部加载，缺文件不会被当作新营业日。 */
            /* 已收厅：只允许查看/审计/保存/退出，禁止用重新加载替换状态。 */
            if (dayClosed) {
                printf("Reload is not allowed after the day is closed.\n");
                continue;
            }
            if (storage_load_internal(0) == 0) {
                printf("Snapshots reloaded; the in-memory state was replaced.\n");
            } else {
                printf("Reload failed; the in-memory state is unchanged.\n");
            }
        } else if (choice == 3) {
            /* 选 3：查看日志末尾固定 20 行（不改变任何状态）。 */
            storage_show_log_tail(20);
        }
    }
}
