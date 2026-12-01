// Nextboard 入口:Qt 拥有进程与事件循环,Qt Quick 承载主面板,业务在 nbcore.dll。
//
// 启动顺序:单实例检查 → nbcore init → QML 装配 → 主面板(Quick)→ 托盘/热键 → 消息循环。
// 失焦隐藏等窗口行为见 panel_window.cpp。

#include <QApplication>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QIcon>
#include <QJsonObject>
#include <QMessageBox>
#include <QMutex>
#include <QPainter>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QThreadPool>
#include <QTimer>
#include <QDebug>

#include <cstdlib>
#include <exception>

#if defined(Q_OS_WIN)
#include <windows.h>
#else
// Linux(M0b):崩溃诊断 = backtrace()+dladdr(等价 Windows 的"模块+偏移"口径)
// + POSIX 信号(SIGSEGV/SIGABRT/SIGBUS/SIGFPE/SIGILL)等价 SetUnhandledExceptionFilter。
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#endif

// 数据/日志目录(exe 同级 data/)的单一来源;下面的日志处理器要用,故先于代码段引入
#include "host/app_paths.hpp"
#include "host/log_rotate.hpp"

// 日志写入锁:fileMessageHandler 与崩溃处理器共用。
//
// 为什么必须有:QtConcurrent 工作线程里的 qWarning/qInfo(长截图 worker 等)会与
// 主线程并发进入这里,而下面的 QFile / written 都是**函数级静态**。无锁并发写的
// 后果不是崩溃,是**丢日志** —— 行交错、半行、滚动计数错乱,而崩溃排障恰恰完全
// 依赖这份文件的完整性。
static QMutex g_logMutex;

// S2 阶段:qDebug/qInfo 全量落文件;WIN32 子程序无控制台,这是唯一可观测手段。
// 日志与数据同处:`<exe 同级>\data\nextboard.log`(便携式布局,见 host/app_paths.hpp)
//
// 单代滚动(host/log_rotate):托盘常驻程序一开几周,Info 级日志源源不断,
// 不设上限会把用户磁盘写满。语义见该模块头注释 —— 阈值 2MB,保留 `void .log.1`。
//
// ⚠️ **每行必须带时间戳**(2026-11-03 补)。此前格式只有 `[LEVEL] msg`,于是
//    "日志停在最后一条正常记录上"有两种完全不同的成因无法区分:进程死了 / 进程
//    还活着只是没再写。一份外部审查报告正是据此把**一个仍在运行的进程**判成了
//    "静默死亡",进而推出错误的根因(docs/code-review-2026-11-03.md §1.1)。
//    时间戳让"距上一次操作多久"变成可读事实,核心侧 nbcore.log 一直有这个字段。
static void fileMessageHandler(QtMsgType type, const QMessageLogContext& ctx, const QString& msg) {
    QMutexLocker lock(&g_logMutex);
    static const QString path = nb::appDataFile(QStringLiteral("nextboard.log"));
    static QFile log;
    static qint64 written = -1;   // -1 = 尚未打开;打开时置为现有大小
    if (!log.isOpen()) {
        if (!nb::openLogFileAppend(log, path)) return;
        // 打开后把**已有大小**作为累计起点:否则本次运行会从 0 重新计数,
        // 上次攒下的 1.9MB 要等到本次再写 2MB 才会滚动(长期超限)。
        written = log.size();
    }
    const char* level = type == QtDebugMsg ? "DEBUG" : type == QtInfoMsg ? "INFO"
        : type == QtWarningMsg ? "WARN" : type == QtCriticalMsg || type == QtFatalMsg ? "CRIT" : "?";
    const QByteArray line =
        QStringLiteral("[%1] [%2] %3\n")
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz")),
                 QLatin1String(level), msg)
            .toUtf8();
    log.write(line);
    written += line.size();
    // 仅 Warning 及以上才强制刷盘(flush 含 _commit 同步盘);Debug/Info 交给
    // OS 页缓存。注意 QtMsgType 枚举序(Info=4 排在 Warning 之后),不可用 >= 比较。
    // Info/Debug 不刷盘的代价:进程被强杀时尾部普通日志可能丢,崩溃诊断(WARN+)不受影响。
    if (type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg) log.flush();
    // 跨过阈值:**先写完这条**再滚动(滚动会把整份文件挪走,先写保证这条不丢)。
    // ⚠️ 必须先 close 再改名:Windows 上被本进程打开着的文件 rename 会**静默失败**,
    //    表现为"阈值到了却永远不滚动"(实测踩过:文件长到 2050KB 仍无 .log.1)。
    if (written >= nb::kLogRotateBytes) {
        log.close();
        if (nb::rotateLogIfNeeded(path, written)) {
            written = -1;   // 下次进入本函数时重建新文件并重置计数
        } else {
            // 轮转失败(被别的进程/杀软占用):重新打开继续写,不让日志断流;
            // 计数保持原值,下一行再试。
            nb::openLogFileAppend(log, path);
        }
    }
}

#include "host/single_instance.hpp"
#include "host/core_bridge.hpp"
#include "host/memory_probe.hpp"
#include "host/session_caps.hpp"
#include "host/tray.hpp"
#include "note/note_registry.hpp"
#include "host/hotkeys.hpp"
#include "host/quick_commands.hpp"
#include "host/acceptance.hpp"
#include "host/auto_start.hpp"
#include "panel/core_facade.hpp"
#include "pin/pin_window.hpp"
#include "panel/panel_window.hpp"
#include "panel/qml_bootstrap.hpp"

// ---- 崩溃兜底 ----
//
// 本应用是托盘程序、没有控制台,而崩溃常常表现为**静默进程死亡**(日志停在最后一条
// 正常记录上),事后完全无从下手。这里把未处理异常与 std::terminate 也写进同一份日志,
// 至少留下异常码与地址。必须在 QApplication 之后安装(applicationDirPath 依赖它)。
namespace {

// ntdll 的公开导出,但 <windows.h> 不声明它(在 winternl.h 里,而那个头会带来
// 一堆和 Qt 冲突的宏)。手写声明比 include 更省事,签名与 ntdll 一致。
#if defined(Q_OS_WIN)
extern "C" __declspec(dllimport) unsigned short __stdcall RtlCaptureStackBackTrace(
    unsigned long FramesToSkip, unsigned long FramesToCapture, void** BackTrace,
    unsigned long* BackTraceHash);
#endif

void appendCrashLog(const QString& text) {
    // ⚠️ 崩溃路径**不能**阻塞等 g_logMutex:若崩溃线程此刻正持有它(崩在
    //    fileMessageHandler 里),等待就是死锁 —— 进程挂住、日志也永远写不出去,
    //    比丢几行更糟。用 tryLock:拿不到就照写(独立 QFile 句柄,append 语义下
    //    最坏是与另一条交错,但崩坏现场保住了)。正常路径(未崩溃时的手工
    //    appendCrashLog,如 std::terminate 的常规触发)能拿到锁,行为不变。
    const bool locked = g_logMutex.tryLock(50);
    QFile log;
    // 崩溃路径同样走轮转:判一次大小即可,失败也无所谓(写不进去就是写不进去)。
    if (nb::openLogFileAppend(log, nb::appDataFile(QStringLiteral("nextboard.log")))) {
        // 崩溃日志同样带时间戳:事后要能与上下文日志对齐(见 fileMessageHandler 注释)。
        log.write(QStringLiteral("[%1] [CRASH] %2\n")
                      .arg(QDateTime::currentDateTime().toString(
                               QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz")),
                           text)
                      .toUtf8());
        log.flush();
    }
    if (locked) g_logMutex.unlock();
}

/// 把当前线程的调用栈写进日志(纯地址,不含符号)。
///
/// 为什么需要:崩溃处理器原本只记"模块 + 偏移",而 offset 每次构建都变 ——
/// 没有符号就只能在源码里猜,本次排查已经因此走了弯路(docs/29 §3)。
/// `RtlCaptureStackBackTrace` 是 ntdll 的公开导出,**不需要 PDB/DbgHelp**,
/// 拿到的返回地址配合"模块+偏移"就能在下次崩溃时直接对上是哪个函数调用路径。
///
/// 地址本身因 ASLR 每次不同,所以每帧都换算成"模块名+模块内偏移"再打印。
#if defined(Q_OS_WIN)
void appendStackTrace() {
    void* frames[32] = {};
    const USHORT n = ::RtlCaptureStackBackTrace(1, 32, frames, nullptr);
    if (n == 0) {
        appendCrashLog(QStringLiteral("  <栈回溯为空>"));
        return;
    }
    appendCrashLog(QStringLiteral("  栈回溯(%1 帧,模块内偏移):").arg(n));
    for (USHORT i = 0; i < n; ++i) {
        const void* addr = frames[i];
        MEMORY_BASIC_INFORMATION mb{};
        QString one;
        if (VirtualQuery(addr, &mb, sizeof(mb)) && mb.Type == MEM_IMAGE) {
            HMODULE mod = static_cast<HMODULE>(mb.AllocationBase);
            wchar_t path[MAX_PATH] = {};
            if (mod && GetModuleFileNameW(mod, path, MAX_PATH)) {
                const QString file = QFileInfo(QString::fromWCharArray(path)).fileName();
                const uintptr_t base = reinterpret_cast<uintptr_t>(mb.AllocationBase);
                const uintptr_t at = reinterpret_cast<uintptr_t>(addr);
                one = QStringLiteral("    #%1 %2+0x%3")
                          .arg(i).arg(file).arg(at - base, 0, 16);
            }
        }
        if (one.isEmpty()) {
            one = QStringLiteral("    #%1 <非镜像地址 %2>")
                      .arg(i).arg(reinterpret_cast<quintptr>(addr), 0, 16);
        }
        appendCrashLog(one);
    }
}

/// 常见异常码:0xC0000005 访问违例 / 0xC0000409 栈溢出或 fail-fast /
/// 0xE06D7363 未捕获的 C++ 异常 / 0xC0000094 整数除零。
LONG WINAPI unhandledExceptionFilter(EXCEPTION_POINTERS* info) {
    const DWORD code = (info && info->ExceptionRecord) ? info->ExceptionRecord->ExceptionCode : 0;
    const void* address =
        (info && info->ExceptionRecord) ? info->ExceptionRecord->ExceptionAddress : nullptr;
    // 出错地址落在哪个模块(+偏移):地址本身因 ASLR 每次都变,模块名才是
    // 能对上号的。反查不到(堆上执行等)就只报地址。
    QString where;
    MEMORY_BASIC_INFORMATION mb{};
    if (address && VirtualQuery(address, &mb, sizeof(mb)) && mb.Type == MEM_IMAGE) {
        HMODULE mod = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                                   | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCWSTR>(address), &mod) && mod) {
            wchar_t path[MAX_PATH] = {};
            if (GetModuleFileNameW(mod, path, MAX_PATH)) {
                const QString file = QFileInfo(QString::fromWCharArray(path)).fileName();
                const uintptr_t base = reinterpret_cast<uintptr_t>(mod);
                const uintptr_t at = reinterpret_cast<uintptr_t>(address);
                where = QStringLiteral(" module=%1 offset=0x%2")
                            .arg(file)
                            .arg(at - base, 0, 16);
            }
        }
    }
    appendCrashLog(QStringLiteral("未处理异常 code=0x%1 address=%2%3")
                       .arg(static_cast<quint32>(code), 8, 16, QLatin1Char('0'))
                       .arg(reinterpret_cast<quintptr>(address), 0, 16)
                       .arg(where));
    appendStackTrace();                 // 栈回溯:下次崩溃能直接对上调用路径
    return EXCEPTION_EXECUTE_HANDLER;   // 记完即终止,不再弹系统崩溃框
}
#else
void appendStackTrace() {
    // Linux(M0b):backtrace + dladdr —— dladdr 给出 dli_fname/dli_fbase,
    // 与 Windows 分支"模块名 + 模块内偏移"完全同口径。
    void* frames[32] = {};
    const int n = ::backtrace(frames, 32);
    if (n <= 0) {
        appendCrashLog(QStringLiteral("  <栈回溯为空>"));
        return;
    }
    appendCrashLog(QStringLiteral("  栈回溯(%1 帧,模块内偏移):").arg(n));
    for (int i = 0; i < n; ++i) {
        Dl_info info{};
        QString one;
        if (::dladdr(frames[i], &info) && info.dli_fname) {
            const uintptr_t base = reinterpret_cast<uintptr_t>(info.dli_fbase);
            const uintptr_t at = reinterpret_cast<uintptr_t>(frames[i]);
            one = QStringLiteral("    #%1 %2+0x%3")
                      .arg(i)
                      .arg(QFileInfo(QString::fromLocal8Bit(info.dli_fname)).fileName())
                      .arg(at - base, 0, 16);
        }
        if (one.isEmpty()) {
            one = QStringLiteral("    #%1 <非镜像地址 %2>")
                      .arg(i).arg(reinterpret_cast<quintptr>(frames[i]), 0, 16);
        }
        appendCrashLog(one);
    }
}

/// POSIX 致命信号兜底:与 unhandledExceptionFilter 同角色。记日志 + 栈后
/// 恢复默认处置并重发,保留核心转储/退出码语义(SIGSEGV 类默认动作 = core)。
void posixCrashHandler(int sig) {
    appendCrashLog(QStringLiteral("致命信号 sig=%1").arg(sig));
    appendStackTrace();
    ::signal(sig, SIG_DFL);
    ::raise(sig);
}

void installPosixCrashHandlers() {
    for (const int sig : {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL}) {
        struct sigaction sa {};
        sa.sa_handler = posixCrashHandler;
        sigemptyset(&sa.sa_mask);
        // SA_RESETHAND:进 handler 即恢复默认,防同一信号再入死循环;
        // SA_NODEFER:配合 RESETHAND,重发走默认处置。
        sa.sa_flags = SA_RESETHAND | SA_NODEFER;
        ::sigaction(sig, &sa, nullptr);
    }
}
#endif  // Q_OS_WIN / Linux

void onTerminate() {
    appendCrashLog(QStringLiteral("std::terminate(未捕获的 C++ 异常 / noexcept 违反)"));
    std::abort();
}

} // namespace

#ifndef Q_OS_WIN
/// Linux 会话后端选择:Wayland 原生会话默认**改用 XWayland(xcb)**。
///
/// 为什么必须换(2026-11-17 像素级实测):
///   Wayland 协议**不允许客户端设置顶层窗口位置** —— xdg-shell 里根本没有
///   "move to (x, y)" 这条请求。QWidget::move() 在 wayland 插件下只更新 Qt
///   内部的 pos 缓存,合成器完全无视:实测同一个 500x400 色块,move(1200,300)
///   前后两次整屏截图,色块 bbox **逐像素完全一致**;同一份程序改
///   QT_QPA_PLATFORM=xcb 后,bbox 精确右移 298px(与请求 delta 相符)。
///
/// 这不是便签独有的问题 —— 贴边吸附、半隐藏、面板摆位、贴图定位**整类**
/// 依赖客户端定位,在 Wayland 原生下全部失效。而 docs/29 §8 已拍板
/// "v1 基线 = X11 全功能 + Wayland 能力探测降级",故默认走 XWayland:
/// 窗口仍由 KWin 合成显示,定位/吸附/热键(XGrabKey)/自动粘贴(XTest)全部可用。
///
/// 反直觉但关键:**截图不受影响**。xcap 的 Linux 后端按 `XDG_SESSION_TYPE`/
/// `WAYLAND_DISPLAY` 环境变量自己选路(capture.rs 的 wayland_detect),与 Qt
/// 的 QPA 插件无关 —— 强制 xcb 后走的仍是 portal/Wayland 采集,实测三屏
/// 全部返回正确物理尺寸。
///
/// 逃生口:显式设了 QT_QPA_PLATFORM 就完全尊重用户(用原生 wayland 调试
/// 合成器行为时不该被这个默认值挡住);`--native-wayland` 等价。
void preferXcbOnWaylandSession(int argc, char* argv[]) {
    if (!qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) return;   // 用户显式指定,尊重
    for (int i = 1; i < argc; ++i) {
        if (qstrcmp(argv[i], "--native-wayland") == 0) return;      // 显式要求原生
    }
    // 判据与 xcap 的 wayland_detect 同源(会话类型或 wayland display 变量),
    // 避免"Qt 认为是 wayland、xcap 认为是 x11"这类口径分叉。
    const QByteArray sessionType = qgetenv("XDG_SESSION_TYPE").toLower();
    const QByteArray wlDisplay = qgetenv("WAYLAND_DISPLAY").toLower();
    const bool waylandSession = sessionType == "wayland" || wlDisplay.contains("wayland");
    if (!waylandSession) return;
    // XWayland 不可达时不要硬切:没有 DISPLAY 就没有 X server,切过去 Qt 直接起不来。
    if (qEnvironmentVariableIsEmpty("DISPLAY")) return;
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("xcb"));
}
#endif

int main(int argc, char* argv[]) {
#ifndef Q_OS_WIN
    // ⚠️ 必须在 QApplication 构造之前:QPA 插件在 QGuiApplication 初始化时选定,
    //    晚于此刻再 qputenv 无效。理由与实测见 preferXcbOnWaylandSession。
    preferXcbOnWaylandSession(argc, argv);
#endif
    // 隐藏自启参数(与第一代 --hidden 语义一致);
    // --software / --hardware:强制 Qt Quick 用软件(CPU 光栅)/ 硬件(D3D11)后端,
    //   用于对比渲染后端的内存与手感(软件是默认,硬件用于 A/B 与显卡充足场景)。
    // --data-dir <path>:覆盖数据目录,验收/多实例调试用 —— **必须在任何
    //   appDataDir() 调用之前解析并生效**,否则会先落到真实数据目录。
    bool startHidden = false;
    bool softwareBackend = false;
    bool hardwareBackend = false;
    bool ownDataDir = false;   // 显式 --data-dir:验收/调试,不参与单实例门禁
    bool acceptancePage = false;   // --acceptance-page:验收用外部页面进程(见下)
    QString updateUrlOverride; // --update-url:验收注入的更新检查地址(必须早于 QML 装配)
    for (int i = 1; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        if (arg == QLatin1String("--hidden")) startHidden = true;
        else if (arg == QLatin1String("--software")) softwareBackend = true;
        else if (arg == QLatin1String("--hardware")) hardwareBackend = true;
        else if (arg == QLatin1String("--update-url") && i + 1 < argc)
            updateUrlOverride = QString::fromLocal8Bit(argv[++i]);
        else if (arg == QLatin1String("--data-dir") && i + 1 < argc) {
            nb::setAppDataDirOverride(QString::fromLocal8Bit(argv[++i]));
            ownDataDir = true;
        }
        // 验收用外部页面进程(由 --stitch-live-flow 拉起)。
        // ⚠️ 必须在这里解析:下面 QApplication 构造完就要早退,晚了就来不及 ——
        //    实测把置位放在后面的 flow 标志循环里,窗口永远不出现且毫无日志。
        //
        // ⚠️ **必须同时切独立数据目录**:否则会落到真实 data/,撞上单实例门禁被
        //    静默挡掉并立即退出(实测:进程 0.6s 内无声退出、窗口从未出现、
        //    子进程 pid=0;表象像"子进程启动失败",真因是门禁早退)。
        //    与其它验收流同一待遇 —— 它同样不碰用户数据。
        else if (arg == QLatin1String("--acceptance-page")) {
            acceptancePage = true;
            if (!ownDataDir) {
                const QString dir = QDir(QCoreApplication::applicationDirPath())
                                        .filePath(QStringLiteral("acceptance-data"));
                nb::setAppDataDirOverride(dir);
                ownDataDir = true;
            }
        }
    }

    // 单实例门禁:同一数据目录只允许一个实例。
    // ⚠️ 指定了 --data-dir 时**跳过**(验收/调试常与用户实例并存,且用的是
    //    独立数据目录,不存在竞争;否则第二次验收启动会被门禁静默挡掉)。
    // ⚠️ 验收模式(各种 --*-flow / --todo-groups)会**写库或改状态**,
    //    若调用方忘了配 --data-dir,默认落到真实数据目录里 —— 这里兜底切到独立目录,
    //    保证验收不污染用户数据。目录固定在 **exe 同级**的 `acceptance-data`(不用临时
    //    目录:临时目录受 TMP 环境变量影响,位置不确定,排查时反而找不到数据)。
    //    --todo-groups 只是读回,但同样要隔离:它靠脚本**先播种**数据才有效,
    //    而播种会写库。
    if (!ownDataDir) {
        for (int i = 1; i < argc; ++i) {
            const QString arg = QString::fromLocal8Bit(argv[i]);
            if (arg == QLatin1String("--todo-flow")
                || arg == QLatin1String("--todo-groups")
                || arg == QLatin1String("--clear-done-flow")
                || arg == QLatin1String("--settings-flow")
                || arg == QLatin1String("--restore-flow")
                || arg == QLatin1String("--clear-all-flow")
                || arg == QLatin1String("--update-flow")
                || arg == QLatin1String("--dump-monitors")
                || arg == QLatin1String("--capture-toolbar-flow")
                || arg == QLatin1String("--smart-capture-flow")
                || arg == QLatin1String("--smart-live-flow")
                || arg == QLatin1String("--smart-uia-flow")
                || arg == QLatin1String("--smart-settings-flow")
                || arg == QLatin1String("--hotkey-lifecycle-flow")
                || arg == QLatin1String("--quick-commands-flow")
                || arg == QLatin1String("--editor-flow")
                || arg == QLatin1String("--autostart-flow")
                || arg == QLatin1String("--stitch-flow")
                || arg == QLatin1String("--stitch-settings-flow")
                || arg == QLatin1String("--stitch-live-flow")
                || arg == QLatin1String("--note-flow")
                || arg == QLatin1String("--todo-layout-flow")
                || arg == QLatin1String("--log-rotate-flow")
                || arg == QLatin1String("--text-edit-flow")) {
                const QString dir = QDir(QCoreApplication::applicationDirPath())
                                        .filePath(QStringLiteral("acceptance-data"));
                const bool created = QDir().mkpath(dir);
                nb::setAppDataDirOverride(dir);
                ownDataDir = true;
                qWarning() << arg << "未指定 --data-dir,已改用" << dir
                           << "(建目录成功:" << created << ")以免污染真实数据";
                break;
            }
        }
    }
    // ⚠️ **门禁对象必须活到 main 返回**(2026-11-03 修)。
    // 原实现把它声明在上面的 if 块里,块一结束就析构 → single_instance.cpp 的
    // 析构里 ReleaseMutex + CloseHandle 提前归还了命名互斥量。命名内核对象在
    // **最后一个句柄关闭时即销毁**,于是紧接着的下一次启动 CreateMutexW 会成功、
    // ensure() 返回 true —— 两个完整实例并存:双托盘图标、两路剪贴板监听写同一个
    // data/、第二个实例的全局热键全部注册失败并弹「快捷键不可用(被其他程序占用)」。
    // 用户报的"快捷键冲突"正是这个,而不是热键本身。
    // (变量名用 gate 而非 instance:下面 make_unique 的 PanelWindow 在同类作用域里。)
    SingleInstance singleInstance;
    // 门禁键 = **数据目录**(见 single_instance.cpp 的 dirHash):
    // 两个用不同 --data-dir 的实例各写各的库,不该互相挡掉。
    // 此刻 QApplication 还没构造,故用 appDataDirEarly()(appDataDir() 依赖
    // applicationDirPath(),此时返回空串)。
    const QString instanceKey = nb::appDataDirEarly();
    if (!ownDataDir && !singleInstance.ensure(instanceKey)) {
        // 已有实例:激活它的窗口后退出(PanelWindow::nativeEvent 认领 WM_APP_ACTIVATE)
        singleInstance.activateExisting();
        return 0;
    }

    // ⚠️ **QApplication 故意活到进程结束**(2026-11-03,定位 0xC0000374)。
    //
    // Qt 有一条硬约束:**所有 QObject 必须在 QApplication 之前销毁**。而本进程的
    // 几个进程级状态都是静态对象,它们的析构排在 main 之后:
    //   · CoreFacade::instance()  —— Meyers 单例,是 QObject
    //   · g_overlays(QList<QPointer<OverlayWidget>>)—— QPointer 析构要碰 QObject 的弱引用
    //   · 若干 static QImage
    // 栈上的 QApplication 会在 main return 时先析构,于是上面这些静态 Qt 对象在
    // **QApplication 已死**之后才析构 —— 它们析构时要访问 Qt 的全局状态,那已经拆了。
    //
    // 实测证据(退出期埋点 + HeapValidate):
    //   · 崩溃发生在 RESULT 打印之后;
    //   · 退出前与 exec() 返回后 HeapValidate(GetProcessHeap()) 均为 **OK**
    //     → 损坏不在业务执行期,只在拆卸期;
    //   · 崩溃由 CRT 在 free 时发现,走 fast-fail,**不落 [CRASH] 日志**;
    //   · 概率 ~5-13%(取决于当时遗留了多少连接/子对象/事件队列状态)。
    // 改为堆分配且**不 delete**:Qt 与所有静态 Qt 对象的析构顺序因此正确,
    // 进程退出由操作系统统一回收(这是 Qt 桌面应用的常规做法,不是"泄漏")。
    auto* app = new QApplication(argc, argv);
    QApplication::setApplicationName("Nextboard");
    // 验收用外部页面进程:只需要一个能画色带的 QWidget,不初始化核心/面板/QML。
    // ⚠️ 必须在这里就返回 —— 再往下走会写数据目录、抢单实例门禁、起托盘。
    if (acceptancePage) {
        nb::runAcceptancePage(argc, argv);
        return 0;
    }
    QApplication::setOrganizationName("Nextboard");
    // KDE Wayland 适配:desktopFileName = portal 的 app_id 依据。Qt 以它向
    // portal 注册应用(缺了会告警 "Unable to register application with portal
    // registry"),KWin 的任务栏分组/图标回退也读它。名字必须与安装态的
    // nextboard.desktop 同名(packaging/nextboard.desktop.in);开发态无 .desktop
    // 也无害 —— portal 拒绝的是"没有 app_id",不是"app_id 无文件"。
    QApplication::setDesktopFileName(QStringLiteral("nextboard"));
    // 应用图标:主面板标记(AppMark)的 ico 版,已打进 Qt 资源(不依赖工作目录)。
    // 设为全局窗口图标 → 任务栏 / 窗口左上角 / QMessageBox 都用它;
    // 托盘图标也取这里的值(见 tray.cpp),保证同源。
    QApplication::setWindowIcon(QIcon(QStringLiteral(":/resources/nextboard.ico")));
    // 常驻托盘(第一代语义):关闭/隐藏最后一个窗口不退出,退出仅走托盘菜单
    QApplication::setQuitOnLastWindowClosed(false);
    // 数据目录(exe 同级 data/):日志、设置、数据库、截图 blob 全部落在这一处。
    // 必须在装日志处理器之前建好,否则首条日志无处可写(表现为"静默无日志")。
    const bool dataDirReady = nb::ensureAppDataDir();
    qInstallMessageHandler(fileMessageHandler);
#if defined(Q_OS_WIN)
    ::SetUnhandledExceptionFilter(unhandledExceptionFilter);
#else
    installPosixCrashHandlers();
#endif
    std::set_terminate(onTerminate);
    qInfo() << "Nextboard starting, appDir =" << QCoreApplication::applicationDirPath();
    if (dataDirReady) qInfo() << "data dir =" << nb::appDataDir();
    else qWarning() << "数据目录创建失败(安装目录需可写):" << nb::appDataDir();
#ifndef Q_OS_WIN
    // 会话能力清单(docs/29 §8 能力探测降级):一条日志回答"该会话下哪些腿可用"。
    nb::logSessionCaps();
#endif
    // 开机自启的命令行形态升级:0.2.0 及更早的应用内开关只写 `"<exe>"`,不带
    // --hidden,于是"设置里开了自启 → 每次开机主面板抢焦点弹出"。已启用但命令行
    // 是旧形态时就地改写(用户不必去设置页关了再开)。安装器自己的 SecAutoStart
    // 从一开始就带 --hidden,这里补齐应用内开关这条路径 —— docs/04 §8 D11。
    if (nb::auto_start::refreshCommandLineIfStale())
        qInfo() << "auto_start: 自启命令行已升级为带 --hidden(开机静默驻留托盘)";

    // 启动分段读数:基线高时据此定位是"Qt 运行时 / nbcore / QML 装配 / 面板 QML 树"
    // 哪一段吃掉的,而不是靠猜。
    nb::logMemory("app-init");   // Qt 运行时 + 平台插件,尚未加载任何 QML

    // 1. nbcore 初始化(数据目录、通知窗口稍后由面板提供;先 0 = 仅全局通知)。
    nb::CoreBridge& core = nb::CoreBridge::instance();
    QString initError;
    if (!core.init(startHidden, &initError)) {
        qCritical() << "nbcore init failed:" << initError;
        QMessageBox::critical(nullptr, "Nextboard", QStringLiteral("核心初始化失败:%1").arg(initError));
        return 1;
    }
    qInfo() << "nbcore ready";
    nb::logMemory("core-ready");   // + nbcore.dll(Rust 运行时 + SQLite)

    // 渲染后端:必须在**构造第一个 QQuickWindow 之前**设定(官方文档),运行期不可切换,
    // 故为"重启生效"设置。**默认软件(CPU 光栅)**:实测比硬件(D3D11)后端省
    // ~55MB 首帧 / ~101MB 稳态(隐藏态 231MB → 130MB),是唯一"开箱即超预算"的来源
    // (docs/06-memory-optimization.md §1)。设置项或 --hardware 可切回硬件后端。
    // 命令行开关优先级高于设置,便于 A/B 与排障。
    //
    // 启动设置快照:渲染后端判定 / QML 主题 / 面板初始尺寸三处共用这一次
    // get_settings(同一时刻同一内容,此前各读一次 ×3)。后续的模式切换、设置页
    // 改动仍走实时读取,不受快照影响。
    const QJsonObject startupSettings = core.call("get_settings").value("data").toObject();
    const bool softwareFromSettings = startupSettings.value("softwareRender").toBool(true);
    const bool useSoftware = hardwareBackend ? false : (softwareBackend || softwareFromSettings);
    if (useSoftware) {
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
        qInfo() << "Qt Quick graphics API = Software"
                << (softwareBackend ? "(--software 覆盖)" : "(设置项/默认)");
    } else {
        qInfo() << "Qt Quick graphics API = Hardware (D3D11)"
                << (hardwareBackend ? "(--hardware 覆盖)" : "(设置项)");
    }

    // 2. QML 装配(类型/单例注册)→ 主面板
    // 更新检查地址的验收覆盖必须落在 QML 装配**之前**:`updateCheckUrl` 是 CONSTANT 属性,
    // 绑定时读一次就定型 —— 晚设不会生效(表现为"验收仍在打编译期那个空地址")。
    if (!updateUrlOverride.isEmpty())
        nb::CoreFacade::setUpdateCheckUrlOverride(updateUrlOverride);
    // 验收模式:任一 --*-flow / --todo-groups 出现即置位(必须早于 PanelWindow
    // 构造,QML 绑定初始化时要读到)。Main.qml 据此门控 acceptanceState ——
    // 产品路径不再为断言维持一串活绑定。
    for (int i = 1; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        if (arg.endsWith(QStringLiteral("-flow")) || arg == QLatin1String("--todo-groups")
            || arg == QLatin1String("--overlay-screen-flow")
            || arg == QLatin1String("--overlay-hotkey-flow")
            || arg == QLatin1String("--overlay-backfill-flow")) {
            nb::PanelWindow::setAcceptanceModeForNextInstance();
            break;
        }
    }
    nb::setupQmlEnvironment(startupSettings);
    nb::logMemory("qml-env");      // + Qt Quick Controls 风格与全局字体
    nb::PanelWindow panel(core, startupSettings);
    nb::logMemory("panel-built");  // + 主面板 QQuickWidget 与整棵 QML 树(含列表)
    nb::qmlAttachPanel(&panel);
    if (startHidden) {
        // 开机自启(--hidden):**不上屏**,而不是"显示后立刻隐藏"(后者会闪一帧)。
        panel.prepareHiddenStart();
    } else {
        panel.showAtCursor();
    }
    // 内存基线:此后每个关键事件都有一条读数,便于做前后对比(S6.5 验收)
    nb::logMemory("startup");

    // 翻译已并入主面板,做成「整窗模式切换」(不再是独立顶层窗口)。
    // 三条打开链路(面板按钮 / 条目右键 / 全局热键)统一走 translatePrefill →
    // panel.showTranslate(跟随光标);托盘链路走 translatePrefillCentered(居中屏幕)。
    // 于是不再有第二个 QQmlEngine 与它自己的场景图/渲染栈 —— 这是内存收口的主要收益。
    QObject::connect(&nb::CoreFacade::instance(), &nb::CoreFacade::translatePrefill,
                     &panel, [&panel](const QString& text) {
        panel.showTranslate(text, nb::PanelWindow::Orientation::AtCursor);
    });
    QObject::connect(&nb::CoreFacade::instance(), &nb::CoreFacade::translatePrefillCentered,
                     &panel, [&panel](const QString& text) {
        panel.showTranslate(text, nb::PanelWindow::Orientation::ScreenCenter);
    });

    // --screenshot <path>:启动后延时自截(grab 渲染结果),自动化验收用。
    // --query <text>:与 --screenshot 联动,先注入搜索词再截图(验收搜索链路)。
    // --settings:与 --screenshot 联动,先打开设置抽屉再截图(验收懒构建链路)。
    // --translate <text>:与 --screenshot 联动,切到翻译页并预填原文再截图
    //   (验收翻译页;原文非空会自动翻译,顺带覆盖译文区)。
    QString shotPath, queryText, translateText;
    bool openSettings = false;
    bool todoFlow = false;
    bool clearDoneFlow = false;
    bool settingsFlow = false;
    bool restoreFlow = false;
    bool clearAllFlow = false;
    bool updateFlow = false;
    bool todoGroups = false;
    bool dumpMonitors = false;
    QString overlayScreenTarget;      // --overlay-screen-flow <屏名>(直接建遮罩)
    QString overlayHotkeyTarget;      // --overlay-hotkey-flow <屏名>(复刻热键时序)
    QString overlayBackfillTarget;    // --overlay-backfill-flow <屏名>(异步补图恢复)
    bool captureToolbarFlow = false;
    bool smartCaptureFlow = false;
    bool smartLiveFlow = false;
    bool smartUiaFlow = false;
    bool smartSettingsFlow = false;
    bool hotkeyLifecycleFlow = false;
    bool quickCommandsFlow = false;
    bool editorFlow = false;
    bool autoStartFlow = false;
    bool stitchFlow = false;
    bool stitchSettingsFlow = false;
    bool stitchLiveFlow = false;
    bool noteFlow = false;
    bool todoLayoutFlow = false;
    bool logRotateFlow = false;
    bool textEditFlow = false;
    for (int i = 1; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        if (arg == QLatin1String("--screenshot") && i + 1 < argc)
            shotPath = QString::fromLocal8Bit(argv[++i]);
        else if (arg == QLatin1String("--query") && i + 1 < argc)
            queryText = QString::fromLocal8Bit(argv[++i]);
        else if (arg == QLatin1String("--translate") && i + 1 < argc)
            translateText = QString::fromLocal8Bit(argv[++i]);
        else if (arg == QLatin1String("--settings"))
            openSettings = true;
        // 待办交互验收:走"新建卡片 → 开浮层 → 拨轮 → 确定 → 保存"整条链路,
        // 结果(浮层几何/字段值/是否关闭)打日志供脚本断言。
        else if (arg == QLatin1String("--todo-flow"))
            todoFlow = true;
        // 清空已完成待办验收:播种归档 → 切待办视图 → 真实点击「清空已完成」
        // → 点确认 → 读库断言(见 acceptance.cpp 的 runClearDoneFlow)。
        else if (arg == QLatin1String("--clear-done-flow"))
            clearDoneFlow = true;
        // 设置抽屉交互验收:手输数值保存 / 抽屉模态与三种关闭路径 / 待办页签
        // 恒显示(见 acceptance.cpp 的 runSettingsFlow)。
        else if (arg == QLatin1String("--settings-flow"))
            settingsFlow = true;
        // 恢复/导入验收:确认真实点击驱动"备份 zip 的消费端"(见 runRestoreFlow)。
        else if (arg == QLatin1String("--restore-flow"))
            restoreFlow = true;
        // 清空全部数据验收:播种剪贴板 + 待办 → 真实点击「清空全部数据」→ 点确认
        // → 读库断言全清(见 runClearAllFlow)。
        else if (arg == QLatin1String("--clear-all-flow"))
            clearAllFlow = true;
        // 更新检查验收:真实点击「检查更新」(检查地址由 --update-url 指向本地 fixture)。
        else if (arg == QLatin1String("--update-flow"))
            updateFlow = true;
        // 待办分组自检:只读回各行分组键(配合脚本播种数据验证组标题分界点)。
        else if (arg == QLatin1String("--todo-groups"))
            todoGroups = true;
        // 多屏配对自检:打印两端显示器清单并核对按名配对/底图自洽性。
        else if (arg == QLatin1String("--dump-monitors"))
            dumpMonitors = true;
        // 多屏遮罩落屏自检:把光标移到指定屏,再走真实截图入口看遮罩建在哪。
        else if (arg == QLatin1String("--overlay-screen-flow") && i + 1 < argc)
            overlayScreenTarget = QString::fromLocal8Bit(argv[++i]);
        // 同上,但先显示面板再收起 —— 复刻按热键的完整时序。
        else if (arg == QLatin1String("--overlay-hotkey-flow") && i + 1 < argc)
            overlayHotkeyTarget = QString::fromLocal8Bit(argv[++i]);
        // 异步补图失败后的恢复自检:清空某屏底图后走"按下鼠标"路径,断言补回来。
        else if (arg == QLatin1String("--overlay-backfill-flow") && i + 1 < argc)
            overlayBackfillTarget = QString::fromLocal8Bit(argv[++i]);
        // 框选浮条 + 标注态验收:真遮罩 + 真鼠标事件,断言标注落点与合成图
        // (见 host/capture_toolbar_flow.cpp)。不写库,故不进 --data-dir 门禁。
        else if (arg == QLatin1String("--capture-toolbar-flow"))
            captureToolbarFlow = true;
        // 编辑器裁剪/旋转验收:引擎级 + 真窗口端到端(见 host/editor_flow.cpp)。
        // 不写库,故不进 --data-dir 门禁。
        else if (arg == QLatin1String("--smart-capture-flow"))
            smartCaptureFlow = true;
        else if (arg == QLatin1String("--smart-live-flow"))
            smartLiveFlow = true;
        else if (arg == QLatin1String("--smart-uia-flow"))
            smartUiaFlow = true;
        else if (arg == QLatin1String("--smart-settings-flow"))
            smartSettingsFlow = true;
        // 热键生命周期验收(docs/29 §3):回归"退出期 WM_HOTKEY 经悬垂指针闪退"。
        else if (arg == QLatin1String("--hotkey-lifecycle-flow"))
            hotkeyLifecycleFlow = true;
        else if (arg == QLatin1String("--quick-commands-flow"))
            quickCommandsFlow = true;
        else if (arg == QLatin1String("--editor-flow"))
            editorFlow = true;
        // 自启形态验收:真实读写 Run 键,断言应用内开关写的命令行带 --hidden
        // (与安装器同形态)。会临时改写用户的 Run 键,结束前必定还原。
        else if (arg == QLatin1String("--autostart-flow"))
            autoStartFlow = true;
        // 长截图验收:构造帧跑通 append→finish→abort,断言位移/缺口/会话隔离。
        // 纯内存图像运算,不写库,故不进 --data-dir 门禁。
        else if (arg == QLatin1String("--stitch-flow"))
            stitchFlow = true;
        // 长截图设置往返验收:写读比 + 非法值拒绝。会改设置,**必须**配 --data-dir。
        else if (arg == QLatin1String("--stitch-settings-flow"))
            stitchSettingsFlow = true;
        // 长截图真实采集验收:真窗口 + 真滚动 + 真采屏。会移动鼠标抓屏,故隔离数据目录。
        else if (arg == QLatin1String("--stitch-live-flow"))
            stitchLiveFlow = true;
        // 桌面便签交互验收(docs/20 §10.2):会移动真实光标,故隔离数据目录。
        else if (arg == QLatin1String("--note-flow"))
            noteFlow = true;
        // 编辑卡片字段顺序验收(docs/21):纯读回,不写库
        else if (arg == QLatin1String("--todo-layout-flow"))
            todoLayoutFlow = true;
        // 日志轮转验收:临时目录里造文件逼出滚动,断言单代语义与不丢最后一条。
        // 纯文件操作,不写库、不碰真实日志。
        else if (arg == QLatin1String("--log-rotate-flow"))
            logRotateFlow = true;
        // 文本条目编辑验收(3.1):原地改写正文,断言 preview/byte_size/FTS/
        // 标签固定来源全部跟随或保留。会写库,故进 --data-dir 门禁。
        else if (arg == QLatin1String("--text-edit-flow"))
            textEditFlow = true;
    }
    // 待办交互验收(--todo-flow):真实点击驱动整条链路,逻辑见 host/acceptance.cpp
    //
    // ⚠️ 全部经 singleShot(0) 进事件循环后再跑:同步型流程(stitch-flow 等)末尾的
    //    QApplication::quit() 若在 exec() **之前**调用会被丢弃(经典 Qt 陷阱),
    //    表现为"断言全过但进程永远不退出"(实测 stitch-flow 卡死于此)。
    //    panel 等栈对象活得比 singleShot 回调久(exec 在 main 末尾),捕获安全。
    const auto runFlow = [](std::function<void()> flow) {
        QTimer::singleShot(0, qApp, [flow = std::move(flow)] { flow(); });
    };
    if (todoFlow) runFlow([&panel] { nb::runTodoAcceptanceFlow(panel); });
    if (clearDoneFlow) runFlow([&panel] { nb::runClearDoneFlow(panel); });
    if (settingsFlow) runFlow([&panel] { nb::runSettingsFlow(panel); });
    if (restoreFlow) runFlow([&panel] { nb::runRestoreFlow(panel); });
    if (clearAllFlow) runFlow([&panel] { nb::runClearAllFlow(panel); });
    if (updateFlow) {
        // 「打开下载页」在验收里降级为日志:真起浏览器会抢焦点、干扰断言,也没法反复跑
        // (docs/07-auto-update.md §11.2)。真实打开由发布前人工冒烟覆盖。
        nb::CoreFacade::setBrowserLaunchDisabledForAcceptance(true);
        runFlow([&panel] { nb::runUpdateFlow(panel); });
    }
    if (todoGroups) runFlow([&panel] { nb::reportTodoGroups(panel); });
    if (dumpMonitors) runFlow([] { nb::reportMonitors(); });
    if (!overlayScreenTarget.isEmpty()) {
        nb::setAcceptancePanel(&panel);
        runFlow([&overlayScreenTarget] { nb::runOverlayScreenFlow(overlayScreenTarget); });
    }
    if (!overlayHotkeyTarget.isEmpty()) {
        nb::setAcceptancePanel(&panel);
        runFlow([&overlayHotkeyTarget] { nb::runOverlayScreenHotkeyFlow(overlayHotkeyTarget); });
    }
    if (!overlayBackfillTarget.isEmpty()) {
        runFlow([&overlayBackfillTarget] { nb::runOverlayBackfillFlow(overlayBackfillTarget); });
    }
    if (captureToolbarFlow) runFlow([] { nb::runCaptureToolbarFlow(); });
    if (smartCaptureFlow) runFlow([] { nb::runSmartCaptureFlow(); });
    if (smartLiveFlow) runFlow([] { nb::runSmartLiveFlow(); });
    if (smartUiaFlow) runFlow([] { nb::runSmartUiaFlow(); });
    if (smartSettingsFlow) runFlow([&panel] { nb::runSmartSettingsFlow(panel); });
    if (hotkeyLifecycleFlow) runFlow([&panel] { nb::runHotkeyLifecycleFlow(panel); });
    if (quickCommandsFlow) runFlow([&panel] { nb::runQuickCommandsFlow(panel); });
    if (editorFlow) runFlow([] { nb::runEditorFlow(); });
    if (autoStartFlow) runFlow([] { nb::runAutoStartFlow(); });
    if (stitchFlow) runFlow([] { nb::runStitchFlow(); });
    if (stitchSettingsFlow) runFlow([] { nb::runStitchSettingsFlow(); });
    if (stitchLiveFlow) runFlow([] { nb::runStitchLiveFlow(); });
    if (noteFlow) runFlow([] { nb::runNoteAcceptanceFlow(); });
    if (todoLayoutFlow) runFlow([&panel] { nb::runTodoLayoutFlow(panel); });
    if (logRotateFlow) runFlow([] { nb::runLogRotateFlow(); });
    if (textEditFlow) runFlow([] { nb::runTextEditFlow(); });
    // 贴图 DPI 探针(--pin-probe <path>):以四角色块的测试图建一枚贴图,渲染
    // 稳定后 grab() 存档再退出。回归件:2026-10-26 缩放缓存误用 DPR 画布,
    // 高分屏上贴图内容放大 1/d² 且裁边 —— 本探针在任何缩放比下都可断言
    // "四个角色块完整在框内"。
    for (int i = 1; i < argc; ++i) {
        if (QString::fromLocal8Bit(argv[i]) == QLatin1String("--pin-probe")
            && i + 1 < argc) {
            const QString probePath = QString::fromLocal8Bit(argv[++i]);
            QTimer::singleShot(800, qApp, [probePath] {
                QImage img(480, 320, QImage::Format_ARGB32_Premultiplied);
                img.fill(0xFFF5F5F5);
                {
                    QPainter p(&img);
                    p.fillRect(0, 0, 60, 60, QColor(220, 30, 30));        // 左上 红
                    p.fillRect(420, 0, 60, 60, QColor(30, 160, 30));      // 右上 绿
                    p.fillRect(0, 260, 60, 60, QColor(30, 30, 220));      // 左下 蓝
                    p.fillRect(420, 260, 60, 60, QColor(220, 200, 30));   // 右下 黄
                    p.fillRect(200, 120, 80, 80, QColor(20, 20, 20));     // 中央 黑
                }
                nb::PinContent content;
                content.idPrefix = QStringLiteral("pinprobe");
                content.image = img;
                auto* pin = new nb::PinWindow(content, nb::PinOptions{});
                pin->setAttribute(Qt::WA_DeleteOnClose);
                pin->show();
                QTimer::singleShot(600, pin, [pin, probePath] {
                    qInfo() << "pin-probe ->" << probePath;
                    pin->grab().save(probePath);
                    QApplication::quit();
                });
            });
            break;
        }
    }
    if (!shotPath.isEmpty()) {
        QTimer::singleShot(5000, &panel, [path = shotPath, queryText, openSettings,
                                          translateText, &panel] {
            if (!queryText.isEmpty()) panel.applySearchText(queryText);
            if (openSettings) panel.openSettingsPanel();
            if (!translateText.isEmpty()) {
                // 翻译页要"停留"(失焦不隐藏),居中摆放也让自截位置确定
                panel.showTranslate(translateText, nb::PanelWindow::Orientation::ScreenCenter);
            }
            // 再给一拍防抖 + 刷新时间
            QTimer::singleShot(800, &panel, [path, &panel] {
                qInfo() << "self-screenshot ->" << path;
                panel.grab().save(path);
                QApplication::quit();
            });
        });
    }

    // 3. 托盘与热键
    nb::Tray tray(panel, core);
    nb::Hotkeys hotkeys(panel, core);
    // 快捷指令分发器(docs/24):Rail 按钮与设置页经 CoreFacade 转发到这里。
    // 注入必须在 QML 首次调用前 —— 面板构建(QML 装配)在 main 更早处,
    // 但 QML 侧只在 rail 渲染/设置页打开时才调 catalog,此刻注入已完成。
    nb::QuickCommands quickCommands(panel, core);
    nb::CoreFacade::instance().setQuickCommands(&quickCommands);
    // 注入完成后广播一次:rail 的首次 refresh 发生在面板构造期(Component.onCompleted),
    // 早于本注入 —— app 图标提取(appIconUrl 转发)那时拿不到 dispatcher,永远空。
    // 这条广播让 rail 再刷一次,真实图标才能上栏。
    nb::CoreFacade::instance().notifySettingsChanged();
    // 设置里改完快捷键后重新注册(信号由 CoreFacade 发出,避免它依赖 Hotkeys 实例)
    QObject::connect(&nb::CoreFacade::instance(), &nb::CoreFacade::hotkeysChanged,
                     &hotkeys, &nb::Hotkeys::applyFromSettings);

    // 待办到点(remind/notify):托盘气泡 + 列表/角标刷新(docs/05-todo.md §4.3)。
    // 面板**不自动弹出** —— 气泡点击才弹(§6.5,避免打扰)。
    // ⚠️ 连接必须在 tray 构造之后(tray 是栈对象,先声明先构造)。
    QObject::connect(&panel, &nb::PanelWindow::todoDue, &tray, &nb::Tray::onTodoDue);
    // 气泡点击(QSystemTrayIcon::messageClicked)→ 弹面板并切"待办"视图
    QObject::connect(&nb::CoreFacade::instance(), &nb::CoreFacade::todosRequested,
                     &panel, &nb::PanelWindow::showCenteredOnTodos);
    // 托盘「今日待办」子菜单点击某条 → 弹面板定位高亮该条
    QObject::connect(&nb::CoreFacade::instance(), &nb::CoreFacade::todoOpenRequested,
                     &panel, &nb::PanelWindow::showCenteredOnTodo);

    // nbcore 通知 HWND = 主面板窗口;WM_APP → PanelWindow::clipChanged
    // → ClipEntryModel::refresh(200ms 去抖)。
#if defined(Q_OS_WIN)
    core.setNotifyHwnd(panel.nativeHandle());
#else
    // Linux(M1/R3):通知走管道 fd —— 核心写消息 id,面板 QSocketNotifier
    // 读到后 emit 同一组信号(clipChanged / todoDue),UX 链路与 Windows 等价。
    panel.setupCoreNotifyChannel();
#endif
    // 发布本实例的面板 HWND:被拒绝的第二个实例据此刻点投递 WM_APP_ACTIVATE。
    // 必须在这里(窗口已创建、nativeHandle() 有效)而不是更早 —— 早于窗口创建的
    // winId() 会递归触发 CreateWindowEx(见 panel_window.cpp 的警告)。
    singleInstance.publishWindow(panel.nativeHandle());
#if !defined(Q_OS_WIN)
    // Linux(M0b):QLocalServer 通道的唤起请求 → 与 Windows 的 WM_APP_ACTIVATE
    // 分支同语义(延后一拍 showAtCursor,理由见 panel_window.cpp 该分支注释)。
    QObject::connect(&singleInstance, &SingleInstance::activateRequested, &panel,
                     [&panel] { QTimer::singleShot(0, &panel, [&panel] { panel.showAtCursor(); }); });
#endif

    // ---- 桌面便签(docs/20-todo-sticky-note.md)----
    // 启动恢复:只为 todo_note.visible=1 的行建窗(visible=0 是"几何记忆")。
    // ⚠️ 必须在 setNotifyHwnd 之后:恢复时会读库,而库通知目标此刻才就位。
    nb::NoteRegistry::instance().restoreAll();
    // 启动自动备份(24h 节流,后台线程,保留最近 3 份):静默数据安全网。
    // 放在恢复之后:此时核心就绪、且启动高峰的写库(恢复/迁移)已落定。
    nb::CoreFacade::instance().maybeAutoBackup();
    // 面板改动(改标题/备注/完成/删除)→ 便签同步。
    //
    // ⚠️ 必须接 **PanelWindow::clipChanged**,不是 CoreFacade::clipChanged
    //    (2026-10-18 修"编辑待办后便签不刷新,要关掉重贴才变"):
    //    core 的 WM_APP_CLIP_CHANGED 由 PanelWindow::nativeEvent 转发成
    //    PanelWindow::clipChanged —— **所有** sqlite 写入(含 todo_update /
    //    todo_set_done / todo_delete)都走这一条;
    //    而 CoreFacade::clipChanged 只在宿主 C++ 主动调 notifyClipChanged() 的
    //    两处(截图入库、编辑器提交)发,面板内的编辑根本不经过它。
    //    接错信号的症状正是"便签永远停在打开那一刻的内容"。
    // 同步本身 200ms 去抖:clipChanged 由**所有** sqlite 写入触发(含每一次
    // 剪贴板入库),连续复制粘贴时每次复制都会全量拉一次 todo_note_list FFI。
    // syncFromCore 有"无便签早退/内容不变不回灌"兜底,这里只合并突发。
    auto* noteSyncDebounce = new QTimer(&panel);
    noteSyncDebounce->setSingleShot(true);
    noteSyncDebounce->setInterval(200);
    QObject::connect(noteSyncDebounce, &QTimer::timeout, &panel,
                     [] { nb::NoteRegistry::instance().syncFromCore(); });
    QObject::connect(&panel, &nb::PanelWindow::clipChanged, &panel,
                     [noteSyncDebounce] { noteSyncDebounce->start(); });
    // 屏幕增删/分辨率变化:全部重夹回各自可用区(拔副屏后不留虚空的窗口)
    //
    // ⚠️ 两条链路都要接(2026-11-03 补):便签与贴图是**两套独立窗口**,
    //    原先只接了便签 —— 贴图停在被拔掉那块屏的坐标上会留在虚空里,而贴图
    //    是 Qt::Tool、不占任务栏、不进 Alt+Tab、托盘也没有列表,用户**没有任何
    //    手段**把它找回来(便签至少还有托盘菜单兜底)。
    QObject::connect(qApp, &QGuiApplication::screenAdded, &panel, [] {
        nb::NoteRegistry::instance().reclampAll();
        nb::CoreFacade::instance().reclampAllPins();
    });
    QObject::connect(qApp, &QGuiApplication::screenRemoved, &panel, [] {
        nb::NoteRegistry::instance().reclampAll();
        nb::CoreFacade::instance().reclampAllPins();
    });

    const int rc = app->exec();

    // ⚠️ **必须先把线程池排空,再拆核心**(2026-11-03,定位 0xC0000374)。
    //
    // 实测时序(埋点日志):
    //   35.545 WORKER enter call:"ocr_entry"   ← 翻译链路把 OCR 丢进 QThreadPool
    //   35.583 EXIT after-exec  active=1       ← exec() 已返回,Qt 开始销毁
    //   35.584 EXIT after-shutdown
    //   35.973 WORKER exit call:"ocr_entry"    ← worker 在主线程离开后又跑了 389ms
    //
    // 危害有三层:
    //   ① `AsyncCall::run()` 收尾要 `QMetaObject::invokeMethod(&CoreFacade::instance(), …)`,
    //      而 CoreFacade/CoreBridge 都是**函数级静态单例**,正处在静态析构期 ——
    //      对已销毁对象投递事件是堆损坏(0xC0000374),且它由 CRT 在 free 时发现,
    //      属 fast-fail,**不会**落 `[CRASH]` 日志(与现场"断言全过、退出即消失、
    //      无崩溃条目"完全吻合;偶发是因为 OCR 首次建引擎耗时不定)。
    //   ② ffi.rs 的 nb_shutdown 注释明确要求"只能在宿主确认没有任何 nb_call 在执行时
    //      调用" —— 此前宿主从不排空线程池,这条契约**从未被满足**。
    //   ③ 静态析构期 nbcore.dll 仍在(刻意不 FreeLibrary),但 Rust 侧状态与
    //      Qt 侧单例的存活期不再有保证。
    //
    // 5s 超时是兜底:正常任务(OCR/二维码/translate)都在秒级内结束;真卡死时
    // 宁可带着风险退出,也不能让用户点"退出"后进程挂住。
    if (!QThreadPool::globalInstance()->waitForDone(5000)) {
        qWarning() << "退出:线程池 5s 内未排空(仍有"
                   << QThreadPool::globalInstance()->activeThreadCount()
                   << "个任务在跑),继续退出";
    }
    core.shutdown();
    return rc;
}
