#include "session_caps.hpp"

#include <QDebug>
#include <QGuiApplication>
#include <QWidget>

#if defined(Q_OS_WIN)
// Windows:全部能力恒定,探测与助手都不参与(调用方各自有 Win32 路径)。
namespace nb {
const SessionCaps& sessionCaps() {
    static const SessionCaps caps{};
    return caps;
}
void logSessionCaps() {}
bool setX11WindowTopMost(QWidget*, bool) { return false; }
} // namespace nb
#else
// Linux:QPA 插件 × X server 可达性 的二维判定 + X11 property 置顶。
#include <QByteArray>

#include <X11/Xatom.h>
#include <X11/Xlib.h>

namespace nb {
namespace {

/// wayland 插件下 XWayland 是否可达:XOpenDisplay(nullptr) 探测。XGrabKey/XTest
/// 的自有连接本来就各自开 X 连接(hotkeys.cpp/auto_paste.cpp),这里只为判定,
/// 开了立即关。返回 Display* 供置顶助手复用(避免二次连接)。
Display* tryOpenXDisplay() {
    if (qEnvironmentVariableIsEmpty("DISPLAY")) return nullptr;
    Display* d = XOpenDisplay(nullptr);
    return d;
}

} // namespace

const SessionCaps& sessionCaps() {
    static const SessionCaps caps = [] {
        SessionCaps c;
        // 1) QPA 插件:QGuiApplication 已构造时用 platformName(权威);未构造
        //    兜底环境变量(与 Qt 的解析顺序对齐:QT_QPA_PLATFORM > 默认探测)。
        const QByteArray explicitP = qgetenv("QT_QPA_PLATFORM");
        if (qGuiApp) {
            const QString name = QGuiApplication::platformName();
            static const QByteArray persisted = name.toUtf8();
            c.qpaPlatform = persisted.constData();
        } else if (!explicitP.isEmpty()) {
            static const QByteArray persisted = explicitP;
            c.qpaPlatform = persisted.constData();
        } else {
            c.qpaPlatform = "auto";
        }
        // 2) 会话类型:XDG_SESSION_TYPE(Wayland 会话/桌面环境标准变量)。
        const QByteArray st = qgetenv("XDG_SESSION_TYPE");
        static const QByteArray persistedSt = st;
        c.sessionType = persistedSt.constData();
        // 3) X server 可达性:xcb 插件 = 必可达;wayland 插件下看 XWayland。
        const bool xcbPlugin = c.qpaPlatform == QByteArray("xcb");
        Display* probe = xcbPlugin ? nullptr : tryOpenXDisplay();
        c.x11LegAvailable = xcbPlugin || probe != nullptr;
        // 4) 置顶:同一判定 —— property 写进的就是那台 X server。
        //    注意 Wayland 原生窗口不吃 property,wayland 插件下即使 XWayland
        //    可达,置顶也只对"本应用经 xcb 建的窗口"才有意义 → 判 xcbPlugin。
        c.topMostAvailable = xcbPlugin;
        if (probe) XCloseDisplay(probe);
        return c;
    }();
    return caps;
}

void logSessionCaps() {
    const SessionCaps& c = sessionCaps();
    qInfo().nospace() << "会话能力: qpa=" << c.qpaPlatform
                      << " session=" << (c.sessionType[0] ? c.sessionType : "?")
                      << " x11腿(XGrabKey/XTest)=" << (c.x11LegAvailable ? "可用" : "不可用")
                      << " 置顶=" << (c.topMostAvailable ? "X11" : "不可用(降级)");
    if (c.qpaPlatform == QByteArray("wayland") && c.x11LegAvailable) {
        // 仅在**显式**要求原生 Wayland 时才会到这里 —— 默认路径已被
        // main.cpp 的 preferXcbOnWaylandSession 切到 xcb。此时:
        //   热键由 hotkeys.cpp 的 GlobalShortcuts portal 腿承担(已实测绑定成功),
        //   X11 腿只是它失败时的回落(且仅对 XWayland 焦点窗口有效);
        //   而客户端定位(便签吸附/半隐藏、面板摆位、贴图)在本模式下**不可用**。
        qInfo() << "原生 Wayland 会话(显式指定):热键走 GlobalShortcuts portal;"
                   "客户端定位(便签吸附/半隐藏/贴图摆位)不可用 —— 去掉"
                   " QT_QPA_PLATFORM=wayland / --native-wayland 即回到默认的 XWayland";
    }
}

bool setX11WindowTopMost(QWidget* widget, bool on) {
    if (!widget || !sessionCaps().topMostAvailable) return false;
    // 与 Windows 路径同一守则:缓存未就绪不硬造(置顶是视觉修饰,漏一次好过
    // 构造链上递归建窗口 —— panel_window.cpp applyTopmost 的既有注释)。
    if (!widget->testAttribute(Qt::WA_WState_Created)) return false;
    Display* d = tryOpenXDisplay();
    if (!d) return false;
    Window w = static_cast<Window>(widget->winId());
    Atom wmState = XInternAtom(d, "_NET_WM_STATE", False);
    Atom above = XInternAtom(d, "_NET_WM_STATE_ABOVE", False);
    if (wmState == None || above == None) { XCloseDisplay(d); return false; }
    // EWMH 标准写法:向根窗口发 ClientMessage(源指示 1 = 应用普通请求;
    // KWin/Mutter/xfwm4 即时生效,无需 _NET_WM_ALLOWED_ACTIONS 预授权)。
    XEvent ev = {};
    ev.xclient.type = ClientMessage;
    ev.xclient.send_event = True;
    ev.xclient.display = d;
    ev.xclient.window = w;
    ev.xclient.message_type = wmState;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = on ? 1 /* _NET_WM_STATE_ADD */ : 0 /* _NET_WM_STATE_REMOVE */;
    ev.xclient.data.l[1] = static_cast<long>(above);
    ev.xclient.data.l[2] = 0;
    ev.xclient.data.l[3] = 1;  // _NET_WM_STATE_SOURCE_APPLICATION
    ev.xclient.data.l[4] = 0;
    Window root = DefaultRootWindow(d);
    XSendEvent(d, root, False,
               SubstructureRedirectMask | SubstructureNotifyMask, &ev);
    XFlush(d);
    XCloseDisplay(d);
    return true;
}

} // namespace nb
#endif  // Q_OS_WIN
