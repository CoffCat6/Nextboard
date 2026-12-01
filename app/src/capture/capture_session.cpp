#include "capture_session.hpp"

#include "note/note_registry.hpp"
#include "capture/overlay_geometry.hpp"
#include "editor/annotation_toolbar.hpp"
#include "host/core_bridge.hpp"
#include "host/image_save.hpp"
#include "panel/core_facade.hpp"
#include "panel/panel_window.hpp"   // startCaptureAfterHidingPanel
#include "host/memory_probe.hpp"
#include "host/alloc_tuning.hpp"
#include "host/app_paths.hpp"
#include "ui_theme.hpp"
#include "ui/ocr_result_panel.hpp"

#include <QApplication>
#include <QBuffer>
#include <QCursor>
#include <QFont>
#include <QGuiApplication>
#include <QIODevice>
#include <QKeyEvent>
#include <QList>
#include <QMouseEvent>
#include <QPainter>
#include <QWheelEvent>
#include <QToolTip>
#include <QUndoStack>
#include <QGraphicsItem>
#include <QGraphicsScene>
#include <QEvent>
#include <QLineEdit>
#include <QtConcurrent/QtConcurrentRun>
#include <QThreadPool>
#include <QFutureWatcher>
#include <QDateTime>
#include <QElapsedTimer>
#include <QDir>
#include <QMessageBox>
#include <QScreen>
#include <QTimer>
#include <QUuid>

#if defined(Q_OS_WIN)
#include <windows.h>
#else
#include <QFile>
#endif

namespace nb {

namespace {
// 当前会话的全部遮罩(多屏各一块);用 QPointer 防关闭后悬空。
// "会话进行中"直接以它为准(见 pruneOverlays),不再单独维护布尔标记——
// 遮罩若被外部销毁(Alt+F4 / WM 关闭),下一次触发会自动解除忙碌,不会卡死。
QList<QPointer<OverlayWidget>> g_overlays;

// 本次会话的入库后回调(截图翻译/取字接续 OCR 用);会话结束即清空。
CaptureDone g_onCaptured;

// 本次会话的来源应用 exe 名(docs/25):在**窗口仍存活时**(采纳/手框确认点)
// 立即解析,存 exe 文件名;全屏截图无单一来源应用 → 空串(卡片不显示来源)。
// 会话级 QString 而非 OverlayWidget 成员:浮条模式下「完成」点击时遮罩已销毁,
// 成员随窗口亡而失;static 让入库(异步链路)仍可读。
QString g_sourceOwnerExe;

/// HWND → 所属进程 exe 文件名(小写);失败返回空串。
/// 限权打开(ProcessQueryLimitedInformation)对大多数进程足够;系统进程会失败 → 空。
#if defined(Q_OS_WIN)
QString hwndToExeName(HWND hwnd) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) return {};
    const HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return {};
    WCHAR buf[MAX_PATH] = {};
    DWORD len = MAX_PATH;
    const BOOL ok = QueryFullProcessImageNameW(proc, 0, buf, &len);
    CloseHandle(proc);
    if (!ok || len == 0) return {};
    const QString full = QString::fromWCharArray(buf, static_cast<qsizetype>(len));
    return full.mid(full.lastIndexOf('\\') + 1).toLower();
}
#else
// Linux(M0b):Win32 HWND 不存在 —— 来源应用解析改走 X11 窗口 id(M2,
// _NET_WM_PID + /proc/<pid>/exe,docs/29 §5.2);Wayland 无枚举 → 来源为空
// (卡片隐藏"来自 x",降级契约)。当前签名保留 quintrick 形参占位。
QString hwndToExeName(quintptr /*nativeHandle*/) {
    return {};
}
#endif

/// 剔除已销毁的遮罩;返回是否仍有活跃遮罩(即会话进行中)。
bool pruneOverlays() {
    g_overlays.removeIf([](const QPointer<OverlayWidget>& p) { return p.isNull(); });
    return !g_overlays.isEmpty();
}

/// 会话空闲超时计时器(S6.1)。一次会话只有一组遮罩,共用同一个计时器:
/// 任一遮罩上报 activity 就重置;超时则自动取消会话。
QTimer* g_idleTimer = nullptr;

// ---- 滚动长截图(docs/19 v2)的会话状态 ----
//
// 一次截图会话**最多一个**长截图会话 id。v2 不再用全局单例 id 承担"会话归属":
// 归属在核心侧由 begin() 固化(显示器 + 设备像素矩形 + 上限),这里只持有 id。
//
// 旧实现的两个缺陷随重构消失:
// - 全局 QString + 每遮罩各连 handler → 二块屏同时进长截图态会共用会话,
//   帧宽不符只 warn 后静默丢帧。现在第二块屏进入采集会被**显式拒绝**并提示。
// - 旁边那个从未被使用的 g_stitchScreenOf(声明了"按遮罩隔离会话"却没做)。
QString g_stitchSession;
/// 会话级只允许一个采集者:记下当前正在采的遮罩,别的遮罩想采就会被拒。
QPointer<OverlayWidget> g_stitchOwner;

/// stitchFinish 的跨线程结果包(工作线程 → GUI 线程)。
/// QImage/QJsonObject 可隐式共享,跨线程传值安全(不再改动即可)。
struct StitchFinishOutcome {
    bool ok = false;
    QImage image;
    QJsonObject meta;
};

/// 生成新会话 id(每次进入采集都重新分配,不复用旧 id)。
QString newStitchSession() {
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

/// 丢弃长截图会话(核心侧缓冲一并释放)。幂等。
void abortStitchSession() {
    if (g_stitchSession.isEmpty()) {
        g_stitchOwner = nullptr;
        return;
    }
    CoreBridge::instance().stitchAbort(g_stitchSession);
    g_stitchSession.clear();
    g_stitchOwner = nullptr;
}

/// 在 `obj` 真正析构之后再执行 `fn`。
///
/// 不能用"下一轮事件循环"来等:deleteLater 与零定时器谁先跑并不确定,而窗口占的那份
/// 内存(软件渲染下的后备缓冲 ≈ 窗口尺寸×4)必须等对象真的析构才归还。`destroyed`
/// 是唯一可靠的时点。`fn` 再经一次 singleShot(0) 转出去,避免在半死对象的析构链上
/// 跑编码/写库这类重活。
/// ⚠️ 当前**无调用点**(2026-11-03 核对:全仓仅此定义)。留着是因为它恰好是
/// "等遮罩析构后再做重活"的标准写法,后续该场景可直接复用;若长期无人用应删除,
/// 不要让读者以为某条现存路径依赖它。
void runAfterDestroyed(QObject* obj, std::function<void()> fn) {
    QObject::connect(obj, &QObject::destroyed, obj,
                     [fn](QObject*) { QTimer::singleShot(0, qApp, fn); },
                     Qt::DirectConnection);
}

/// 收起本次会话的全部遮罩。
///
/// 先把列表清空再逐个 close():close() 触发 WA_DeleteOnClose → deleteLater(),
/// 因此关闭**当前发信的那块遮罩**也是安全的(延迟删除,不在信号发射栈上析构),
/// 且重入调用会看到空列表而直接返回。
///
/// `after` 非空时在**全部遮罩真正析构之后**执行。要它是因为:close() 返回时三块整屏
/// 底图与各窗口的后备缓冲仍在场(实测会话 +77.5MB),而"确认后入库"原先就挂在同一个
/// 信号栈上同步跑完(PNG 编码 + 入库 + 写剪贴板),于是入库全程都在为已经用不到的遮罩
/// 买内存(实测框选链路工作集峰值 274MB)。
void closeAllOverlays(std::function<void()> after = {}) {
    const QList<QPointer<OverlayWidget>> overlays = g_overlays;
    g_overlays.clear();
    g_onCaptured = {};
    // ⚠️ 不在这里清 g_sourceOwnerExe:after 回调(裁剪/入库)在**本函数返回后**
    // 才跑,采纳/松手路径刚在 mouseReleaseEvent 里赋的值会被这行清掉(实测
    // 截图条目永远没有来源)。会话重置由 startCaptureSession 入口承担。
    // 长截图会话核在核心侧持有整张结果图,会话结束必须显式丢弃 ——
    // 否则用户中途 Esc / 空闲超时后,那几百 MB 会一直挂在核心的表里。
    abortStitchSession();
    // 会话结束即停表:遮罩已释放,不再需要空闲保护
    if (g_idleTimer) g_idleTimer->stop();
    if (overlays.isEmpty()) {
        // 没有遮罩也要恢复便签(某些取消路径可能已经收掉了遮罩):这是幂等的 ——
        // 没隐藏过就什么都不做。
        NoteRegistry::instance().restoreAfterCapture();
        if (after) QTimer::singleShot(0, qApp, std::move(after));
        return;
    }

    // 内存读数必须等**最后一块遮罩真正销毁**之后再取:close() 只是 deleteLater,
    // 此刻整屏底图还没回收(实测会读成"没释放",与下一次 start 的读数自相矛盾)。
    // 又因为本函数可能正处在某块遮罩的信号栈上(regionConfirmed),不能强制跑
    // deleteLater —— 那会在其事件处理中途析构它。故用 destroyed 信号计数。
    auto* pending = new int(overlays.size());
    const auto countdown = [pending, after] {
        if (--*pending == 0) {
            delete pending;
            // 遮罩全部销毁 = 截图会话真正结束:此刻放回便签(docs/20 §7.4)。
            // 单一恢复点,不逐出口补 show() —— 那一定漏(unparkPinAfterEdit 的教训)。
            NoteRegistry::instance().restoreAfterCapture();
            logMemory("capture-end");
            // 整屏底图(3 屏约 58MB)刚随遮罩析构归还,但 glibc 的空闲页不会自己
            // 还给 OS(docs/30 §4.5,实测单次 trim 可还 13.3MB)。这是**唯一**
            // 确定的"刚释放完一大批"的时点,且不在任何热路径上。
            nb::trimHeap();
            // 到这一刻遮罩已全部析构、缓冲已归还;转一次事件循环只为离开析构栈。
            if (after) QTimer::singleShot(0, qApp, after);
        }
    };
    for (const QPointer<OverlayWidget>& overlay : overlays) {
        if (!overlay) {
            countdown();   // 已销毁的不会再发 destroyed,直接记账
            continue;
        }
        QObject::connect(overlay, &QObject::destroyed, overlay, countdown);
        overlay->close();
    }
}

QString quickPngBase64(const QImage& image) {
    QBuffer buffer;
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return QString::fromLatin1(buffer.data().toBase64());
}

/// 延时截图的倒计时提示:置顶无边框、**鼠标穿透**(不挡用户去点菜单),屏幕中央显示剩余秒数。
/// 只服务延时截图链路;倒计时结束自行关闭(调用方也会兜底关闭)。
class CountdownOverlay : public QWidget {
public:
    explicit CountdownOverlay(int seconds)
        : QWidget(nullptr, Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::Tool |
                              Qt::WindowTransparentForInput) {
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_ShowWithoutActivating);   // 不抢焦点:用户还要去展开菜单
        setAttribute(Qt::WA_DeleteOnClose);
        resize(140, 140);
        m_remaining = seconds;
        QScreen* screen = QGuiApplication::screenAt(QCursor::pos());
        if (!screen) screen = QGuiApplication::primaryScreen();
        if (screen) move(screen->availableGeometry().center() - rect().center());
        m_timer = new QTimer(this);
        m_timer->setInterval(1000);
        connect(m_timer, &QTimer::timeout, this, [this] {
            if (--m_remaining <= 0) {
                close();
                return;
            }
            update();
        });
        m_timer->start();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        // 后备缓冲/窗口尚未就绪时 begin() 会失败(engine == 0):此时任何 draw*
        // 都是空操作并刷出 "QPainter::begin: Paint device returned engine == 0"
        // + "Painter not active" 一屏错误。Qt 会自行重发 paint,丢掉这一帧即可。
        if (!painter.isActive()) return;
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(QPen(QColor(255, 255, 255, 70), 2));
        painter.setBrush(QColor(20, 22, 28, 205));
        painter.drawEllipse(rect().adjusted(4, 4, -4, -4));
        QFont font = this->font();
        font.setPixelSize(60);
        font.setBold(true);
        painter.setFont(font);
        painter.setPen(QColor(240, 244, 250));
        painter.drawText(rect(), Qt::AlignCenter, QString::number(m_remaining));
    }

private:
    int m_remaining = 0;
    QTimer* m_timer = nullptr;
};

} // namespace

/// 入库 + 写回系统剪贴板,返回条目 id(未入库或失败返回空串)。
///
/// 顺序遵循第一代 docs/phase5.md §3.6:**先入库、后写剪贴板**——剪贴板监听线程
/// 读到同一张图时按 hash 命中去重,只 touch 不新建,不会产生重复条目。
QString ingestImageAndCopy(const QImage& image, bool* outOversize, QString* outNotice,
                           const QString& sourceOwner) {
    if (outOversize) *outOversize = false;
    if (outNotice) outNotice->clear();
    CoreBridge& core = CoreBridge::instance();
    const bool direct = core.hasRgbaIngest();
    // RGBA 直入(docs/06 §5.4 最后一项):宿主不再 PNG 编码 + base64(1.33× QString)
    // + JSON,核心也不再 base64/PNG 解码 —— 一张 1500×950 截图的瞬时峰值
    // 从实测 299.8MB 降到"一次整帧拷贝"。旧核心(无该导出)走原 PNG 通道回退。
    QString pngBase64;
    QJsonObject resp;
    if (direct) {
        resp = core.ingestCaptureRgba2(image, QStringLiteral("capture"), sourceOwner);
    } else {
        pngBase64 = quickPngBase64(image);
        resp = core.call("ingest_capture_png", {
            {"png_base64", pngBase64},
            {"source", "capture"},
            {"source_owner", sourceOwner},
        });
        if (!resp.value("ok").toBool()) {
            const QString err = resp.value("error").toObject().value("message").toString();
            qWarning() << "截图入库失败:" << err;
            if (outNotice) *outNotice = QStringLiteral("入库失败:%1").arg(err);
            return {};
        }
        resp = resp.value("data").toObject();
    }
    // 原生通道以返回码表达失败(出参为空对象,原因见 nbcore.log);JSON 通道的
    // 失败已在上面按 ok 判过。空响应**必须**在这里拦住:否则会落到下面
    // "id 为空 = 超大小上限"的分支,把一次真实失败说成"超过上限"并写剪贴板。
    if (direct && resp.isEmpty()) {
        qWarning() << "截图入库失败(RGBA 直入):核心返回空";
        if (outNotice) *outNotice = QStringLiteral("入库失败:核心未返回结果");
        return {};
    }
    // entry = null / 缺 id = 超过图片大小上限被忽略
    const QString id = resp.value("entry").toObject().value("id").toString();
    if (id.isEmpty()) {
        // 未入库,但**仍要写剪贴板**:否则用户按了截图热键却"毫无反应"
        // (第一代同语义:超限时"未入库,仅写剪贴板")。
        //
        // ⚠️ 但**必须把"没入库"告诉调用方**:截图(尤其长截图)撞上限时,
        //    用户会以为存下来了,过后在列表里找不到 —— 静默丢数据比报错更糟。
        if (outOversize) *outOversize = true;
        const QJsonObject settings = core.call("get_settings");
        const int limitMb = settings.value("ok").toBool()
            ? settings.value("data").toObject().value("maxImageMb").toInt()
            : 0;
        const double actualMb = image.sizeInBytes() / (1024.0 * 1024.0);
        const QString notice = limitMb > 0
            ? QStringLiteral("图片超过 %1MB 上限,未存入历史(已复制到剪贴板)").arg(limitMb)
            : QStringLiteral("图片超过大小上限,未存入历史(已复制到剪贴板)");
        qInfo().nospace() << "截图超过大小上限(" << limitMb << "MB),未入库;仅写剪贴板。"
                          << " 本次约 " << QString::number(actualMb, 'f', 1) << "MB(RGBA)";
        if (outNotice) *outNotice = notice;
        // 未入库但仍要写剪贴板:直入通道直接用**手上这块像素**(不再 PNG 编码 +
        // base64 往返);旧核心回退 copy_image_png。
        if (direct) {
            if (!core.copyRgbaToClipboard(image))
                qWarning() << "超限截图写剪贴板失败(RGBA 直入)";
        } else {
            const QJsonObject copied = core.call("copy_image_png", {{"png_base64", pngBase64}});
            if (!copied.value("ok").toBool())
                qWarning() << "超限截图写剪贴板失败:"
                           << copied.value("error").toObject().value("message").toString();
        }
        return {};
    }
    // 已入库 → 写剪贴板。直入通道**不读回 blob PNG**:同一块像素直接写 DIB,
    // 省掉"读文件 + PNG 解码 + to_rgba8"(4K 图又是一份整帧)。
    if (direct) {
        if (!core.copyRgbaToClipboard(image))
            qWarning() << "截图写剪贴板失败(RGBA 直入);已入库,id =" << id;
        else
            qInfo() << "截图已入库并写入剪贴板(RGBA 直入):"
                    << image.width() << "x" << image.height();
        return id;
    }
    const QJsonObject copied = core.call("copy_entry", {{"id", id}});
    if (!copied.value("ok").toBool()) {
        // 已入库但写剪贴板失败:仍把 id 交给后续链路(翻译/取字仍可进行)
        qWarning() << "截图写剪贴板失败:"
                   << copied.value("error").toObject().value("message").toString();
        return id;
    }
    qInfo() << "截图已入库并写入剪贴板:" << image.width() << "x" << image.height();
    return id;
}

namespace {

/// 入库 + 写剪贴板,成功后接续回调(截图翻译/取字)。
/// 编辑器是异步窗口,回调必须由调用方显式带过来,不能读会话级的 g_onCaptured。
void finishCapture(const QImage& image, const CaptureDone& done) {
    bool oversize = false;
    QString notice;
    // 来源应用(docs/25):采纳/手框确认点已解析好 exe(窗口存活时),此处直接用
    const QString id = ingestImageAndCopy(image, &oversize, &notice, g_sourceOwnerExe);
    if (!id.isEmpty() && done) done(id);
    // 超限必须让用户看见(尤其长截图 —— 尺寸大,撞上限是常态而非意外)。
    // 走 CoreFacade 的 toast:截图会话没有自己的 UI 层,而面板已有统一的提示通道。
    if (oversize && !notice.isEmpty()) {
        CoreFacade::instance().showToast(notice);
    }
}

/// 框选之后去哪儿:2026-11-01 起只有**一种出口** —— 浮出工具栏。
/// 原 regionAutoConfirm 开关("松手即入库"直通)已随设置项删除:直通模式下
/// 浮条不可达,工具栏的取字/翻译/长截图就全够不到;三个功能的独立热键也一并
/// 移除,工具栏按钮成为唯一入口(用户拍板的冗余功能收口)。
///
/// 「进编辑器」出口**已下线**(§18.5):编辑器只保留唯一入口 = 右键编辑
/// (主面板条目右键 / 贴图右键)。框选链路的编辑能力由**浮条工具栏**承担。
///
/// regionRightClickCancel(默认 true):框选时右键取消本次截图。
} // namespace

void startCaptureSession(CaptureIntent intent, CaptureDone onCaptured) {
    // 分段计时(docs/30 §4.3):只在本进程第一次截图时打印,不给常态路径加负担。
    // 用途:区分"热键到采集开始"与"采集本身"哪一段慢 —— 前者是固定等待/事件循环,
    // 后者是后端选路。NB_CAPTURE_TRACE=1 时每会话都打。
    static const bool traceAlways = qEnvironmentVariableIsSet("NB_CAPTURE_TRACE");
    QElapsedTimer traceTimer;
    const bool tracing = traceAlways;
    if (tracing) traceTimer.start();

    // 会话进行中 = 屏幕上还有遮罩(第一代 CAPTURE_BUSY 语义)
    if (pruneOverlays()) {
        qInfo() << "截图进行中,忽略本次触发";
        return;
    }
    g_onCaptured = onCaptured;
    // 来源应用(docs/25):每会话重置 —— 全屏截图不设置(无单一来源应用),
    // 智能框选采纳/手动框选松手时按各自语义填。
    g_sourceOwnerExe.clear();
    // 桌面便签是置顶窗口,截图时不该被拍进画面(docs/20 §7.4)。隐藏是**产品约定**
    // 而非"当前后端恰好没暴露"的补偿:xcap 现在的 GDI BitBlt 不带 CAPTUREBLT,
    // 大概率本来就拍不到分层窗口,但换 DXGI/WGC 后端就会。代价只是两次调用。
    //
    // ⚠️ 位置必须在 pruneOverlays 的忙碌早退**之后**:放在前面的话,"截图进行中被
    //    忽略"的那次触发会顺手隐藏便签,却没人负责恢复。
    NoteRegistry::instance().hideAllForCapture();
    logMemory("capture-start");

    const QList<QScreen*> screens = QGuiApplication::screens();
    if (screens.isEmpty()) return;

    // ---- 判定"这次该在哪块屏上框" ----
    //
    // 判据本体在 smart::decideCaptureScreen(那里有完整的取舍理由与坐标口径注释),
    // 抽出去是为了让验收能**直接断言判据**,而不是只能看它落出来的遮罩 ——
    // 后者在 captureAllScreens=true(默认)时恒有遮罩,验不出判错。
    //
    // 这里只负责把结果当作"光标屏"继续往下用:变量的历史名字保留了(cursorScreen),
    // 它现在的语义是"**主屏**"(这套代码里所有"光标屏"的判定都改用它:
    // eager 同步抓、captureAllScreens=false 时建哪块遮罩)。
    QString screenSource;
    QRect foregroundRect;
    int cursorScreen = smart::decideCaptureScreen(&screenSource, &foregroundRect);
    {
        // 判据全过程留痕:用户报"遮罩跑到别的屏"时,必须能一眼看出是哪一级判的。
        // ⚠️ 前台矩形由 decideCaptureScreen 一并交出,**不要**在这里再查一次 ——
        //    两次查询之间窗口可能失焦,日志会自相矛盾(实测过:同一行日志里
        //    "采用屏=foreground" 与 "前台窗口=(无)" 同时出现)。
        const QPoint cur = QCursor::pos();
        qInfo().nospace() << "截图落屏判定: 光标=(" << cur.x() << "," << cur.y() << ")"
                          << "; 前台窗口=" << (foregroundRect.isEmpty()
                                                   ? QStringLiteral("(无)")
                                                   : QStringLiteral("%1x%2@%3,%4")
                                                         .arg(foregroundRect.width())
                                                         .arg(foregroundRect.height())
                                                         .arg(foregroundRect.x())
                                                         .arg(foregroundRect.y()))
                          << "; 采用屏=" << cursorScreen << " 来源=" << screenSource
                          << " (" << (cursorScreen >= 0 && cursorScreen < screens.size()
                                          ? screens[cursorScreen]->name()
                                          : QStringLiteral("?"))
                          << ")";
    }

    CoreBridge& core = CoreBridge::instance();
    // ⚠️ 多屏配对必须由**核心按屏描述**完成,不能用索引 —— 这是
    //    "多屏位置/分辨率混乱"的根因:QGuiApplication::screens() 的顺序与
    //    核心侧(xcap EnumDisplayMonitors)的**顺序不同**(实测:Qt 把主屏排在
    //    最前,xcap 把它排在最后),按索引取图会把 A 屏的底图画到 B 屏遮罩上
    //    —— 表现为位置错位、分辨率也对不上。
    //    也不能用 QScreen::name():它返回的是 EDID 友好名("S24 PRO"),
    //    与核心的 `\\.\DISPLAYn` **不同源**(实测三屏全配不上)。
    //    可靠的键是**物理桌面原点**(两端一致)+ 物理尺寸兜底,逻辑在
    //    core 的 match_monitor(有单测覆盖实测机器布局)。
    //    回退策略:核心未导出配对接口(旧 DLL)时才退回按索引。
    const bool matched = core.hasMonitorMatching();
    auto frozenFor = [&core, matched](QScreen* screen, int index) -> QImage {
        if (matched) {
            const QImage img = core.captureMonitorMatched(screen);
            if (!img.isNull()) return img;
            qWarning() << "屏" << screen->name() << "(索引" << index
                       << ")配对捕获失败,回退按索引取图";
        }
        return core.captureMonitor(static_cast<unsigned>(index));
    };

    // 长截图意图:必须**有选区**才有采集窗口,故走遮罩框选(不能像全屏那样直通)。
    // 遮罩上"松手即进长截图就绪态",由 autoStartStitching 承担(见 mouseReleaseEvent)。
    const bool scrollingIntent = (intent == CaptureIntent::Scrolling);

    if (intent == CaptureIntent::Fullscreen) {
        // 直通:捕获 → 入库(source=capture)→ 写剪贴板,同步完成
        // (同样按名配对:光标屏的索引在两端含义不同)
        const QImage shot = frozenFor(screens[cursorScreen], cursorScreen);
        if (shot.isNull()) {
            qWarning() << "全屏捕获失败";
        } else {
            const CaptureDone done = g_onCaptured;
            g_onCaptured = {};
            finishCapture(shot, done);
            // 全屏直通**不经过** closeAllOverlays(:101),便签的恢复必须在这里补 ——
            // 漏了的表现是"按一次全屏截图热键,便签全部消失且再也回不来"。
            NoteRegistry::instance().restoreAfterCapture();
            logMemory("capture-end");   // 全屏直通没有遮罩,closeAllOverlays 不会走
            nb::trimHeap();             // 同上:直通路径的整屏底图已随局部 QImage 释放
        }
        return;
    }

    // 框选:每屏一块遮罩,各自拿本屏冻结底图。
    // 确认方式与右键取消都由设置决定,会话内只读一次。
    // ⚠️ regionAutoConfirm 已删(2026-11-01):框选恒为浮条模式,不再读该设置。
    const QJsonObject settings = CoreBridge::instance().call("get_settings");
    const QJsonObject data =
        settings.value("ok").toBool() ? settings.value("data").toObject() : QJsonObject{};
    const bool rightClickCancel = data.value("regionRightClickCancel").toBool(true);
    // 空闲超时(S6.1):遮罩持有整屏冻结底图(4K 约 33MB),用户触发后离开会无限期占着。
    // 0 = 不自动取消;会话内任何鼠标/键盘动作都会重置计时。
    // 兜底值必须与 core 默认值一致(settings.rs 的 overlay_idle_secs = 60):
    // 这里原先写 600,一旦 get_settings 失败(核心未就绪/新旧 dll 错配)就会让遮罩
    // 白占整屏冻结底图十分钟 —— 实测遮罩会话常驻 +77.5MB。
    // 浮条底板不透明度(docs/17 §17.5):三档,兜底 217 必须与 core 默认
    // (settings.rs 的 capture_bar_alpha = 217)一致 —— 读不到设置时退化成
    // "半透",而不是硬编码的不透明。
    const int barAlpha = data.value("captureBarAlpha").toInt(OverlayWidget::kBarAlphaHalf);
    // 标注偏好(颜色/粗细/字号):跨会话记忆。用户反馈"每次都退回红笔 4px,
    // 而底板不透明度却记得住" —— 口吻不一致,这里补齐。
    // ⚠️ data 在这段之后还可能被别的分支用,这里只读不消费。
    const int idleSecs = qBound(0, data.value("overlayIdleSecs").toInt(60), 3600);
    // 多屏遮罩范围(settings captureAllScreens):默认每屏都建(历史行为);关闭后
    // 只对**光标所在屏**建遮罩 —— 省 N-1 次全屏抓取与 N-1 份整屏冻结底图的会话期
    // 常驻(三屏 4K 约 100MB)。与全屏意图只抓光标屏是同一取向(docs/06)。
    const bool allScreens = data.value("captureAllScreens").toBool(true);
    // 智能框选(docs/23,默认开):枚举"光标下是什么窗口/元素"作为预选,单击采纳。
    // 读不到设置(核心未就绪/旧 DLL)时按 **true** 兜底 —— 与 core 默认值一致;
    // 枚举失败时 probeWindows 返回空表,遮罩自动退化成纯手动框选,不会不可用。
    const bool smartCapture = data.value("smartCapture").toBool(true);
    if (idleSecs > 0 && !g_idleTimer) {
        g_idleTimer = new QTimer(qApp);
        g_idleTimer->setSingleShot(true);
        QObject::connect(g_idleTimer, &QTimer::timeout, [] {
            qInfo() << "截图会话空闲超时,自动取消并释放遮罩";
            closeAllOverlays();
        });
    }
    // ---- 智能框选:枚举候选(必须在**任何遮罩 show 之前**)----
    //
    // 时机是硬约束:遮罩是全屏置顶窗口,一旦 show 出来,EnumWindows 的第一条
    // 就是它自己 —— 用户看到的是"永远框住整屏"。
    // 位置也恰好合适:上面已经 hideAllForCapture(),便签不在枚举结果里。
    //
    // 枚举失败/返回空表的语义是**退化**,不是错误:遮罩拿不到候选就只剩手动框选,
    // 与老版本行为一致。
    QVector<smart::Candidate> candidates;
    if (smartCapture) {
        QElapsedTimer timer;
        timer.start();
        candidates = smart::probeWindows();
        qInfo().nospace() << "智能框选:候选窗口 " << candidates.size()
                          << " 个,耗时 " << timer.elapsed() << "ms";
        for (const smart::Candidate& c : candidates) {
            qInfo().nospace() << "  候选 [" << c.level << "] hwnd=" << Qt::hex << c.id << Qt::dec
                              << " win=" << Qt::hex << c.windowId << Qt::dec
                              << " " << c.physical << " "
                              << (c.title.isEmpty() ? QStringLiteral("(无标题)") : c.title);
        }
    } else {
        qInfo() << "智能框选:已在设置中关闭,本次为纯手动框选";
    }

    // ---- 判据屏同步抓,其余屏**后台异步补图** ----
    //
    // 背景:每屏一张冻结底图是物理像素,三屏实测 58MB;1.5 倍屏上同一块逻辑
    // 区域的像素数是 100% 屏的 2.25 倍。为了省这份内存,v1 曾把非判据屏做成
    // "**指针进入才抓**" —— 结果是用户看到副屏一片黑,要移动鼠标才出画面。
    // 那条路是错的:遮罩一旦显示,用户就认为它已经可用;黑屏不是"还没准备好",
    // 而是"看起来坏了"。
    //
    // 现在:判据屏**同步**抓(遮罩立刻可用),其余屏**立即建遮罩但异步补图**:
    // 遮罩显示一块中性的深色底(**不是** 90α 黑罩,视觉上是"该屏正在就绪"),
    // 后台线程抓完即换上真实底图。用户几乎不会看到中间态(KWin 11~50ms),
    // 但**即使看到也不会误以为坏了**。
    //
    // ⚠️ 内存**没有**因此变少:补图完成后每块屏都持有一张整屏底图,与 v1 那个
    //    "懒加载最终状态"相同。省内存的路径只有用户显式设置
    //    captureAllScreens=false(只截当前屏)。docs/30 §6 曾把这写成"内存减半",
    //    是错的,已在文档里更正 —— 别在这里再写一遍。
    for (int i = 0; i < screens.size(); ++i) {
        QScreen* screen = screens[i];
        // 用**会话开头**定下的主屏(上面已算好的 cursorScreen;变量名是历史遗留,
        // 语义现在是"判据选出的屏"),不在这里重新调 QCursor::pos():
        //   ① 用户设置 captureAllScreens=false 的语义是"只截我按下热键时所在的屏";
        //   ② 循环里反复取位置,若鼠标恰好在这几毫秒内移动,会出现"主屏建了、
        //      副屏也建了"或"一块都没建"的边界抖动;
        //   ③ 更重要的是 cursorScreen 与 eager 判定必须同源,否则两块逻辑
        //      可能指向不同的屏 —— 表现为"关闭多屏后只能在主屏截图"。
        if (!allScreens && i != cursorScreen) {
            continue;   // 用户显式关闭多屏:只给主屏建遮罩(不建、不抓)
        }
        // 主屏同步抓(遮罩立刻可用);其余屏先占位,后台补图。
        const bool eager = (i == cursorScreen) || !allScreens;
        QImage frozen;
        if (eager) {
            frozen = frozenFor(screen, i);
            if (tracing) {
                qInfo().nospace() << "CAPTURE-TRACE 屏 " << screen->name() << " 同步采集 t="
                                  << traceTimer.elapsed() << "ms "
                                  << (frozen.isNull() ? QStringLiteral("(失败)")
                                                      : QStringLiteral("%1x%2").arg(frozen.width()).arg(frozen.height()));
            }
            if (frozen.isNull()) {
                qWarning() << "屏" << screen->name() << "(索引" << i
                           << ")捕获失败,跳过该屏遮罩";
                continue;
            }
        } else if (tracing) {
            qInfo().nospace() << "CAPTURE-TRACE 屏 " << screen->name()
                              << " 异步补图,t=" << traceTimer.elapsed() << "ms";
        }
        // 浮条模式(唯一模式):选区保留,松手浮出工具栏;长截图意图则直接进就绪态。
        auto* overlay = new OverlayWidget(frozen, i, screen, rightClickCancel,
                                          scrollingIntent, candidates);

        // 非光标屏:遮罩建好、立刻显示(中性深底),然后**后台**把本屏底图补上。
        //
        // ⚠️ 不在 paintEvent 里画黑罩**:v1 的无底遮罩是"30,30,34 + 90α 黑",
        //    看起来就是"坏了"。现在无底时只画中性深底(见 paintEvent),
        //    视觉上是"待就绪"而不是"没内容"。
        //
        // ⚠️ 必须用工作线程:三屏时串行抓要 100ms+,而遮罩已经显示出来了,
        //    用户随时可能开始框选 —— 主线程卡住会表现为"界面僵住"。
        //    QImage 隐式共享,跨线程传值安全(拿到后只读)。
        // ⚠️ QScreen 是 QObject:它的读取**只能在 GUI 线程**做。这里先把要用的
        //    三件套取成纯值,再交给工作线程与兜底槽 —— 原来的 lambda 捕获
        //    QScreen* 并在池线程里调 screen->name()/geometry(),那是在另一个
        //    线程上读主线程对象。
        const QRect geo = screen->geometry();
        const QString screenName = screen->name();
        const qreal dprValue = screen->devicePixelRatio();
        if (!eager) {
            QPointer<OverlayWidget> guard(overlay);
            QThreadPool::globalInstance()->start([geo, screenName, dprValue, guard, tracing,
                                                  traceTimer] {
                QElapsedTimer t;
                t.start();
                // ⚠️ CoreBridge::captureMonitorMatched 内部有 FFI 互斥锁,
                //    并发抓多屏时会串行 —— 这是刻意的(见 core_bridge 的 m_ffiMutex),
                //    比让多个线程同时进核心安全得多。
                const QImage img =
                    CoreBridge::instance().captureMonitorMatched(geo, screenName, dprValue);
                if (img.isNull()) {
                    // 不自暴自弃:本屏还留着"正在准备该屏幕…"的中间态,用户按下去
                    // 会走 frozenRequested 兜底重抓(见下面的 connect)。
                    qWarning().nospace() << "异步补图:屏 " << screenName
                                         << " 抓取失败,该屏暂不可确认(按下鼠标可重试)";
                    return;
                }
                const qint64 ms = t.elapsed();
                // 回 GUI 线程改遮罩(控件非线程安全)
                QMetaObject::invokeMethod(qApp, [guard, img, tracing, traceTimer, ms,
                                                 screenName] {
                    if (!guard) return;
                    guard->setFrozenImage(img);
                    if (tracing) {
                        qInfo().nospace() << "CAPTURE-TRACE 屏 " << screenName << " "
                                          << img.width() << "x" << img.height()
                                          << " 异步补图完成 " << ms << "ms"
                                          << " (会话已 " << traceTimer.elapsed() << "ms)";
                    }
                }, Qt::QueuedConnection);
            });
        }

        // ---- 兜底重抓:底图为空时的**唯一恢复路径** ----
        //
        // 背景:遮罩一旦显示,用户就认为它可用了。若底图缺失而没人接手,
        // 该屏会一直停在"正在准备该屏幕…",且 selectionUsable() 恒为 false ——
        // 框了也确认不了,只能整个会话取消重来。这条 connect 就是那个接手者:
        // 用户在该屏按下鼠标时,mousePressEvent 调 ensureFrozenImage() →
        // emit 本信号 → 这里**同步**补抓一次(契约见 capture_session.hpp:147)。
        //
        // 为什么是同步而不是再丢回线程池:此刻用户的手已经按在屏上了,他要的是
        // 立刻能框。KWin 采集 11~50ms,同步一次体感上就是"按下有点顿",比"框完
        // 发现确认不了"好得多。而且失败过一次说明重试大概率还是失败,再异步
        // 一次只会让用户再等一个未知时长。
        //
        // ⚠️ **所有遮罩都连**,不区分 eager/非 eager:同步抓的屏正常情况下构造时
        //    就有图(抓不到就连遮罩都不建),看似不需要恢复 —— 但只要底图因为
        //    任何原因变空(抓取被环境打断、未来某处清图、验收注入),没有这条槽
        //    就是**永久卡死**。恢复路径不该有"理论上走不到"的分支。
        //    (2026-12-01:验收流因落屏判据恰好选中干扰屏而走到过这条分支。)
        QObject::connect(overlay, &OverlayWidget::frozenRequested, overlay,
                         [overlay, geo, screenName, dprValue] {
            if (overlay->hasFrozenImage()) return;
            QElapsedTimer t;
            t.start();
            const QImage img =
                CoreBridge::instance().captureMonitorMatched(geo, screenName, dprValue);
            if (img.isNull()) {
                qWarning().nospace() << "按需重抓:屏 " << screenName
                                     << " 仍然失败,本屏保持不可确认";
                return;
            }
            overlay->setFrozenImage(img);
            qInfo().nospace() << "按需重抓:屏 " << screenName << " 补图成功 "
                              << img.width() << "x" << img.height()
                              << " (" << t.elapsed() << "ms)";
        });
        overlay->setBarAlpha(barAlpha);   // 会话内三档可调,初始取设置
        overlay->applyAnnotationPrefs(data);   // 标注偏好(颜色/粗细/字号)跨会话记忆
        overlay->setAttribute(Qt::WA_DeleteOnClose);
        g_overlays.append(overlay);

        // 任一屏上的动作都重置空闲计时(start() 无参 = 沿用当前 interval)
        if (idleSecs > 0) {
            QObject::connect(overlay, &OverlayWidget::activity, overlay, [] {
                if (g_idleTimer && g_idleTimer->isActive()) g_idleTimer->start();
            });
        }

        // 冻结底图已在宿主侧(QImage 隐式共享,lambda 捕获代价为 0);
        // 裁剪仍走核心 RGBA 通道 nb_capture_crop,保持"有逻辑的归 Rust"。
        // ⚠️ **不捕获构造期的 frozen**(docs/30 §4.2):异步补图的屏在 connect 时
        //    底图还是空的,按值捕获会一路带着空图去裁剪 —— 表现为"在副屏框选后
        //    入库空白"。改为信号到达时向遮罩取当前底图(能走到这里就说明底图已补上,
        //    selectionUsable 也保证了没底图时确认按钮无效)。
        QObject::connect(overlay, &OverlayWidget::regionConfirmed, overlay,
                [overlay](const QRect& physicalRect) {
            const QImage frozen = overlay->frozenImage();
            const CaptureDone done = g_onCaptured;   // closeAllOverlays 会清空,先取出
            // 任一屏确认即收起全部遮罩,并**等它们真正析构后**再裁剪/入库
            // (原因见 closeAllOverlays 的注释:否则整屏底图 + 后备缓冲会陪跑整条链)。
            closeAllOverlays([frozen, physicalRect, done] {
                const QImage cropped =
                    CoreBridge::instance().captureCrop(frozen, physicalRect);
                if (cropped.isNull()) {
                    qWarning() << "选区裁剪失败(空选区或越界)";
                    return;
                }
                // ⚠️ 框选确认后**一律直通**(入库 + 写剪贴板):「进编辑器」这条出口
                //    已下线(§18.5)—— 编辑器只保留唯一入口 = 右键编辑
                //    (主面板条目右键 / 贴图右键);框选链路要标注就走浮条工具栏的
                //    「标注」,要事后精修走右键「编辑」。
                finishCapture(cropped, done);
            });
        });
        QObject::connect(overlay, &OverlayWidget::cancelled, overlay, [] {
            closeAllOverlays();
            qInfo() << "截图已取消";
        });

                // 带标注的确认(浮条标注态):合成图直接入库+剪贴板,跳过裁剪。
                // closeAllOverlays 会清空 g_onCaptured,须先取出(与 regionConfirmed 同套路)。
                // ⚠️ composed 必须**按值**捕获:closeAllOverlays 的回调是延迟执行的
                //    (等遮罩真正析构后才跑),按引用捕获拿到的是已出栈的信号实参。
                QObject::connect(overlay, &OverlayWidget::annotatedConfirmed, overlay,
                        [](const QImage& composed) {
                    const CaptureDone done = g_onCaptured;
                    g_onCaptured = {};
                    closeAllOverlays([composed, done] {
                        finishCapture(composed, done);
                    });
                });

        // ---- 滚动长截图(docs/19 v2)的会话级接线 ----
        //
        // v2 的形态(docs/19 v2 §3.1):采集期**整块隐藏遮罩**,页面完全可见可交互;
        // UI 由 StitchHud(选区描边 + 「结束/取消」面板)承担。
        //
        // 为什么不沿用 v1 的"挖洞":窗口区域吃设备像素、选区是逻辑像素,150% 屏上
        // 洞会按 1:1 挖小 → 选区被遮罩盖住一部分 → 每帧都是静止画面 → 核心判
        // duplicate → 长图只有一屏高;而"挖洞"与"在选区上画 UI"本身互斥
        // (洞里画不出、也点不到),整屏选区时更会退化成空区域。
        {
            QScreen* stitchScreen = screen;
            OverlayWidget* stitchOverlay = overlay;
            QObject::connect(overlay, &OverlayWidget::stitchFrameRequested, overlay,
                    [stitchScreen, stitchOverlay] {
                if (g_stitchSession.isEmpty()) {
                    qWarning() << "长截图:采帧请求到来但会话 id 为空(状态错乱?)";
                    return;
                }
                const QRect region = stitchOverlay->stitchRegionDevice();
                if (region.isEmpty()) {
                    qWarning() << "长截图:选区为空,跳过本帧";
                    return;
                }
                // ---- GUI 线程只做"读纯值":QScreen/QWidget 都不是线程安全的,
                //      工作线程只能拿这里预先取好的几何/名字/DPR/会话 id ----
                // ⚠️ DPR 用 overlay->dpr()(从底图实拍尺寸推导),不信 QScreen 的
                //    devicePixelRatio():Qt xcb 在 XWayland 混合 DPI 下与实际底图
                //    脱节(实测 2.0 vs 1.5),直接喂给核心的配对 hint 会配对失败
                //    (2026-11-14 实测,长截图一帧都采不到)。
                const QRect screenGeo = stitchScreen ? stitchScreen->geometry() : QRect();
                const QString screenName = stitchScreen ? stitchScreen->name() : QString();
                const qreal screenDpr = stitchOverlay ? stitchOverlay->dpr()
                    : (stitchScreen ? stitchScreen->devicePixelRatio() : 1.0);
                const QString session = g_stitchSession;
                const QPointer<OverlayWidget> overlayGuard(stitchOverlay);
                const bool hasRegionCapture = CoreBridge::instance().hasRegionCapture();

                // ---- 工作线程:抓屏 + 变化度比对 + 拼接 FFI + 日志 ----
                // 采帧重活此前整条跑在 UI 线程(150ms 一拍,每拍 10~30ms 同步工作),
                // UI 一卡采帧就停摆 → no-overlap 缺行。挪到池线程后:
                //   * 节拍闸语义不变 —— m_stitchSampling 在上一帧**回投之后**才放开,
                //     处理慢时定时器跳过本拍,不堆请求;
                //   * markSampleReturned 由 worker 内的 SampleReturn 守卫经队列投递
                //     回 GUI 线程(守卫必须在 worker 里析构 —— 放外层就成了"任务
                //     刚投出就放闸")。
                QtConcurrent::run([overlayGuard, session, region, screenGeo, screenName,
                                   screenDpr, hasRegionCapture] {
                    // 任何出口(含提前 return)都要还闸;QPointer 判空防会话已结束。
                    struct SampleReturn {
                        QPointer<OverlayWidget> w;
                        ~SampleReturn() {
                            // 成员不能被 lambda 直接捕获,经局部变量按值带入。
                            OverlayWidget* target = w.data();
                            if (!target) return;
                            QMetaObject::invokeMethod(target,
                                    [target] { target->markSampleReturned(); },
                                    Qt::QueuedConnection);
                        }
                    } sampleReturn{overlayGuard};

                    CoreBridge& core = CoreBridge::instance();

                    // ---- 采集:直抓选区(不再整屏 + 裁剪) ----
                    QImage frame;
                    if (hasRegionCapture) {
                        frame = core.captureMonitorRegion(screenGeo, screenName, screenDpr,
                                                          region);
                        if (frame.isNull()) {
                            // 配对失败/越界:硬失败要**说出来**,不能静默跳过 ——
                            // 静默跳过的表现是"长图不长了",用户无从判断原因。
                            qWarning().nospace() << "长截图:直抓选区失败 屏=" << screenName
                                                 << " region=" << region
                                                 << "(配对失败或越界,详见 nbcore.log)";
                            return;
                        }
                    } else {
                        // 旧核心没有直抓导出:回退"整屏 + 裁剪"。配对失败**不再回退按索引**
                        // (索引在 Qt 与 xcap 两端口径不同,回退等于把 A 屏内容拼进 B 屏)。
                        const QImage full =
                            core.captureMonitorMatched(screenGeo, screenName, screenDpr);
                        if (full.isNull()) {
                            qWarning() << "长截图:整屏捕获失败(配对不上该屏),本帧跳过";
                            return;
                        }
                        frame = core.captureCrop(full, region);
                        if (frame.isNull()) {
                            qWarning() << "长截图:本帧裁剪失败" << region;
                            return;
                        }
                    }

                    // ---- 采集时序(始终记录)----
                    //
                    // 为什么必须记时序:真机日志里只有两种结果 ——
                    //   ① run=955 k=0   (整帧逐行全等 = 两次采样之间画面没变)
                    //   ② run=0 no-overlap(下一帧首行在上一帧里完全找不到 = 跨度超过整屏)
                    // 中间没有任何"部分重叠"的位移。这只有两种成因:
                    //   A 采样停摆 —— 两次采样间隔远大于 150ms,滚动在这一大段里走完了一屏;
                    //   B 逐屏跳滚 —— 间隔正常,但应用一次滚动就跨了整屏。
                    // 两者的处置完全不同(A 要修采集节拍,B 只能改提示语/选区高度),
                    // 而它们靠**帧间隔**就能区分,故这一行必须无条件打印。
                    static qint64 lastFrameNs = 0;
                    static int frameSeq = 0;
                    const qint64 nowNs = QDateTime::currentMSecsSinceEpoch() * 1000 * 1000;
                    const qint64 dtMs = lastFrameNs == 0 ? -1 : (nowNs - lastFrameNs) / 1000000;
                    lastFrameNs = nowNs;

                    // 轻量变化度:与上一帧相比有多少像素不同(抽样,~1/64 像素)。
                    // 用于区分"画面真的没变"与"变了但指纹判不出来"。
                    // (单帧在飞:节拍闸保证同一时刻只有一个 worker,静态量无并发。)
                    static QImage lastThumb;
                    int changedPctX100 = -1;
                    if (!lastThumb.isNull() && lastThumb.size() == frame.size()) {
                        qint64 changed = 0, total = 0;
                        for (int y = 0; y < frame.height(); y += 8) {
                            const uchar* a = frame.constScanLine(y);
                            const uchar* b = lastThumb.constScanLine(y);
                            for (int x = 0; x < frame.width(); x += 8) {
                                ++total;
                                if (a[x * 4] != b[x * 4] || a[x * 4 + 1] != b[x * 4 + 1]) ++changed;
                            }
                        }
                        changedPctX100 = total > 0 ? static_cast<int>(changed * 10000 / total) : 0;
                    }
                    lastThumb = frame;

                    qInfo().nospace() << "长截图[时序] #" << frameSeq++ << " dt=" << dtMs << "ms"
                                      << " 变化=" << (changedPctX100 < 0
                                                          ? QStringLiteral("首帧")
                                                          : QStringLiteral("%1.%2%")
                                                                .arg(changedPctX100 / 100)
                                                                .arg(changedPctX100 % 100, 2, 10,
                                                                     QLatin1Char('0')));

                    // 可选:像素级体检(NB_STITCH_DIAG=1)。默认关闭 —— 它会额外跑一次整屏捕获,
                    // 本身就会拖慢采样,开着的时候时序数据不具代表性。
                    static int diagFrame = 0;
                    if (qEnvironmentVariableIsSet("NB_STITCH_DIAG") && diagFrame < 12) {
                        const QString dir = nb::appDataDir() + QStringLiteral("/stitch-diag");
                        QDir().mkpath(dir);
                        const QString tag =
                            QStringLiteral("%1").arg(diagFrame, 2, 10, QLatin1Char('0'));
                        frame.save(dir + QStringLiteral("/direct-") + tag + QStringLiteral(".png"));
                        qInfo().nospace() << "长截图[体检] 落盘 direct-" << tag << ".png ->" << dir;
                        ++diagFrame;
                    }

                    // ---- 拼接 ----
                    const QJsonObject r = core.stitchAppend(session, frame);
                    if (r.isEmpty()) {
                        qWarning().nospace() << "长截图:核心拒绝本帧(会话" << session
                                             << " 帧=" << frame.width() << "x" << frame.height()
                                             << ")(原因见 nbcore.log)";
                        return;
                    }
                    const QString reason = r.value("reason").toString();
                    const QJsonObject dbg = r.value("debug").toObject();
                    qInfo().nospace() << "长截图: shift=" << r.value("shiftPx").toInt()
                                      << " total=" << r.value("totalHeight").toInt()
                                      << " gaps=" << r.value("gaps").toInt()
                                      << " bands=" << r.value("bands").toInt()
                                      << " reason=" << reason
                                      << " [k=" << dbg.value("k").toInt()
                                      << " run=" << dbg.value("run").toInt()
                                      << " evidence=" << dbg.value("evidence").toInt()
                                      << " overlap=" << dbg.value("overlap").toInt()
                                      << " thr=" << dbg.value("threshold").toInt()
                                      << " age=" << dbg.value("baselineAge").toInt() << "]";
                    // 回投 GUI 线程:帧统计与进度(OverlayWidget/HUD 只能在主线程碰)
                    QMetaObject::invokeMethod(qApp,
                            [overlayGuard, changedPctX100, dtMs, r, reason] {
                        if (!overlayGuard) return;
                        overlayGuard->setStitchFrameStats(changedPctX100, dtMs);
                        overlayGuard->updateStitchProgress(r.value("totalHeight").toInt(),
                                                           r.value("gaps").toInt(),
                                                           r.value("bands").toInt(), reason);
                    }, Qt::QueuedConnection);
                });
            });

            // 「结束」:取回长图 → 走与 annotatedConfirmed 相同的入库通道
            //
            // ⚠️ **必须转出当前信号栈**:本信号可能在面板点击处理里发出,而
            //    closeAllOverlays() 会 close 掉遮罩、HUD 也会跟着销毁;
            //    随后 PNG 编码 + 写库 + 写剪贴板全跑在同一栈上 —— 实测访问违例
            //    (0xc0000005,点「结束」后立即崩溃)。转一次事件循环既退出该栈,
            //    也让「合成中」的画面有机会刷出来。
            QObject::connect(overlay, &OverlayWidget::stitchFinishRequested, overlay,
                    [stitchOverlay = QPointer<OverlayWidget>(overlay)] {
                QTimer::singleShot(0, qApp, [stitchOverlay] {
                    const QString session = g_stitchSession;
                    if (session.isEmpty()) {
                        qWarning() << "长截图:没有可结束的会话";
                        return;
                    }
                    // 无论成败,会话都已在核心侧被取走/销毁 —— 清掉 id 以免二次 finish
                    g_stitchSession.clear();
                    g_stitchOwner = nullptr;

                    // ⚠️ PNG 编码(核心)+ 整图解码(QImage::fromData)对满高长图是
                    //    数百 ms~秒级的 CPU 活,与 OCR/二维码同款放工作线程;
                    //    「合成中」的 HUD 期间保持可动。UI 收尾(入库/剪贴板/关遮罩)
                    //    必须回 GUI 线程 —— 由 QFutureWatcher::finished 带回。
                    auto* watcher = new QFutureWatcher<StitchFinishOutcome>(qApp);
                    QObject::connect(watcher, &QFutureWatcher<StitchFinishOutcome>::finished,
                            qApp, [watcher, stitchOverlay, session] {
                        watcher->deleteLater();
                        const StitchFinishOutcome out = watcher->result();
                        if (!out.ok || out.image.isNull()) {
                            qWarning() << "长截图:合成失败(会话" << session << ")";
                            return;
                        }
                        const int gaps = out.meta.value("gaps").toInt();
                        const int bands = out.meta.value("bands").toInt();
                        if (gaps > 0) {
                            qWarning().nospace() << "长截图:有 " << gaps << " 处缺口(滚动过快漏内容),"
                                                 << " 已插入 " << bands << " 条警示条";
                        }
                        qInfo().nospace() << "长截图:完成 " << out.image.width() << "x"
                                          << out.image.height() << " gaps=" << gaps
                                          << " bands=" << bands
                                          << " monitor=" << out.meta.value("monitor").toString();
                        // 把成品转发给遮罩的 stitchFinished:验收据此断言最终尺寸,
                        // 产品侧暂无订阅者(入库走下面的 finishCapture)。
                        if (stitchOverlay) stitchOverlay->reportStitchFinished(out.image);
                        const CaptureDone done = g_onCaptured;
                        g_onCaptured = {};
                        closeAllOverlays([composed = out.image, done] {
                            finishCapture(composed, done);
                        });
                    });
                    watcher->setFuture(QtConcurrent::run([session]() -> StitchFinishOutcome {
                        StitchFinishOutcome out;
                        out.ok = CoreBridge::instance().stitchFinish(session, &out.image, &out.meta);
                        return out;
                    }));
                });
            });

            // 「取消」:只丢长截图会话,不结束整次截图(选区仍在)
            QObject::connect(overlay, &OverlayWidget::stitchAborted, overlay, [] {
                abortStitchSession();
                qInfo() << "长截图:已取消(选区保留)";
            });
        }

        // ⚠️ showFullScreen() 只把窗口放到"它当前所在的屏",而新建窗口默认落在主屏:
        // 多屏时若不先定位,所有遮罩会**叠在主屏上**,看到的其实是别屏的底图被拉伸
        // (既糊又错位),点一次只关掉最上面那块 → 表现为"逐屏依次确认"。
        // 先指定目标屏 + 设好几何,再全屏,才能做到每屏一块。
        overlay->setScreen(screen);
        overlay->setGeometry(screen->geometry());
        overlay->showFullScreen();
    }

    if (g_overlays.isEmpty()) return;
    if (tracing) {
        qInfo().nospace() << "CAPTURE-TRACE 全部遮罩就绪(含采集)t=" << traceTimer.elapsed()
                          << "ms,屏数 " << g_overlays.size()
                          << ",后端 " << (CoreBridge::instance().captureBackendName());
    }
    // 计时从会话真正建立(至少有一块遮罩)开始;此前不计,避免多屏采集耗时被算进去
    if (idleSecs > 0 && g_idleTimer) g_idleTimer->start(idleSecs * 1000);
    // 让最后一块遮罩拿到键盘焦点,Esc 才有接收者;点击其它屏时 Windows 会自动
    // 激活被点的窗口,所以任意屏上的 Esc 都能取消整个会话。
    if (OverlayWidget* last = g_overlays.last().data()) {
        last->raise();
        last->activateWindow();
        last->setFocus();
    }
}

// ---- OverlayWidget ----

void startCaptureAfterHidingPanel(PanelWindow& panel, CaptureIntent intent,
                                  CaptureDone onCaptured) {
    panel.hideForCapture();
#if defined(Q_OS_WIN)
    // Windows:见头文件注释 —— hide() 之后必须等面板真的消失,否则会被拍进画面。
    // 这条是 docs/progress.md 记录的第一代实测结论,本次**没有**在 Windows 上复核过,
    // 故按"不动既有行为"处理。复核方式:Windows 上按热键后看截图里有无面板残影;
    // 若确认干净,再考虑与 Linux 对齐(而不是反过来把 Linux 的等待加回去)。
    QTimer::singleShot(150, qApp, [intent, onCaptured] {
        startCaptureSession(intent, onCaptured);
    });
#else
    // Linux:同步开始。采集本身 11~50ms,再排定时器只会多绕一圈事件循环。
    startCaptureSession(intent, onCaptured);
#endif
}

void startDelayedCapture(int seconds, CaptureIntent intent, CaptureDone onCaptured) {
    if (seconds <= 0) {
        startCaptureSession(intent, std::move(onCaptured));
        return;
    }
    auto* overlay = new CountdownOverlay(seconds);
    QPointer<CountdownOverlay> guard(overlay);
    overlay->show();
    QTimer::singleShot(seconds * 1000, [guard, intent, onCaptured] {
        // 先收起倒计时(否则数字会被冻进底图),再等窗口真正消失后采屏
        if (guard) guard->close();
        QTimer::singleShot(80, [intent, onCaptured] {
            startCaptureSession(intent, onCaptured);
        });
    });
}

int captureDelaySeconds() {
    const QJsonObject resp = CoreBridge::instance().call("get_settings");
    const int secs = resp.value("data").toObject().value("captureDelaySecs").toInt(3);
    return qBound(1, secs, 10);
}

namespace {
/// 手柄命中半径与绘制边长(逻辑像素)
constexpr int kHandleGrab = 6;
constexpr int kHandleSize = 6;
/// 判定"选区可用"的最小边长(逻辑像素):太小多半是误点
constexpr int kMinSelection = 4;
} // namespace

namespace {
// ⚠️ kElementProbeDelayMs("停稳 400ms 才投探测")已随 docs/27 的元素快照方案删除。
// 它正是用户报告"必须停 1 秒才灵敏"的主要来源:每次 mousemove 都 `start(400)`
// 重置计时器,手抖 1px 就要重新等 400ms,再叠加 77~136ms 的真实探测耗时。
// 现在元素级是"进窗预取一次 + 每帧查表(0.025ms)",不再需要停稳判定。
} // namespace

OverlayWidget::OverlayWidget(QImage frozen, int screenIndex, QScreen* screen,
                             bool rightClickCancel, bool autoStartStitching,
                             const QVector<smart::Candidate>& candidates, QWidget* parent)
    : QWidget(parent, Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::Tool),
      m_frozen(std::move(frozen)),
      m_screenIndex(screenIndex),
      m_screen(screen),
      m_rightClickCancel(rightClickCancel),
      m_autoStartStitching(autoStartStitching),
      m_candidates(candidates) {
    setCursor(Qt::CrossCursor);
    setMouseTracking(true);
    // ⚠️ 候选表在**构造前**就枚举好了(见 startCaptureSession):本窗口一旦 show,
    //    枚举结果里就全是它自己 —— 这是智能框选最容易踩的坑,别把 probe 挪进来。
}

void OverlayWidget::setFrozenImage(const QImage& image) {
    if (image.isNull()) return;
    m_frozen = image;
    update();
}

void OverlayWidget::ensureFrozenImage() {
    if (!m_frozen.isNull()) return;
    // 同步:接收方(会话层)在本调用栈内采集并回填。拿不到就保持空图,
    // 由调用点决定"本屏暂时不能确认"(见 selectionUsable)。
    emit frozenRequested();
}

void OverlayWidget::simulateBackfillFailureForTest() {
    // 把底图清成空 = 本屏回到"异步补图还没成功"的状态。**故意**不走
    // setFrozenImage(它拒绝空图),这里要的就是那个空。
    m_frozen = QImage();
    update();
}

qreal OverlayWidget::dpr() const {
    // ⚠️ 缩放比**从底图实际尺寸推导**,而不是直接信 `screen->devicePixelRatio()`:
    //    底图是核心按物理像素采的,而 geometry() 是 Qt 的逻辑像素,两者的比值
    //    就是本屏真实的"物理/逻辑"比例 —— 与底图天然自洽。
    //    直接用 devicePixelRatio() 在混合 DPI 下会与实际取到的底图脱节:
    //    一旦某屏走了回退取图(尺寸与预期不符),预览会被拉伸、框选换算也偏,
    //    表现就是"分辨率乱了"。取不到底图时才退回屏幕 DPR。
    if (m_screen) {
        const QSize logical = m_screen->geometry().size();
        if (!m_frozen.isNull() && logical.width() > 0 && logical.height() > 0) {
            const qreal sx = static_cast<qreal>(m_frozen.width()) / logical.width();
            const qreal sy = static_cast<qreal>(m_frozen.height()) / logical.height();
            // 横竖比应一致(等比缩放);不一致说明底图异常,退回屏幕 DPR 更安全
            if (qAbs(sx - sy) < 0.01 && sx > 0.1 && sx < 8.0) return sx;
        }
        return m_screen->devicePixelRatio();
    }
    return devicePixelRatioF();
}

QRect OverlayWidget::selectionPhysical() const {
    const qreal scale = dpr();
    const QRect sel = m_selection.normalized();
    // ---- 智能框选采纳的选区:直接用它**原始的物理矩形** ----
    //
    // 候选来自 Win32/UIA,本来就是精确物理像素。若先换算成逻辑(四舍五入)、
    // 再换算回物理,会引入 1~2px 的误差 —— 在 175% 缩放的屏上实测出现过
    // "框住窗口却比窗口少 1px 边"。这里只要逻辑选区仍等于当初采纳的那个,
    // 就交回原值;用户一旦手动微调(浮条模式拖手柄),再走正常换算。
    if (!m_candidatePhysical.isEmpty() && sel == m_adoptedSelection) {
        return m_candidatePhysical;
    }
    return QRectF(QPointF(sel.topLeft()) * scale, QSizeF(sel.size()) * scale).toAlignedRect();
}

// ---- 智能框选(docs/23)----
//
// 设计要点(与三套坐标的既有约定一致,别另起一套):
//  - 候选表是**虚拟桌面绝对物理像素**,只在 smart_capture.cpp 里产出;
//  - 本类所有状态(选区/候选/浮条)都是**局部逻辑像素**;
//  - 换算**每次现算**(toLocalLogical),不缓存 —— 缓存就得处理"会话中途窗口移动"。

QRect OverlayWidget::smartScreenPhysical() const {
    return smart::screenPhysicalRect(m_screen, m_frozen);
}

QVector<int> OverlayWidget::hoverStack(const QPoint& pos) const {
    return smart::candidatesAt(m_candidates, smartScreenPhysical(), pos, dpr());
}

void OverlayWidget::smartClearCandidate(bool clearElement) {
    Q_UNUSED(clearElement);
    if (m_candidate.isNull() && m_candidateLevel < 0) return;
    const QRect old = m_candidate;
    m_candidate = QRect();
    m_candidateLevel = -1;
    m_elementWindowId = 0;
    m_elementTitle.clear();
    m_hoverStackOffset = 0;
    m_wheelPicked = false;   // 候选清了,滚轮的手动选择也一并作废(docs/29 §2)
    if (!old.isNull()) update(old.adjusted(-3, -3, 3, 3));   // 只擦掉描边,不整屏刷
}

bool OverlayWidget::smartHoverUpdate(const QPoint& pos, bool allowElement) {
    // ---- 互斥矩阵(与 docs/23 §4.5 一致,顺序即优先级)----
    // 拖动中 / 微调中 / 标注态 / 长截图态 / 光标在浮条或二级条上:一律不碰候选。
    // 这些状态下手里的鼠标有别的语义,抢光标 = "拖框时选区自己乱跳"。
    if (m_selecting || m_adjusting || m_draggingStroke) return false;
    if (m_engine || stitchActive()) return false;
    if (toolbarContains(pos) || subbarWidgetContains(pos)) return false;
    // 已有选区(浮条模式采纳后 / 手框后):候选不画也就不用算。用户要重新框时
    // 一按下去 m_selection 就被清空,候选自然恢复。
    if (!m_selection.isNull()) return false;
    if (m_candidates.isEmpty()) return false;

    const QRect old = m_candidate;
    const int oldLevel = m_candidateLevel;

    // ---- 重叠栈切换偏移(滚轮)的存活条件 ----
    //
    // ⚠️ 原实现是 `if (pos != m_lastHoverPos) m_hoverStackOffset = 0;` —— 只要有
    //    **任何**一像素移动就清零。后果(2026-11-02 用户反馈"有些应用下滑轮重置
    //    框选窗口失效"):
    //
    //    * 滚轮切到第 N 个候选后,用户的手几乎不可能保持 0 像素不动 ——
    //      trackpad 的惯性、鼠标的轻微位移都会立刻把选择弹回第 0 个;
    //    * 更糟的是**元素级**场景:Chromium/IDE 的一个窗口内部就有几十个重叠的
    //      UIA 元素(窗口容器、区块、段落、单行文本层层嵌套),命中栈天然 ≥ 2 ——
    //      滚轮本来在那里最有用,却最容易被打断。而整屏最大化的单窗口几乎
    //      没有重叠栈,所以"有些应用正常、有些应用失效"。
    //
    //    正确的存活条件不是"光标没动",而是**"光标还在滚轮选中的那个候选里"**:
    //    只要没走出去,offset 就一直有效;走出去了才归零(用户已经换了目标)。
    if (!m_lastHoverPos.isNull()) {
        const QVector<int> prevStack = hoverStack(m_lastHoverPos);
        const int prevIdx = prevStack.isEmpty()
                                ? -1
                                : prevStack.at(qBound(0, m_hoverStackOffset,
                                                      prevStack.size() - 1));
        // 用**局部逻辑**矩形判定(候选表是绝对物理,换算一次即可,与绘制同口径)
        const bool stillInside =
            prevIdx >= 0 &&
            smart::toLocalLogical(m_candidates.at(prevIdx).physical, smartScreenPhysical(),
                                  dpr())
                .contains(pos);
        if (!stillInside) {
            m_hoverStackOffset = 0;
            m_wheelPicked = false;   // 走出去了 → 交还给自动细化
        }
    }
    m_lastHoverPos = pos;

    QRect picked;
    int pickedLevel = -1;
    const QVector<int> stack = hoverStack(pos);

    // ⚠️ **同一个窗口内**元素级优先:已有一个 UIA 元素预选、且光标仍在它里面,
    //    就不要退回该窗口的整窗矩形。这一条是必须的 —— 元素级是**异步**探测出来
    //    的(停稳 400ms 后才有结果),每次 mousemove 都会重算窗口级;不拦住的话
    //    元素框会在"下一帧鼠标动 1px"时被覆盖(第一版的真实缺陷)。
    //
    //    但它有**两个**附加条件,缺一就是用户实测的"全屏应用占住后,别的应用框
    //    不出来"(2026-10-26):
    //      a) 光标下命中的最前台窗口必须**就是**这个元素的属主窗口
    //         —— 否则是"后台窗口的元素"在压前台窗口;
    //      b) 该元素的窗口级候选此时**仍然在命中栈里**(窗口没被别的窗口盖住)。
    //    只有两条都成立,才说明"用户还在同一个窗口里,只是框可以更细"。
    bool keepElement = false;
    if (m_candidateLevel == 1 && !old.isNull() && old.contains(pos) && !stack.isEmpty()) {
        const smart::Candidate& top = m_candidates.at(stack.first());
        const quintptr topWindow = top.level == 0 ? top.windowId : top.windowId;
        keepElement = (topWindow == m_elementWindowId);
    }

    if (keepElement) {
        picked = old;
        pickedLevel = 1;
    } else if (!stack.isEmpty()) {
        const int idx = stack.at(qBound(0, m_hoverStackOffset, stack.size() - 1));
        const smart::Candidate& c = m_candidates.at(idx);
        picked = smart::toLocalLogical(c.physical, smartScreenPhysical(), dpr());
        pickedLevel = c.level;
        // ⚠️ 必须存成**本屏相对**物理矩形(selectionPhysical() 的契约口径),而不是
        //    c.physical 的"虚拟桌面绝对"物理。二者只在原点为 (0,0) 的主屏上相等
        //    —— 非主屏上直接回传绝对坐标,核心 crop_rgba 一钳制就是"完全越界",
        //    裁剪失败 → 不入库、不写剪贴板(用户实测:非主屏智能框选截屏丢失)。
        //    越界钳制不能省:跨屏窗口被裁进本屏的那部分才是可截的。
        m_lastCandidatePhysical =
            smart::toLocalPhysical(c.physical, smartScreenPhysical());
        // 换窗口/换目标 → 旧的元素结果作废(它属于另一个窗口)。
        if (c.level == 0 && c.windowId != m_elementWindowId) {
            m_elementTitle.clear();
        }
    }

    // ---- 元素级(docs/27):**同步查表**,不再等停稳 ----
    //
    // 旧实现:每次 mousemove 都 start(400) 重置计时器 → 手抖 1px 就重新等 400ms,
    // 再加上探测本身 77~136ms,用户体感就是"必须停 1 秒"。
    //
    // 新实现分两态:
    //   * 快照已就绪 → **当帧**查表(0.003ms),光标一动元素框就跟上,零延迟;
    //   * 快照未就绪 → 后台建一次(6~113ms),期间预选停在窗口级。
    // 因为"建快照"只在光标**首次进入**某窗口时发生一次,连续悬停的延迟归零。
    //
    // ⚠️ 只在 `picked` 非空时才查表。光标移到空白处(stack 为空)时 picked 是空,
    //    此时若还去查表,applyElementCandidate 会把**上一帧**的元素框又填回来 ——
    //    表现就是"移到桌面上,元素框赖着不走"(2026-11-02 实施期实测)。
    //
    // ⚠️ 滚轮刚切过(`m_wheelPickedOffset`)时不覆盖(2026-11-02,用户反馈"有些
    //    应用下滑轮重置框选窗口失效"的第二个成因)。查表永远返回"最深"的那个
    //    元素,而用户滚轮明确选了另一层 —— 自动覆盖等于把用户的选择按回去。
    //    只要光标还在滚轮选中的候选内,m_wheelPickedOffset 就为真(见下方归零逻辑)。
    if (allowElement && !stack.isEmpty() && !picked.isNull() && !m_wheelPicked) {
        const smart::Candidate& top = m_candidates.at(stack.first());
        const quintptr win = top.windowId;
        if (win && smart::worthProbing(win)) {
            const QRect winPhys = top.physical;
            if (ensureElementSnapshot(win, winPhys)) {
                // 快照就绪:直接查表覆盖窗口级预选(keepElement 也不会被它破坏)
                QRect elemLocal;
                if (applySnapshotCandidate(pos, &elemLocal)) {
                    picked = elemLocal;
                    pickedLevel = 1;
                }
            }
        }
    }

    if (picked == old && pickedLevel == oldLevel) return false;

    m_candidate = picked;
    m_candidateLevel = pickedLevel;
    if (pickedLevel == 0) m_elementTitle.clear();
    // 局部重绘:旧候选也要擦掉(新旧可能不相交,比如光标跳到另一个窗口)
    //
    // ⚠️ 外扩只给 3px(描边 2px + 余量)—— 这是**对的**,因为候选已不画尺寸提示
    //    (docs/28)。历史上一度画过:那时外扩 3px 不够(提示底板在候选上缘外侧
    //    约 22px),候选一移动旧数字就擦不掉,屏幕上留下一串残影。若将来又把提示
    //    加回候选,这里必须同步把上边扩到 -26,否则残影立刻复现。
    QRect dirty = picked;
    if (!old.isNull()) dirty = dirty.isNull() ? old : (old | picked);
    if (!dirty.isNull()) update(dirty.adjusted(-3, -3, 3, 3));   // 描边 2px + 余量
    return true;
}

bool OverlayWidget::ensureElementSnapshot(quintptr windowId, const QRect& winPhysical) {
    auto it = m_elementSnapshots.find(windowId);
    if (it != m_elementSnapshots.end() && it->ready) return true;
    if (m_elementSnapshotPending.contains(windowId)) return false;   // 正在建

    m_elementSnapshotPending.insert(windowId);

    // 占位:让后续查询知道"这个窗口的预取已发出"(ready=false 期间退化为窗口级)
    ElementSnapshot placeholder;
    placeholder.winPhysical = winPhysical;
    placeholder.ready = false;
    m_elementSnapshots.insert(windowId, placeholder);

    QPointer<OverlayWidget> self(this);
    auto* watcher = new QFutureWatcher<QVector<smart::ElementNode>>(this);
    connect(watcher, &QFutureWatcher<QVector<smart::ElementNode>>::finished, this,
            [self, watcher, windowId] {
        watcher->deleteLater();
        if (!self) return;
        // ⚠️ 已隐藏 / 正在销毁时**不要**再改预选、更不要 update()(docs/29 §4)。
        //
        // QPointer 只保证"对象还活着",不保证"它还能安全重绘":hide() 之后
        // widget 的 paint device 可能已被平台层回收,此时 update() 投递的重绘
        // 会让 Qt 在 begin() 失败的状态下继续走 draw*,最后在 end() 访问已释放
        // 的后备缓冲 → 0xC0000005。
        //
        // 这条竞态解释了 --smart-live-flow 那种"崩不崩看运气"(实测 0/6 ~ 4/6)
        // 的现象:取决于快照回调落地时,那块屏的遮罩是否恰好已被隐藏/清掉。
        if (self->isHidden()) return;
        self->m_elementSnapshotPending.remove(windowId);
        auto snap = self->m_elementSnapshots.find(windowId);
        if (snap == self->m_elementSnapshots.end()) return;
        snap->nodes = watcher->result();
        snap->ready = true;
        // 建完立刻用**当前**光标位置刷新一次预选 —— 用户在等待期间可能已经
        // 移到别处,让他不必再动一下才看到元素框。
        if (!self->m_candidate.isNull() || !self->m_lastHoverPos.isNull()) {
            self->applySnapshotCandidate(self->m_lastHoverPos);
            self->update();
        }
    });
    watcher->setFuture(QtConcurrent::run([windowId] {
        return smart::buildElementSnapshot(windowId);
    }));
    return false;
}

bool OverlayWidget::applySnapshotCandidate(const QPoint& cursorLocal, QRect* outLocal) {
    const QVector<int> stack = hoverStack(cursorLocal);
    if (stack.isEmpty()) return false;
    const smart::Candidate& top = m_candidates.at(stack.first());
    auto it = m_elementSnapshots.find(top.windowId);
    if (it == m_elementSnapshots.end() || !it->ready || it->nodes.isEmpty()) return false;

    const QRect screenPhys = smartScreenPhysical();
    const qreal k = dpr();
    const QPoint cursorPhysical(screenPhys.x() + qRound(cursorLocal.x() * k),
                                screenPhys.y() + qRound(cursorLocal.y() * k));
    const int minPhys = qMax(1, qRound(24 * k));

    const int idx = smart::elementAtSnapshot(it->nodes, it->winPhysical, cursorPhysical, minPhys);
    if (idx < 0) return false;

    const smart::ElementNode& node = it->nodes.at(idx);
    // 已经是这个元素:不必重设(否则每帧都会 update 一次)
    if (!m_candidate.isNull() && m_candidateLevel == 1 &&
        node.physical == m_lastCandidatePhysical) {
        if (outLocal) *outLocal = m_candidate;
        return true;
    }
    if (!applyElementCandidate(node.physical, node.title, top.windowId)) return false;
    // ⚠️ 显式把落地的局部矩形交回调用方,而不是让调用方回头读 m_candidate。
    //    读 m_candidate 会形成"写-读回环":smartHoverUpdate 里先算出 picked(可能
    //    为空 = 光标在空白处),再调本函数;若本函数只按**自身**逻辑改 m_candidate,
    //    调用方读到的就不是本帧该画的东西 —— 实测表现为"移到桌面上元素框赖着不走"。
    if (outLocal) *outLocal = m_candidate;
    return true;
}


bool OverlayWidget::applyElementCandidate(const QRect& elementPhysical, const QString& title,
                                         quintptr windowId) {
    const QRect local = smart::toLocalLogical(elementPhysical, smartScreenPhysical(), dpr());
    if (local.isEmpty()) return false;
    // 元素不该比当前窗口级预选更"大":UIA 偶尔把整窗报成单个元素。
    if (!m_candidate.isNull() && local == m_candidate) return false;
    const QRect old = m_candidate;
    m_candidate = local;
    m_candidateLevel = 1;
    m_elementTitle = title;   // 暂不展示(尺寸提示统一后移除了元素名);保留以备后续 UI
    m_elementWindowId = windowId;
    // 与 smartHoverUpdate 同口径:**本屏相对**物理(见那边的注释)。
    m_lastCandidatePhysical =
        smart::toLocalPhysical(elementPhysical, smartScreenPhysical());
    const QRect dirty = old.isNull() ? local : (old | local);
    update(dirty.adjusted(-3, -3, 3, 3));
    return true;
}


bool OverlayWidget::selectionUsable() const {
    const QRect sel = m_selection.normalized();
    // 无底图 = 本屏异步补图还没成功:此时确认会裁出一张空白图入库,不如让
    // "完成/Enter"暂时无效 —— 用户一动鼠标/按下就会补抓(见 ensureFrozenImage)。
    if (m_frozen.isNull()) return false;
    return !sel.isNull() && sel.width() >= kMinSelection && sel.height() >= kMinSelection;
}

QList<QPoint> OverlayWidget::handlePoints(const QRect& rect) const {
    const int cx = rect.center().x();
    const int cy = rect.center().y();
    return {
        rect.topLeft(),     QPoint(cx, rect.top()),    rect.topRight(),
        QPoint(rect.right(), cy),                      rect.bottomRight(),
        QPoint(cx, rect.bottom()),                     rect.bottomLeft(),
        QPoint(rect.left(), cy),
    };
}

OverlayWidget::Handle OverlayWidget::handleAt(const QPoint& pos) const {
    if (m_selection.isNull()) return Handle::None;
    const QRect r = m_selection.normalized();
    // 先看是否贴近某条边/某个角(留 kHandleGrab 的容差)
    const bool nearLeft = qAbs(pos.x() - r.left()) <= kHandleGrab;
    const bool nearRight = qAbs(pos.x() - r.right()) <= kHandleGrab;
    const bool nearTop = qAbs(pos.y() - r.top()) <= kHandleGrab;
    const bool nearBottom = qAbs(pos.y() - r.bottom()) <= kHandleGrab;
    const bool withinX = pos.x() >= r.left() - kHandleGrab && pos.x() <= r.right() + kHandleGrab;
    const bool withinY = pos.y() >= r.top() - kHandleGrab && pos.y() <= r.bottom() + kHandleGrab;
    if (!withinX || !withinY) return Handle::None;

    if (nearLeft && nearTop) return Handle::TopLeft;
    if (nearRight && nearTop) return Handle::TopRight;
    if (nearLeft && nearBottom) return Handle::BottomLeft;
    if (nearRight && nearBottom) return Handle::BottomRight;
    if (nearTop) return Handle::Top;
    if (nearBottom) return Handle::Bottom;
    if (nearLeft) return Handle::Left;
    if (nearRight) return Handle::Right;
    if (r.contains(pos)) return Handle::Inside;   // 内部 = 整体拖动
    return Handle::None;
}

Qt::CursorShape OverlayWidget::cursorForHandle(Handle handle) {
    switch (handle) {
        case Handle::TopLeft:
        case Handle::BottomRight: return Qt::SizeFDiagCursor;
        case Handle::TopRight:
        case Handle::BottomLeft: return Qt::SizeBDiagCursor;
        case Handle::Top:
        case Handle::Bottom: return Qt::SizeVerCursor;
        case Handle::Left:
        case Handle::Right: return Qt::SizeHorCursor;
        case Handle::Inside: return Qt::SizeAllCursor;
        case Handle::None: break;
    }
    return Qt::CrossCursor;
}

void OverlayWidget::applyAdjustment(const QPoint& pos) {
    const QPoint delta = pos - m_adjustStartPos;
    QRect r = m_adjustStartRect;
    if (m_activeHandle == Handle::Inside) {
        r.translate(delta);
    } else {
        if (m_activeHandle == Handle::TopLeft || m_activeHandle == Handle::Left ||
            m_activeHandle == Handle::BottomLeft)
            r.setLeft(r.left() + delta.x());
        if (m_activeHandle == Handle::TopRight || m_activeHandle == Handle::Right ||
            m_activeHandle == Handle::BottomRight)
            r.setRight(r.right() + delta.x());
        if (m_activeHandle == Handle::TopLeft || m_activeHandle == Handle::Top ||
            m_activeHandle == Handle::TopRight)
            r.setTop(r.top() + delta.y());
        if (m_activeHandle == Handle::BottomLeft || m_activeHandle == Handle::Bottom ||
            m_activeHandle == Handle::BottomRight)
            r.setBottom(r.bottom() + delta.y());
        r = r.normalized();
    }
    // 夹在窗口内:遮罩就是整屏,拖到屏外没有意义
    m_selection = r.intersected(rect());
}

void OverlayWidget::updateForSelectionChange(const QRect& oldSel) {
    const QRect newSel = m_selection.normalized();
    QRect dirty = oldSel.isNull() ? newSel : oldSel | newSel;
    // 外扩:2px 边框 + 8 个手柄(±kHandleSize/2 再加笔宽)+ 上方 26px 的尺寸提示
    // 文字(sel.y()-6 起,高约 16)。
    dirty.adjust(-kHandleSize / 2 - 2, -26, kHandleSize / 2 + 2, kHandleSize / 2 + 2);
    // 浮条/二级条随选区出现或移动,一并并入(它们在脏区外时 update 会自动裁剪)
    if (toolbarVisible()) dirty |= toolbarRect();
    if (m_subbarVisible) dirty |= subbarRect();
    update(dirty);
}

void OverlayWidget::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    // ⚠️ 守卫必须有:showFullScreen() 之后的第一帧里,窗口/后备缓冲可能尚未就绪,
    // begin() 返回 false(engine == 0),后续 draw* 全部空转并刷出
    // "QPainter::begin: Paint device returned engine == 0" + "Painter not active"。
    // docs/06 §10 记录的现象(疑似首帧黑屏)即由此而来 —— 实测缺的正是这一帧,
    // 丢掉它由 Qt 重发即可,冻结底图不会因此丢失。
    if (!painter.isActive()) return;
    const qreal scale = dpr();

    // 崩溃定位标记(docs/29 §3 排查期):只在环境变量 NB_PAINT_TRACE=1 时输出。
    // 崩溃日志能给出"崩溃前最后一句",把"哪一段绘制"从猜测变成事实。
    // 环境变量而非编译开关:发布构建同样可诊断,不用专门出一个调试版。
    static const bool paintTrace = qEnvironmentVariableIsSet("NB_PAINT_TRACE");
    auto trace = [](const char* stage) {
        qInfo().noquote() << "[PAINT]" << stage;
    };
    if (paintTrace) trace("begin");

    // 底图 + 半透明黑罩。
    // 冻结底图是**物理像素**,窗口坐标是**逻辑像素**:按 DPR 反向缩放绘制,
    // 使 1 图像像素 = 1 设备像素。若直接 drawImage(rect(), frozen),Qt 会把图
    // 重采样到逻辑矩形,高分屏上预览发虚。
    //
    // ⚠️ 曾有过"预合成成一张 QPixmap 缓存"的优化(maskedBase()),一直是
    //    `if (false && ...)` 未启用的死代码,已于 2026-12-01 删除:它每屏多持
    //    一张 4K≈33MB 的 QPixmap,而拖选局部重绘(updateForSelectionChange)
    //    已经把每帧成本压下来了,没有实测收益支撑这笔内存。要复活请先量。
    if (!m_frozen.isNull()) {
        painter.save();
        painter.scale(1.0 / scale, 1.0 / scale);
        painter.drawImage(QPoint(0, 0), m_frozen);
        painter.restore();
    } else {
        // ---- 底图尚未就绪(非光标屏异步补图中)----
        //
        // 这里**不**画"深色底 + 90α 黑罩":v1 那样做出来是一片死黑,用户
        // 的结论是"副屏坏了"/"要动鼠标才出画面"。改成中性深灰 + 一圈
        // 明显的"正在就绪"提示 —— 即使真的看到中间态,也知道是在准备,
        // 而不是以为截图功能坏了。
        painter.fillRect(rect(), QColor(42, 46, 52));
        painter.setPen(QColor(210, 214, 220, 170));
        QFont f = painter.font();
        f.setPixelSize(qMax(14, qRound(16 * scale)));
        painter.setFont(f);
        painter.drawText(rect(), Qt::AlignCenter,
                         QStringLiteral("正在准备该屏幕…"));
        return;
    }
    // 半透明黑罩(逻辑坐标,覆盖整窗)
    painter.fillRect(rect(), QColor(0, 0, 0, 90));
    if (paintTrace) trace("base-done");

    // ---- 智能框选:预选高亮 ----
    // **画在选区之前**:两者同时存在时(浮条采纳后用户又去悬停别处)选区是
    // 用户已确定的答案,必须压在候选之上,不能被虚线框盖住。
    if (!m_candidate.isNull() && m_selection.isNull()) drawCandidate(painter);
    if (paintTrace) trace("candidate-done");

    const QRect sel = m_selection.normalized();
    if (!sel.isNull()) {
        // 选区内恢复原图:目标矩形是逻辑坐标,但**源矩形必须是物理像素**,
        // 否则会从底图上取到错位的区域。
        const QRect src = selectionPhysical();
        painter.setRenderHint(QPainter::SmoothPixmapTransform);
        painter.drawImage(sel, m_frozen, src);

        // 选区边框 = theme.md §21「2px Accent」。取主题 accent(而非写死 #50A0FF):
        // 深/浅两套主题的 accent 对比度不同,写死一个值总有一套显得发灰。
        painter.setPen(QPen(ui::themeTokens().accent, 2));
        painter.setBrush(Qt::NoBrush);
        painter.drawRect(sel);

        // 标注态:引擎场景**直接渲染**进遮罩画布(不经中间 QImage)。
        //
        // 坐标换算(与 overlay_geometry.hpp 同一口径):
        //   scene 坐标 = 选区**局部**物理像素;painter 平移到选区左上并 scale(1/dpr) 后,
        //   1 场景单位 = 1 物理像素。
        //   ⚠️ render() 的 target 与 source 都必须是**场景单位**:target 写成逻辑尺寸
        //      (sel.width()) 会再被 painter 缩一次,净效果 1/dpr² —— 标注"跟着鼠标跑偏
        //      且变小",这正是 S3 标注看起来画不准的正脸。
        if (m_engine && selectionUsable()) {
            const qreal k = dpr();
            const QRectF sceneRect(annotationSceneRect());
            painter.save();
            painter.translate(sel.topLeft());
            painter.scale(1.0 / k, 1.0 / k);
            painter.setClipRect(sceneRect);          // 标注不出选区
            // 底图已由上面画过(同一张冻结图),临时藏掉场景底图项省一次整图合成
            QGraphicsItem* bg = m_engine->backgroundItem();
            if (bg) bg->setVisible(false);
            m_engine->scene()->render(&painter, sceneRect, sceneRect);
            if (bg) bg->setVisible(true);
            painter.restore();
        }
        // 微调模式:画 8 个手柄(提示可拖动调整);有标注时不画(互斥)
        // ⚠️ 长截图态也**不画**手柄:选区已锁定为采集窗口,让用户以为还能拖
        //    就会拖出新尺寸,而各帧宽度不一致时拼接必然错位(docs/19 §3.3 I1)。
        if (!m_engine && !stitchActive() && selectionUsable()) {
            painter.setPen(QPen(ui::themeTokens().accent, 1));
            painter.setBrush(QColor(255, 255, 255));
            for (const QPoint& point : handlePoints(sel)) {
                painter.drawRect(QRect(point.x() - kHandleSize / 2,
                                       point.y() - kHandleSize / 2, kHandleSize, kHandleSize));
            }
        }

        // 尺寸提示按**物理像素**显示,即最终截出来的分辨率。
        // ⚠️ 这一行文字压在**冻结底图**上(不是压在主题面板上),底图颜色由用户桌面
        //    决定 —— 因此**刻意不跟主题**,但**要跟底图的明暗**:浅色底图(白底文档/
        //    浅色网页)用深色字,深色底图(IDE 深色主题/暗页)用白字,都叠加一层
        //    低α反色底板把对比度再抬一档。
        //
        // 演进史:① 早期只有白字没底板,底图一浅文字直接糊(用户反馈"显示不清");
        // ② 补了恒定 α160 黑底板 + 白字 —— 但浅底上"黑板白字"对比巨大,底图内容
        //    被压得很重;用户随后反馈"浅底应深色字,深底应浅色字"(2026-10-31)。
        // ③ 现方案:按**提示覆盖区域**的底图亮度自适应取色。
        //
        // 亮度判定走**物理像素**均值(阈值 128,0~255):采样窗 = 底板将覆盖的区域
        // (在屏外则退到选区内部顶部 —— 那是底图上紧邻提示、明暗最接近的一块)。
        drawSizeHint(painter, sel, src.size());

        if (paintTrace) trace("selection-done");
        // 二级条再浮条(二级条在上层);长截图态下浮条让位给长截图面板
        if (!stitchActive()) {
            drawToolbar(painter);
            if (paintTrace) trace("toolbar-done");
            drawSubbar(painter);
            if (paintTrace) trace("subbar-done");
        } else {
            drawStitchPanel(painter);
            if (paintTrace) trace("stitchpanel-done");
        }
    } else if (!m_selecting) {
        // 同上:空态提示压在底图上,固定白字(理由见尺寸提示那条)。
        painter.setPen(QColor(255, 255, 255, 200));
        // 文案随能力变:有候选表时先说"移动鼠标自动框选"(那才是第一入口),
        // 手框作为第二选择;没有候选表(枚举失败/关闭设置)时退回原文案。
        // ⚠️ 直通分支已删(2026-11-01):单击只采纳,确认交给浮条/Enter/双击。
        const bool smart = !m_candidates.isEmpty();
        const QString how = smart
            ? QStringLiteral("移动鼠标自动框选,单击采纳;也可拖拽手框,滚轮切换重叠窗口,Esc 取消(屏 %1)")
            : QStringLiteral("拖拽框选;可拖手柄微调,Enter/双击/完成按钮确认,Esc 取消(屏 %1)");
        painter.drawText(rect(), Qt::AlignHCenter | Qt::AlignTop, how.arg(m_screenIndex));
    }
}

/// 预选高亮(智能框选)。
///
/// 与选区的画法**刻意不同**:选区是"已确定的答案"(实线 2px accent),
/// 候选是"跟着鼠标走的猜想"(虚线 2px accent + 内部恢复原图)。
/// 两者同时出现时用户一眼能分清"我选的"和"它猜的"。
///
/// ⚠️ 内部恢复原图这一步不能省:遮罩上盖了 90α 的黑罩,不恢复的话候选框里
///    仍是暗的,用户看不出"框住的是不是想要的那块"。
void OverlayWidget::drawCandidate(QPainter& painter) {
    const QRect r = m_candidate;
    if (r.isEmpty()) return;
    // 1) 框内按原亮度重画底图。源矩形 = 局部逻辑 × dpr(与 selectionPhysical
    //    同一换算,只是原点在屏左上而不是桌面左上 —— 底图原点就是屏左上)。
    const qreal k = dpr();
    const QRect src(QPoint(qRound(r.x() * k), qRound(r.y() * k)),
                    QSize(qRound(r.width() * k), qRound(r.height() * k)));
    if (!src.isEmpty() && m_frozen.rect().contains(src)) painter.drawImage(r, m_frozen, src);

    // 2) 虚线描边 = 主题 accent(docs/theme.md §13「Accent 默认使用 Blue」+
    //    §21「截图选区 Border 1~2px Accent」),与选区实线同一取色来源。
    //
    // ⚠️ 早期写死 0x2EE6FF(青色)有两个问题:① 与 accent 不同源,浅色主题下
    //    偏"荧光";② 深浅两套主题的 accent 对比度各调过,写死一个值总有一套
    //    显得发灰 —— 与 paintEvent 里选区边框"取主题 accent 而非写死"同一理由。
    // 宽度取 2(规范允许 1~2px):候选压在 90α 黑罩上,1px 虚线容易断续看不清。
    painter.save();
    QPen pen(ui::themeTokens().accent, 2, Qt::DashLine);
    pen.setDashPattern({4, 3});
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);
    painter.drawRect(r.adjusted(0, 0, -1, -1));
    painter.restore();

    // 3) **不画尺寸提示**(2026-11-02 用户要求,见 docs/28)。
    //
    // 原实现在这里也调 drawSizeHint,理由是"预览时对照的就是最终分辨率"。
    // 实践下来有两个问题:
    //   ① **移动残影**:候选的重绘脏区只外扩 3px(smartHoverUpdate 里),而提示
    //      底板画在候选上缘外侧约 22px —— 候选一移动,旧底板擦不掉,屏幕上留下
    //      一串"上一处的位置提示"。分辨率数字跟着鼠标疯狂跳变,视觉上就是花屏。
    //   ② **信息噪音**:悬停是"猜",数字一直在变但都不是用户的答案;真正要确认
    //      分辨率是在**采纳之后**(浮出工具栏、选区定下来那一刻)。
    // 所以只在选区(已确认)路径上显示,候选预览只留虚线框告诉用户"框住了哪块"。
}

/// 尺寸提示(分辨率)。**只画在选区上** —— 候选预览不画,理由见 drawCandidate
/// 第 3 条注释(docs/28:悬停时频繁跳变既挡视线、又因脏区不够而留残影)。
///
/// 文字 = 指定尺寸的 "宽 × 高";底板压在冻结底图上,颜色按**底板覆盖区域**的
/// 底图亮度自适应:浅底(均值 ≥ 128)→ 白板 + 深字,深底 → 黑板 + 白字。
///
/// 演进史(docs/progress.md):① 纯白字无底板 → 浅色页面糊;② 恒定黑板白字 →
/// 浅底上底图被压得很重;③ 现方案按底图明暗自适应。采样窗 = 底板自身位置,
/// 越出屏幕上缘则退到选区内部顶部等高的一条(明暗最接近)。
void OverlayWidget::drawSizeHint(QPainter& painter, const QRect& anchorLogical,
                                 const QSize& physicalSize) {
    const QString sizeText =
        QStringLiteral("%1 × %2").arg(physicalSize.width()).arg(physicalSize.height());
    const QFontMetrics fm = painter.fontMetrics();
    const QSize hintSize(fm.horizontalAdvance(sizeText) + 12, fm.height() + 6);
    const QRect hintPlate(anchorLogical.x(), qMax(0, anchorLogical.y() - hintSize.height() - 4),
                          hintSize.width(), hintSize.height());

    // 采样窗(局部物理):优先底板自身位置,越界则取锚矩形内部顶部等高的一条
    const qreal scale = dpr();
    const QRect anchorNorm = anchorLogical.normalized();
    QRect sampleLocal = hintPlate;
    if (sampleLocal.top() < 0) {
        sampleLocal = QRect(anchorNorm.x(), anchorNorm.top(),
                            qMin(hintPlate.width(), anchorNorm.width()),
                            hintPlate.height());
    }
    const QRect samplePhys(
        QPoint(qRound(sampleLocal.x() * scale), qRound(sampleLocal.y() * scale)),
        QSize(qRound(sampleLocal.width() * scale),
              qRound(sampleLocal.height() * scale)));
    const bool lightBackground = [this, &samplePhys] {
        // 均值而非中位数:这里只求"这块底图整体偏亮还是偏暗",均值够用且便宜
        qint64 sum = 0;
        qint64 n = 0;
        for (int y = samplePhys.top(); y <= samplePhys.bottom(); ++y) {
            if (y < 0 || y >= m_frozen.height()) continue;
            const QRgb* line = reinterpret_cast<const QRgb*>(m_frozen.constScanLine(y));
            for (int x = samplePhys.left(); x <= samplePhys.right(); ++x) {
                if (x < 0 || x >= m_frozen.width()) continue;
                const QRgb c = line[x];
                // Rec.601 亮度(与验收 medianLuma 同一近似)
                sum += (qRed(c) * 299 + qGreen(c) * 587 + qBlue(c) * 114) / 1000;
                ++n;
            }
        }
        return n == 0 ? true : (sum / n) >= 128;
    }();

    // 浅底:深色字 + 白色半透明底板;深底:白字 + 黑色半透明底板。
    // 底板 α 取 120:字色已对,底板只需轻压一档,不必靠浓底板硬抬对比度。
    painter.save();
    painter.setPen(Qt::NoPen);
    painter.setBrush(lightBackground ? QColor(255, 255, 255, 120)
                                     : QColor(0, 0, 0, 120));
    painter.drawRoundedRect(hintPlate, 3, 3);
    painter.setPen(lightBackground ? QColor(0x1A, 0x1A, 0x1A)
                                   : QColor(255, 255, 255));
    painter.drawText(hintPlate, Qt::AlignCenter, sizeText);
    painter.restore();
}

void OverlayWidget::mousePressEvent(QMouseEvent* e) {
    emit activity();
    // 底图未就绪时(异步补图失败),按下这一刻必须补抓 —— 否则"拖选"是在一张
    // 没有底图的画布上做的,松手也确认不了(selectionUsable 守卫)。这是恢复
    // 路径的触发点,失效时完全静默,由 --overlay-backfill-flow 钉住。
    ensureFrozenImage();
    // 右键取消(可在设置里关掉)
    if (e->button() == Qt::RightButton) {
        if (m_rightClickCancel) emit cancelled();
        return;
    }
    if (e->button() != Qt::LeftButton) return;

    // 文字输入中:先落字(点别处 = 确认,不再需要第二次点击)
    if (m_textEdit) commitInlineText();

    // 长截图面板命中:**先于一切**(含浮条)。面板激活时浮条已不显示,
    // 但两者几何可能重叠,顺序写死避免"点了面板却触发了浮条"。
    if (stitchPanelContains(e->pos())) {
        handleStitchPanelClick(e->pos());
        return;
    }
    // 长截图态下**禁止重新框选**:选区是采集窗口,拖出新选区会让已采帧与新帧
    // 宽度不一致,拼接必然错位(docs/19 §3.3 I1)。面板之外的点击一律忽略。
    if (stitchActive()) return;

    // 二级条/浮条命中:**先于一切** —— 点按钮走动作,点条上不当作重新框选。
    // 二级条已是**共享控件**(§17.3 A):按钮是真实子控件,点击根本不会落到这里;
    // 这条兜底拦的是控件的空白内边距区(落在这里 = 点在条上,不该当重新框选)。
    if (subbarWidgetContains(e->pos())) {
        return;   // 控件自己处理;遮罩什么都不做(不重框、不取消)
    }
    if (toolbarContains(e->pos())) {
        handleToolbarClick(e->pos());
        return;
    }
    // ⚠️ 这里**不能**收浮条:只要还有选区,浮条就该在(它是「完成/保存/取消」的唯一
    //    出口)。原先在"点到浮条外"时无条件 hideToolbar(),而画布上任何一次按下都算
    //    "浮条外" —— 于是**画完第一笔浮条就整条消失**,用户再也点不到完成/保存,
    //    表现就是"标注画不准、还用不了也存不了"。重新框选时选区被清空,
    //    toolbarVisible() 自然为假,不需要额外收。

    // 微调模式:已有选区时,按在手柄/内部上就进入调整,而不是重新框选。
    // ⚠️ 标注态**跳过**本段:Inside 命中会把"按下开始画画"吞成"整体拖动选区"
    // (实测症状:笔画不出现、选区跟着鼠标跑 = 整体偏移);手柄此时本就隐藏。
    if (!m_engine && !m_selection.isNull()) {
        const Handle handle = handleAt(e->pos());
        if (handle != Handle::None) {
            m_adjusting = true;
            m_activeHandle = handle;
            m_adjustStartRect = m_selection.normalized();
            m_adjustStartPos = e->pos();
            return;
        }
    }

    // 标注态:选区内的按下交给引擎(坐标换算:逻辑 → 选区局部物理,见 overlay_geometry)
    if (m_engine && m_selection.normalized().contains(e->pos())) {
        const QRect sel = m_selection.normalized();
        // 文字:浮条没有 QGraphicsView,引擎的文字图元收不到键盘 —— 用宿主 QLineEdit 收
        if (m_engine->tool() == EditorTool::Text) {
            beginInlineText(e->pos());
            return;
        }
        const QPointF scenePos = overlay::toScene(e->pos(), sel, dpr());
        m_engine->onCanvasPressed(scenePos);
        // 取色器:引擎采样后会自动切回上一个绘图工具并把颜色改掉,宿主同步选中态与光标
        m_annoTool = m_engine->tool();
        m_annoColor = m_engine->color();
        setCursor(toolCursor(m_annoTool));
        m_draggingStroke = true;
        update(sel.adjusted(-2, -2, 2, 2));   // 只重画选区(整屏重绘在 4K 上很吃帧)
        return;
    }

    // 起新选区:旧标注锚定在旧选区上,选区一变全部失效 → 退出标注态(重新来)
    if (m_engine) exitAnnotating();
    hideHoverTip();   // 浮条马上要消失,别留一条孤立的提示
    // 智能框选:记下"按下的那一刻是否压在候选上"。单击采纳的判定要靠它 ——
    // 只判抬起时的位移,会把"从空白处按下、拖 2px"也当成采纳(用户明明想手框)。
    m_pressPos = e->pos();
    m_pressOnCandidate = !m_candidate.isNull() && m_candidate.contains(e->pos());
    m_origin = e->pos();
    m_selection = QRect(m_origin, QSize(0, 0));
    // 手框/重新框选 → 采纳记录作废(否则 selectionPhysical 会拿旧候选的物理矩形)
    m_adoptedSelection = QRect();
    m_candidatePhysical = QRect();
    m_selecting = true;
    update();
}

void OverlayWidget::mouseMoveEvent(QMouseEvent* e) {
    emit activity();
    // 兜底补抓:该屏底图若还空着(异步补图失败),指针一动就同步再抓一次。
    // 内部幂等(有图直接返回),所以放在所有提前 return 之前 —— 悬停在浮条上
    // 也算"用户来了",那块屏的底图该补上,不该因为路径不同而漏。
    //
    // ⚠️ 这条路径是**最后一道**,不是主力:正常情况下异步补图早在用户移过来之前
    //    就完成了,不会走到这里。
    ensureFrozenImage();
    // 拖拽/绘制过程中的移动一律不清高亮之外的状态;高亮本身只在"悬停浮条"分支里
    // 设置,下面每个提前 return 的分支都会把光标移出浮条 —— 统一在这里清一次即可。
    if (m_selecting || m_adjusting || m_draggingStroke) setHoverButton(-1);
    // 智能框选:只在**完全没有手头动作**时更新预选(互斥矩阵在 smartHoverUpdate 里)。
    // 放在 m_selecting 分支之前是有意的:一旦开始拖,下面立刻 return,候选不会再动。
    if (!m_selecting && !m_adjusting && !m_draggingStroke) smartHoverUpdate(e->pos(), true);
    if (m_selecting) {
        const QRect oldSel = m_selection.normalized();
        m_selection = QRect(m_origin, e->pos()).normalized();
        update();
        return;
    }
    if (m_engine && m_draggingStroke) {
        const QRect sel = m_selection.normalized();
        m_engine->onCanvasMoved(overlay::toScene(e->pos(), sel, dpr()));
        update(sel.adjusted(-2, -2, 2, 2));
        return;
    }
    if (m_adjusting) {
        const QRect oldSel = m_selection.normalized();
        applyAdjustment(e->pos());
        updateForSelectionChange(oldSel);
        return;
    }
    // 悬停在浮条/二级条的按钮上:给"可点"的手型(否则标注态会顶着一个画笔光标,
    // 用户不知道这里点得动)
    if (toolbarContains(e->pos())) {
        // 悬停高亮:按**具体按钮**高亮,整条一起亮等于没告诉用户"点哪儿"。
        setHoverButton(toolbarButtonAt(e->pos()));
        setCursor(Qt::PointingHandCursor);
        return;
    }
    // 离开浮条 → 清掉高亮(否则光标移到选区里,浮条上还留着一块亮色)
    setHoverButton(-1);
    if (subbarWidgetContains(e->pos())) {
        setCursor(Qt::PointingHandCursor);
        return;
    }
    // 标注态:光标按**工具**给(文字=竖线/取色=手型/其余=十字)。
    // ⚠️ 不能落到下面的手柄逻辑:选区内会命中 Handle::Inside → SizeAllCursor,
    //    而标注态在这里是"画画",显示"可整体拖动"是误导。
    if (m_engine) {
        setCursor(toolCursor(m_engine->tool()));
        return;
    }
    // 悬停时给出光标反馈(仅微调模式有意义)
    if (!m_selection.isNull()) {
        setCursor(cursorForHandle(handleAt(e->pos())));
    }
}

void OverlayWidget::mouseReleaseEvent(QMouseEvent* e) {
    emit activity();
    if (e->button() != Qt::LeftButton) return;

    if (m_engine && m_draggingStroke) {
        const QRect sel = m_selection.normalized();
        m_engine->onCanvasReleased(overlay::toScene(e->pos(), sel, dpr()));
        m_draggingStroke = false;
        update(sel.adjusted(-2, -2, 2, 2));
        return;
    }
    if (m_adjusting) {
        m_adjusting = false;
        m_activeHandle = Handle::None;
        if (toolbarVisible()) {
            showToolbar();                    // 选区变了,浮条跟随
            if (m_subbarVisible) m_subbarRect = subbarRect();
        }
        return;   // 微调结束不触发确认
    }
    if (!m_selecting) return;

    m_selecting = false;

    // ---- 智能框选:单击即采纳 ----
    //
    // 判据是三条同时成立,**缺一不可**:
    //   a) 按下时就压在候选上(从空白处按下拖 2px 不算);
    //   b) 抬起时的位移在 startDragDistance 之内(用户没有在拖);
    //   c) 抬起点仍在候选内(手抖挪出候选边缘 = 用户想手框,让给拖拽逻辑)。
    //
    // 采纳后的去向只有两种(直通出口已随 regionAutoConfirm 移除,2026-11-01):
    //   - 长截图意图        → 进长截图就绪态;
    //   - 其余              → 选区保留 + 浮出浮条,用户再点完成。
    // 智能框选因此**不新增任何出口**,只改变"选区从哪来"。
    const bool clickLike =
        m_pressOnCandidate && m_candidate.contains(e->pos()) &&
        (e->pos() - m_pressPos).manhattanLength() <= QApplication::startDragDistance();
    m_pressOnCandidate = false;
    if (clickLike) {
        m_selection = m_candidate;
        m_adoptedSelection = m_candidate;
        m_candidatePhysical = m_lastCandidatePhysical;
        ++m_smartAccepts;
        // 来源应用(docs/25):被采纳的候选窗口,窗口存活时立刻解析 exe 名
#if defined(Q_OS_WIN)
        {
            const QVector<int> stack = hoverStack(e->pos());
            if (!stack.isEmpty())
                g_sourceOwnerExe = hwndToExeName(reinterpret_cast<HWND>(
                    m_candidates.at(stack.first()).windowId));
        }
#endif
        const QRect picked = m_selection.normalized();
        // 采纳后**保留候选**:用户点「完成」之前还想看/想换,光标一动就更新。
        if (!picked.isEmpty()) {
            if (m_autoStartStitching) {
                enterStitching();
            } else {
                showToolbar();
            }
            update();
            return;
        }
    }

    m_selection = QRect(m_origin, e->pos()).normalized();
    if (!selectionUsable()) {
        // 误点(没拖出有效范围):清掉选区,等用户重新框
        m_selection = QRect();
        update();
        return;
    }
    // 来源应用(docs/25):选区**中心点**所在的窗口(用户拍板的中心点方案),
    // 排除自身遮罩(遮罩盖满全屏,不排除的话永远命中自己)。
    // 注意 WindowFromPoint 会命中**透明遮罩下**的窗口吗?会 —— 遮罩是 WS_EX_LAYERED
    // + 全绘制,WindowFromPoint 按 hit-test 走,遮罩自身会被命中;故必须排除。
#if defined(Q_OS_WIN)
    {
        const QPoint center = m_selection.center();
        const QPoint centerGlobal = mapToGlobal(center);
        const HWND hit = ::WindowFromPoint(
            POINT{centerGlobal.x(), centerGlobal.y()});
        const bool isSelfOverlay = std::any_of(
            g_overlays.cbegin(), g_overlays.cend(),
            [hit](const QPointer<OverlayWidget>& p) {
                return !p.isNull() && p->winId() == reinterpret_cast<WId>(hit);
            });
        if (hit != nullptr && !isSelfOverlay)
            g_sourceOwnerExe = hwndToExeName(hit);
    }
#else
    // Linux(M0b):X11 命中探测与来源解析随 M2 接入(见 hwndToExeName 注释);
    // 当前来源为空 → 卡片不显示"来自 x"(降级契约)。
    g_sourceOwnerExe.clear();
#endif
    // 两种出口(直通已删,2026-11-01):
    //   1) 长截图意图 → 直接进长截图就绪态(用户已明确要长截图);
    //   2) 其余 → 保留选区 + 浮出工具栏(docs/14 §16),确认交给浮条/Enter/双击。
    if (m_autoStartStitching) {
        // ⚠️ 先 showToolbar() 再进长截图态?不要 —— 长截图态下 toolbarVisible()
        //    恒为 false,浮条根本不会显示;直接进即可。
        enterStitching();
    } else {
        showToolbar();
    }
    update();
}

void OverlayWidget::wheelEvent(QWheelEvent* e) {
    // 只在"还没有选区、没有标注、不在长截图"时拦截滚轮 —— 那正是智能框选的
    // 悬停态。其它状态下滚轮不属于遮罩(遮罩上没有可滚的东西),交回默认。
    if (!m_selection.isNull() || m_engine || stitchActive() || m_candidates.isEmpty()) {
        QWidget::wheelEvent(e);
        return;
    }
    const QPoint pos = e->position().toPoint();
    const QVector<int> stack = hoverStack(pos);
    if (stack.size() < 2) {
        // 没有重叠就没有可切换的:不吞事件(让用户知道"这里滚不动")
        QWidget::wheelEvent(e);
        return;
    }
    const int step = e->angleDelta().y() > 0 ? 1 : -1;
    m_hoverStackOffset = (m_hoverStackOffset + step + stack.size()) % stack.size();
    m_lastHoverPos = pos;
    // 标记"用户用滚轮明确选过" → smartHoverUpdate 里的元素级自动细化不再覆盖它。
    // 否则查表永远返回最深元素,滚轮选中的那一层会被立刻按回去(docs/29 §2)。
    m_wheelPicked = true;
    const smart::Candidate& c = m_candidates.at(stack.at(m_hoverStackOffset));
    const QRect picked = smart::toLocalLogical(c.physical, smartScreenPhysical(), dpr());
    if (!picked.isEmpty()) {
        const QRect old = m_candidate;
        m_candidate = picked;
        m_candidateLevel = c.level;
        // ⚠️ 这里此前漏更新 m_lastCandidatePhysical:滚轮切到另一个窗口后单击
        //    采纳,拿到的却是**上一个**候选的物理矩形 —— 主屏上也会裁错区域。
        //    与 smartHoverUpdate 同口径,存**本屏相对**物理。
        m_lastCandidatePhysical =
            smart::toLocalPhysical(c.physical, smartScreenPhysical());
        const QRect dirty = old.isNull() ? picked : (old | picked);
        update(dirty.adjusted(-3, -3, 3, 3));
    }
    e->accept();
}

void OverlayWidget::mouseDoubleClickEvent(QMouseEvent* e) {
    if (e->button() != Qt::LeftButton) return;
    if (!selectionUsable()) return;
    // 标注态双击 = 在画布上点两下,不该当成"确认"把标注丢掉
    if (m_engine) return;
    confirmSelection();
}

void OverlayWidget::keyPressEvent(QKeyEvent* e) {
    emit activity();
    if (e->key() == Qt::Key_Escape) {
        // 长截图态的 Esc 是**分层**的(docs/19 §3.4):
        //   采集中 → 结束并合成(不丢已采内容;用户常按 Esc 表示"拍到这儿")
        //   就绪态 → 退出长截图态,回到普通框选(选区仍在)
        // 只有在普通框选态才取消整次截图。
        if (stitchCapturing()) {
            toggleStitchCapture();
            return;
        }
        if (stitchActive()) {
            exitStitching();
            return;
        }
        emit cancelled();
        return;
    }
    if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) {
        if (stitchActive()) return;   // 长截图态用面板按钮,Enter 不做确认
        if (selectionUsable()) confirmSelection();
        return;
    }

    // ---- 标注态撤销/重做(docs/17 §17.3 A 漏项)----
    //
    // 二级条上一直有撤销/重做按钮,但**键盘没有任何入口**:而标注是"一手鼠标一手
    // 快捷键"的操作,画错一笔还得移回二级条点按钮,手感很差。编辑器侧(Ctrl+Z /
    // Ctrl+Shift+Z / Ctrl+Y)早已支持,这里补齐同一套,免得两边不一致。
    //
    // ⚠️ 必须在**标注态**才处理:非标注态的 Ctrl+Z 属于别的语义(将来若有),
    //    这里不该吞掉按键。
    if (m_engine && (e->modifiers() & Qt::ControlModifier)) {
        const bool shift = e->modifiers().testFlag(Qt::ShiftModifier);
        if (e->key() == Qt::Key_Z) {
            if (shift) m_engine->undoStack()->redo();
            else m_engine->undoStack()->undo();
            update(m_selection.normalized().adjusted(-2, -2, 2, 2));
            return;
        }
        if (e->key() == Qt::Key_Y) {
            m_engine->undoStack()->redo();
            update(m_selection.normalized().adjusted(-2, -2, 2, 2));
            return;
        }
    }
}

// ---- 框选后浮出工具栏(docs/14 §16;框选后的唯一出口)----

namespace {

/// 按钮文案与索引一一对应(宽度均分,见 overlay::kToolbarWidth)。
QString toolbarButtonText(int index) {
    switch (index) {
        case 0: return QStringLiteral("标注");
        case 1: return QStringLiteral("OCR取字");
        case 2: return QStringLiteral("二维码");
        case 3: return QStringLiteral("翻译");
        case 4: return QStringLiteral("长截图");
        case 5: return QStringLiteral("贴图");
        case 6: return QStringLiteral("保存");
        case 7: return QStringLiteral("透明");   // 底板不透明度三档循环(docs/17 §17.5)
        case 8: return QStringLiteral("完成");
        default: return QStringLiteral("取消");
    }
}

/// 按钮说明(悬停停留后显示)。与 toolbarButtonText 的索引一一对应。
///
/// 为什么需要:「透明」「贴图」这类两字标签**不自明** —— 用户不知道"透明"是
/// 调底板档位、"贴图"是钉到屏幕。二级条是真控件所以有 tooltip,主浮条是自绘的,
/// 一直没有(barAlphaTip() 写了却从没人调用,是典型的"想做但没接上")。
QString toolbarButtonTipText(int index) {
    switch (index) {
        case 0: return QStringLiteral("标注:在选区内就地画笔/箭头/文字");
        case 1: return QStringLiteral("OCR 取字:识别选区文字并复制到剪贴板");
        case 2: return QStringLiteral("二维码:识别选区内的二维码并复制其内容");
        case 3: return QStringLiteral("翻译:识别选区文字并打开翻译页(截图入库)");
        case 4: return QStringLiteral("长截图:滚动采集(选区转为采集窗口)");
        case 5: return QStringLiteral("贴图:把选区钉在屏幕上");
        case 6: return QStringLiteral("保存:选区另存为图片文件");
        case 7: return QStringLiteral("底板不透明度:不透明 / 半透 / 极简 循环");
        case 8: return QStringLiteral("完成:入库并写剪贴板 (Enter)");
        default: return QStringLiteral("取消本次截图 (Esc)");
    }
}

/// 悬停停留多久才弹提示(毫秒)。
///
/// 取 700:浮条是一次性扫过的目标,鼠标划过每个按钮都弹提示会把屏幕刷满;
/// 而 200~300ms 又太容易"手抖触发"。700ms 的含义是"主动停下想看清这是什么"。
constexpr int kHoverTipDelayMs = 700;

} // namespace

bool OverlayWidget::toolbarVisible() const {
    // 长截图态下浮条让位:两套面板叠在一起既挡内容又抢命中
    if (stitchActive()) return false;
    return selectionUsable();
}

QRect OverlayWidget::toolbarRect() const {
    // 摆位(下/上翻转 + 夹屏)统一在 overlay::toolbarRectFor —— 与验收共用同一份算式
    return overlay::toolbarRectFor(m_selection.normalized(), size(),
                                   QSize(overlay::kToolbarWidth, overlay::kButtonHeight),
                                   overlay::kBarMargin);
}

void OverlayWidget::showToolbar() {
    m_toolbarRect = toolbarRect();
    if (m_subbarVisible) {
        m_subbarRect = subbarRect();   // 二级条跟着浮条走
        if (m_subbar) { m_subbar->setGeometry(m_subbarRect); m_subbar->raise(); }
    }
    update();
}

void OverlayWidget::confirmSelection() {
    // 标注态:提交**含标注**的合成图。annotatedConfirmed 此前只连接、从不发射 ——
    // 于是"标注后 Enter/完成"入库的都是没标注的底图,用户看到的就是"标注保存不下来"。
    if (m_engine) {
        m_engine->bakeTextItem();
        const QImage composed = m_engine->compose(annotationSceneRect());
        if (!composed.isNull()) {
            emit annotatedConfirmed(composed);
            return;
        }
    }
    emit regionConfirmed(selectionPhysical());
}

bool OverlayWidget::toolbarContains(const QPoint& pos) const {
    return toolbarVisible() && m_toolbarRect.contains(pos);
}

QRect OverlayWidget::toolbarButtonRect(int index) const {
    const int count = overlay::kToolbarButtons;
    if (index < 0 || index >= count) return QRect();
    // 均分。**余数给最后一个按钮**:rc.width() 未必被 count 整除(见 overlay_geometry
    // 的 kToolbarWidth 说明),按整数除法算宽度时最右侧会缺几条像素 —— 那几条属于
    // 最后一个按钮,绘图与命中都按同一个算式取,点它才不会有"差 1px 点不到"的死角。
    const int base = m_toolbarRect.width() / count;
    const int x = m_toolbarRect.x() + index * base;
    const int w = (index == count - 1) ? (m_toolbarRect.right() - x + 1) : base;
    return QRect(x, m_toolbarRect.y(), w, m_toolbarRect.height());
}

int OverlayWidget::toolbarButtonAt(const QPoint& pos) const {
    if (!toolbarVisible() || !m_toolbarRect.contains(pos)) return -1;
    const int count = overlay::kToolbarButtons;
    for (int i = 0; i < count; ++i) {
        if (toolbarButtonRect(i).contains(pos)) return i;
    }
    return -1;
}

QString OverlayWidget::toolbarButtonTip(int index) const {
    if (index < 0 || index >= overlay::kToolbarButtons) return QString();
    // 「透明」档位的说明跟着当前档位走(barAlphaTip 终于有了调用点):
    // 用户点一下想知道"现在是哪一档",光说"循环切换"没用。
    if (index == 7) return barAlphaTip();
    // 「OCR取字」进行中:说明还要告诉用户"为什么点不动"
    if (index == 1 && m_ocrPending) return QStringLiteral("正在识别中…(完成前不能重复触发)");
    return toolbarButtonTipText(index);
}

void OverlayWidget::scheduleHoverTip(int index) {
    if (index < 0) {
        hideHoverTip();
        return;
    }
    if (m_hoverTipShownFor == index) return;   // 同一个按钮已经弹过,别重复弹
    if (!m_hoverTipTimer) {
        m_hoverTipTimer = new QTimer(this);
        m_hoverTipTimer->setSingleShot(true);
        m_hoverTipTimer->setInterval(kHoverTipDelayMs);
        connect(m_hoverTipTimer, &QTimer::timeout, this, [this] {
            if (m_hoverButton < 0) return;
            const QString tip = toolbarButtonTip(m_hoverButton);
            if (tip.isEmpty()) return;
            m_hoverTipShownFor = m_hoverButton;
            // 锚在按钮正上方;QToolTip 会自动夹进屏幕
            const QRect btn = toolbarButtonRect(m_hoverButton);
            QToolTip::showText(mapToGlobal(QPoint(btn.center().x(), btn.top() - 6)), tip,
                               this, QRect(), 6000);
        });
    }
    m_hoverTipTimer->start();
}

void OverlayWidget::hideHoverTip() {
    if (m_hoverTipTimer) m_hoverTipTimer->stop();
    m_hoverTipShownFor = -1;
}

void OverlayWidget::setHoverButton(int index) {
    if (m_hoverButton == index) return;
    m_hoverButton = index;
    // 换按钮 = 重新开始计时;移出浮条 = 立刻收起(提示不该跟着鼠标乱飘)
    scheduleHoverTip(index);
    if (m_toolbarRect.isNull()) {
        update();
        return;
    }
    // 只重绘浮条(含一点余量给悬停圆角),不整屏刷 —— 遮罩是整屏窗口,4K 上整屏
    // 重绘约 10ms,鼠标每动一格都刷会明显掉帧。
    update(m_toolbarRect.adjusted(-2, -2, 2, 2));
}

void OverlayWidget::drawToolbar(QPainter& painter) const {
    if (!toolbarVisible()) return;
    const ui::ThemeTokens& t = ui::themeTokens();
    const QRect rc = m_toolbarRect;
    const int count = overlay::kToolbarButtons;

    // ---- 底板:主题 surface + 用户可调不透明度(docs/17 §17.5)----
    // ⚠️ 底色**不再写死 #26272E**:那是"无论什么主题工具栏都是深色"的根因。
    //    底板取主题 surface,描边取主题 border —— 浅色主题下才是"白底 + 浅灰边"。
    const int radius = 8;   // theme.md §11:Panel 圆角 8
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(QPen(ui::panelBorder(), 1));
    painter.setBrush(ui::panelPlate(barAlpha()));
    painter.drawRoundedRect(QRectF(rc).adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
    painter.setRenderHint(QPainter::Antialiasing, false);

    // 极简档(70% 不透明)下普通文字会"透到看不清" —— 提高对比度兜底。
    // 只用**纯黑/纯白**做兜底色:主题前景色本身就是最高对比档,再"提亮"只会
    // 变成同色。语义色(完成/取消/激活)不受影响,见下。
    const QColor baseFg = barNeedsContrastBoost()
                              ? (ui::isDarkTheme() ? QColor(0xFF, 0xFF, 0xFF)
                                                   : QColor(0x00, 0x00, 0x00))
                              : t.textPrimary;

    for (int i = 0; i < count; ++i) {
        const QRect btn = toolbarButtonRect(i);
        const QRect fill = btn.adjusted(2, 3, -2, -3);   // 高亮/激活底衬内缩,不顶到描边
        // 索引顺序(与 toolbarButtonText 一一对应):
        // 0 标注 / 1 OCR取字 / 2 二维码 / 3 翻译 / 4 长截图 / 5 贴图 /
        // 6 保存 / 7 透明 / 8 完成 / 9 取消
        const bool active = (i == 0 && annotating()) || (i == 4 && stitchActive());

        if (active) {
            // 激活态 = theme.md §15 的 Selected:AccentSoft 底 + Accent 字。
            // 底板是半透的,故用 accent 低 alpha 衬底(等效 AccentSoft 叠在 surface 上)。
            painter.setPen(Qt::NoPen);
            painter.setBrush(ui::activeFill());
            painter.drawRoundedRect(fill, 6, 6);
        } else if (i == m_hoverButton) {
            // 悬停 = theme.md §15 的 Hover:SurfaceHover。同样用前景低 alpha 表达,
            // 深色下变"提亮"、浅色下变"压暗",一套算式两套主题都成立。
            painter.setPen(Qt::NoPen);
            painter.setBrush(ui::hoverFill(barNeedsContrastBoost() ? 40 : 28));
            painter.drawRoundedRect(fill, 6, 6);
        }

        QColor fg = baseFg;
        if (active) fg = t.accent;
        if (i == 8) fg = t.success;   // 完成:绿(语义色,主题内两套都保证对比度)
        if (i == 9) fg = t.error;     // 取消:红
        if (i == 7) fg = t.textSecondary;   // 透明档位:次要动作,弱化
        // 识别进行中:「OCR取字」置灰(它自己也会拒绝重入,这里是**看得见**的那一半)。
        // 只靠"点了没反应"用户会以为按钮坏了 —— 状态必须同时可见。
        if (i == 1 && m_ocrPending) fg = t.textDisabled;
        painter.setPen(fg);
        painter.drawText(btn, Qt::AlignCenter, toolbarButtonText(i));

        if (i < count - 1) {
            // 分隔线:主题边框色低 alpha。原来是白色 28α —— 浅色主题下等于看不见。
            painter.setPen(ui::withAlpha(t.borderStrong, 170));
            painter.drawLine(btn.topRight() + QPoint(0, 9),
                             btn.bottomRight() - QPoint(0, 9));
        }
    }
}

void OverlayWidget::handleToolbarClick(const QPoint& pos) {
    // 命中走 toolbarButtonAt —— 与 drawToolbar 共用同一份几何(见 toolbarButtonRect)。
    const int index = toolbarButtonAt(pos);
    if (index < 0) return;
    hideHoverTip();   // 已经点下去了,说明用户看懂了;提示别继续压在上面
    switch (index) {
        case 7:   // 透明:底板不透明度三档循环(即时生效,不结束会话)
            cycleBarAlpha();
            return;
        case 8:   // 完成
            confirmSelection();
            return;
        case 9:   // 取消
            emit cancelled();
            return;
        case 0:   // 标注:进入/退出标注态(S3)
            if (annotating()) exitAnnotating();
            else enterAnnotating();
            m_toolbarRect = toolbarRect();   // 布局可能因二级条显隐变化
            update();
            return;
        case 4:   // 长截图:进入长截图态(不结束会话 —— 选区转为采集窗口)
            enterStitching();
            return;
        default:
            break;
    }
    // OCR/贴图/保存:输入 = 选区图(未标注时零 compose 开销,docs/14 §16.3-6);
    // 有标注则用引擎合成(含标注)。
    // ⚠️ 引擎场景是**选区局部**物理像素(原点在选区左上),必须传 annotationSceneRect();
    //    传全局 selectionPhysical() 等于取"场景的右下角一块",实测存出来是错位 + 右下空白。
    const QImage cropped = m_engine ? m_engine->compose(annotationSceneRect())
                                    : m_frozen.copy(selectionPhysical());
    if (cropped.isNull()) return;
    // 决策:内容提取类(OCR/二维码/翻译)与存取类(贴图/保存)在完成后**结束会话**
    // —— 与形态 B 一致。索引:1 OCR取字 / 2 二维码 / 3 翻译 / 5 贴图 / 6 保存
    switch (index) {
        case 1: {  // OCR取字:异步(0.4~5s)
            // ---- 防重入 ----
            // 识别是 0.4~5s 的异步任务。此前没有任何进行中状态:连点 N 次就并发起
            // N 个识别,而每个 finished 回调都会 emit cancelled() —— 用户看到的是
            // "点一次取字,截图会话被取消好几次",还白烧 N 次推理(全屏 OCR 很贵)。
            if (m_ocrPending) return;
            m_ocrPending = true;
            // 面板定位基准在**此刻**固化(理由见 showOcrResultPanel 的注释)
            const QRect ocrAnchor = QRect(mapToGlobal(m_selection.normalized().topLeft()),
                                          m_selection.normalized().size());
            emit activity();
            update(m_toolbarRect.adjusted(-2, -2, 2, 2));   // 「OCR取字」按钮置灰
            auto* watcher = new QFutureWatcher<OcrTextWithLines>(this);
            // cropped 按值捕获:识别结果面板要保存它(图中取字的高亮底图),
            // 而本函数返回后就地销毁了选区状态。
            connect(watcher, &QFutureWatcher<OcrTextWithLines>::finished, this,
                    [this, watcher, cropped, ocrAnchor] {
                watcher->deleteLater();
                const OcrTextWithLines ocr = watcher->result();
                const QString& text = ocr.text;
                // 「取字」的落点是**系统剪贴板**:识别到就写进去,用户 Ctrl+V 直接可用。
                // ⚠️ 此前这里只把文本塞进 QToolTip 展示、**从不写剪贴板** ——
                //    用户点「OCR取字」后剪贴板里当然什么都没有(docs/14 §16 只写了
                //    "识别 → 弹层",漏了写剪贴板这一步;参照实现是 CoreFacade::
                //    processCapture 的 copy_text_to_clipboard)。
                //    经核心写入而非 Qt:核心的 clipboard_win 带打开重试,别的进程
                //    短暂占用时 Qt 会静默失败(日志里 "Unable to obtain clipboard" 即此类)。
                QString notice;
                if (text.isEmpty()) {
                    notice = QStringLiteral("未识别到文字(图片可能不含可识别文本)");
                } else if (CoreBridge::instance().copyTextToClipboard(text)) {
                    notice = QStringLiteral("已识别 %1 个字符并复制到剪贴板").arg(text.size());
                } else {
                    notice = QStringLiteral("识别成功,但写入剪贴板失败");
                }
                m_ocrPending = false;
                // ---- 结果**驻留**(与编辑器 showOcrResult 同一形态)----
                // 此前只用 QToolTip 提示 4 秒并立刻结束会话:用户既看不清整段文本,
                // 也没法只取其中几行 —— 同一个 OCR 能力在两处体验完全不同。
                // 现在弹一个可驻留、可鼠标选取的面板,用户读完自己关。
                showOcrResultPanel(text, notice, cropped, ocrAnchor, ocr.lines);
                update();
                emit cancelled();
            });
            connect(watcher, &QFutureWatcher<OcrTextWithLines>::canceled, watcher,
                    &QObject::deleteLater);
            watcher->setFuture(QtConcurrent::run([cropped]() -> OcrTextWithLines {
                return CoreBridge::instance().ocrImageDetailed(cropped);
            }));
            // 进行中提示仍走轻量 tooltip(此刻没有可操作的文本,弹面板只是噪音)
            QToolTip::showText(mapToGlobal(m_toolbarRect.topLeft()),
                               QStringLiteral("识别中…"), this, QRect(), 2500);
            return;
        }
        case 2: {  // 二维码:解码毫秒级,但保持与 OCR 同一异步形态(结果面板共用)
            // 防重入复用 m_ocrPending:OCR 与二维码都是"异步 → 完成后结束会话",
            // 一条 pending 闸同时挡住两条链的并发双结束。
            if (m_ocrPending) return;
            m_ocrPending = true;
            const QRect qrAnchor = QRect(mapToGlobal(m_selection.normalized().topLeft()),
                                         m_selection.normalized().size());
            emit activity();
            auto* watcher = new QFutureWatcher<QrDecodeResult>(this);
            connect(watcher, &QFutureWatcher<QrDecodeResult>::finished, this,
                    [this, watcher, cropped, qrAnchor] {
                watcher->deleteLater();
                const QrDecodeResult qr = watcher->result();
                QString notice;
                if (!qr.found || qr.text.isEmpty()) {
                    notice = QStringLiteral("未识别到二维码(框选需包含完整码面)");
                } else if (CoreBridge::instance().copyTextToClipboard(qr.text)) {
                    notice = QStringLiteral("已识别二维码并复制到剪贴板");
                } else {
                    notice = QStringLiteral("识别成功,但写入剪贴板失败");
                }
                m_ocrPending = false;
                // 面板与 OCR 共用:文本 + 源图;识别到 URL 时面板会给出「打开链接」
                showOcrResultPanel(qr.found ? qr.text : QString(), notice, cropped, qrAnchor);
                update();
                emit cancelled();
            });
            connect(watcher, &QFutureWatcher<QrDecodeResult>::canceled, watcher,
                    &QObject::deleteLater);
            watcher->setFuture(QtConcurrent::run([cropped]() -> QrDecodeResult {
                return CoreBridge::instance().qrDecodeRgba(cropped);
            }));
            return;
        }
        case 3: {  // 翻译:与热键「截图翻译」(Ctrl+Shift+E)同一语义
            // 截图入库 + 写剪贴板,再按条目 OCR → translatePrefill → 面板翻译页
            // 自动出译文。显式带回调而非读 g_onCaptured(那是热键链路的会话级状态,
            // 浮条按钮不该耦合);翻译面板由 main.cpp 的 translatePrefill 接线唤起。
            emit activity();
            finishCapture(cropped, [](const QString& entryId) {
                CoreFacade::instance().processCapture(entryId, QStringLiteral("translate"));
            });
            emit cancelled();   // 立即让位(ingest 同步毫秒级,与确认链同先例)
            return;
        }
        case 5:    // 贴图
            pinComposedImage(cropped);
            emit cancelled();
            return;
        case 6: {  // 保存
            bakeSaveDialog(cropped);
            emit cancelled();
            return;
        }
        default:
            return;
    }
}


// ---- OCR 结果驻留面板 ----

void OverlayWidget::showOcrResultPanel(const QString& text, const QString& reason,
                                       const QImage& source, const QRect& anchorGlobal,
                                       const QVector<OcrLineBox>& lines) {
    // ⚠️ 调用点紧跟着 emit cancelled():遮罩会被 close() 销毁。因此这里
    //    **必须**用顶层窗口(内部 new 的 parent 是 nullptr),不能挂 this 当子控件
    //    —— 否则面板与遮罩同生共死,用户根本看不到结果。
    //
    // popup=false:工具窗口,点别处不会关。用户常常要对照着原图一段段挑文本,
    // 点一下就被关掉会很难用;关闭由用户自己点「关闭」。
    // anchor=this:定位时仍以遮罩(此刻还在)为基准,夹进屏幕可用区。
    // ⚠️ 基准是**选区**的全局矩形,不是 this。
    //    this 是整屏遮罩,frameGeometry() 就是整块屏 —— 传它会把面板摆到屏幕边角,
    //    而不是用户刚框的那块内容旁边(用户报的缺陷)。
    OcrResultPanel::showResult(text, reason, source, anchorGlobal, /*popup=*/false, lines);
}

// ---- 滚动长截图态(docs/19 §3.2)----

void OverlayWidget::enterStitching() {
    if (m_stitch != StitchState::Off) return;
    if (!selectionUsable()) return;   // 没有选区就没有采集窗口
    // 标注与长截图**互斥**:标注锚定在选区上,而长截图的选区是采集窗口。
    // 两者同时生效会让"画在选区里的笔画"跟着长图一起被滚走,语义混乱。
    //
    // ⚠️ 但**不能静默丢弃**:此前这里直接 exitAnnotating(),用户画完标注再点
    //    「长截图」,画的东西一声不响就没了。有标注时必须先问一句 —— 只在
    //    "真的有标注"时问,空引擎(进了标注态但没画)照旧静默退出。
    if (m_engine) {
        if (hasAnnotations()) {
            const auto answer = QMessageBox::question(
                this, QStringLiteral("长截图"),
                QStringLiteral("长截图会重新采集滚动内容,当前选区上的 %1 条标注将被丢弃。\n"
                               "要继续吗?")
                    .arg(m_engine->undoStack()->count()),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (answer != QMessageBox::Yes) return;   // 用户反悔:留在标注态,什么也不变
        }
        exitAnnotating();
    }
    m_stitch = StitchState::Ready;
    m_stitchTotalHeight = 0;
    m_stitchGaps = 0;
    m_stitchBands = 0;
    m_stitchNotice = QStringLiteral("点「开始」后滚动页面,内容变化即自动采集");
    m_stitchPanelRect = stitchPanelRect();
    update();
    qInfo() << "长截图:进入就绪态,选区 =" << m_selection.normalized();
}

void OverlayWidget::exitStitching() {
    if (m_stitch == StitchState::Off) return;
    stopStitchSampling();
    setStitchOverlayHidden(false);
    m_stitch = StitchState::Off;
    m_stitchNotice.clear();
    m_stitchTotalHeight = 0;
    m_stitchGaps = 0;
    m_stitchBands = 0;
    m_stitchRegionDevice = QRect();
    update();
}

bool OverlayWidget::toggleStitchCapture() {
    if (m_stitch == StitchState::Off) return false;
    CoreBridge& core = CoreBridge::instance();

    if (m_stitch == StitchState::Ready) {
        // ---- 进入采集:先把"截哪块、什么上限"固化到核心 ----
        //
        // 顺序不能颠倒:begin 成功才隐藏遮罩。begin 失败时遮罩原样留着,
        // 用户还能改选区/取消 —— 而不是面对一个"界面不见了但什么都没发生"的局面。
        if (!core.hasStitch()) {
            m_stitchNotice = QStringLiteral("核心版本过旧,缺少长截图导出(nb_stitch_begin)");
            update();
            return false;
        }
        if (!g_stitchSession.isEmpty()) {
            // 会话级只允许一个采集者。第二块屏想采时必须**明确拒绝**:
            // 旧实现是共用全局 id,后一块屏的帧因宽度不符被核心拒绝后只 warn。
            m_stitchNotice = QStringLiteral("另一块屏正在采集,请先在那块屏点「结束」");
            update();
            qWarning() << "长截图:拒绝第二个采集者(已有会话" << g_stitchSession << ")";
            return false;
        }

        // 坐标真值:**设备像素、相对本屏左上角**。只用一次换算,采集期不再重算。
        m_stitchRegionDevice = selectionPhysical();
        if (m_stitchRegionDevice.isEmpty()) {
            m_stitchNotice = QStringLiteral("选区为空,无法开始");
            update();
            return false;
        }
        const QJsonObject settings = core.call(QStringLiteral("get_settings"));
        const QJsonObject data =
            settings.value("ok").toBool() ? settings.value("data").toObject() : QJsonObject{};
        const int maxHeight = data.value("stitchMaxHeight").toInt(30000);
        const qint64 maxBytes =
            static_cast<qint64>(data.value("stitchMaxBytes").toDouble(128.0 * 1024 * 1024));
        const int overlapRatio = data.value("stitchOverlapRatio").toInt(3);
        const int sampleMs = qBound(overlay::kStitchSampleMinMs,
                                    data.value("stitchSampleIntervalMs").toInt(
                                        overlay::kStitchSampleIntervalMs),
                                    overlay::kStitchSampleMaxMs);

        // 会话 id 先接住:begin 成功后它必须跨帧存活(采集 handler 用它 append)
        const QString session = newStitchSession();
        QString err;
        if (!core.stitchBegin(session, m_screen, m_stitchRegionDevice, maxHeight, maxBytes,
                              overlapRatio, &err, dpr())) {
            m_stitchNotice = QStringLiteral("无法开始长截图:%1").arg(err);
            update();
            qWarning() << "长截图:begin 失败," << err;
            return false;
        }
        g_stitchSession = session;
        g_stitchOwner = this;
        qInfo().nospace() << "长截图:会话" << session << " 选区(设备像素)="
                          << m_stitchRegionDevice
                          << " 屏=" << (m_screen ? m_screen->name() : QStringLiteral("?"))
                          << " dpr=" << dpr() << " 采样=" << sampleMs << "ms";

        m_stitch = StitchState::Capturing;
        m_stitchTotalHeight = 0;
        m_stitchGaps = 0;
        m_stitchBands = 0;
        m_stitchNotice = QStringLiteral("采集中…滚动页面;点「结束」或按 Esc 完成");

        // ---- 隐藏遮罩 + 立起 HUD,然后**等一轮事件循环**再采首帧 ----
        //
        // 顺序是硬要求:遮罩必须先真正消失,首帧才可能是"纯页面"。
        // 旧实现在同一个调用栈里先挖洞再同步采首帧,挖洞后的重绘是异步的,
        // 首帧常拿到遮罩残影,与后续帧无法匹配 → 后续全 no-overlap。
        setStitchOverlayHidden(true);
        if (!m_stitchHud) {
            m_stitchHud = new StitchHud(m_screen, m_stitchRegionDevice, dpr(), this);
            connect(m_stitchHud, &StitchHud::finishRequested, this,
                    [this] { toggleStitchCapture(); });
            connect(m_stitchHud, &StitchHud::abortRequested, this,
                    [this] { abortStitchFromPanel(); });
        }
        m_stitchHud->setStatus(QStringLiteral("准备采集…"));
        m_stitchHud->showHud();
        if (m_stitchHud->escUnavailable()) {
            m_stitchNotice = QStringLiteral("Esc 被占用,请用面板按钮收尾");
        }
        update();

        auto* timer = m_stitchTimer;   // 启动节拍(见 startStitchSampling)
        QTimer::singleShot(0, this, [this, timer, sampleMs] {
            if (!stitchCapturing()) return;   // 期间已被取消
            if (timer) timer->setInterval(sampleMs);
            startStitchSampling();
            // 首帧:遮罩已隐藏且至少经过一轮事件循环,此时抓到的是纯页面
            m_stitchSampling = true;
            emit stitchFrameRequested();
        });
        return true;
    }

    // ---- 采集中 → 结束:交给会话层收尾(它调核心 finish 并入库) ----
    m_stitch = StitchState::Ready;
    stopStitchSampling();
    if (m_stitchHud) {
        m_stitchHud->setStatus(QStringLiteral("正在合成…"));
        m_stitchHud->hideHud();
    }
    setStitchOverlayHidden(false);
    m_stitchNotice = QStringLiteral("正在合成…");
    update();
    emit stitchFinishRequested();
    return false;
}

/// 面板「取消」:丢弃已采集内容、退出长截图态(选区仍在,可重新点开始)。
void OverlayWidget::abortStitchFromPanel() {
    stopStitchSampling();
    if (m_stitchHud) {
        m_stitchHud->hideHud();
        m_stitchHud->deleteLater();
        m_stitchHud = nullptr;
    }
    setStitchOverlayHidden(false);
    m_stitch = StitchState::Off;
    m_stitchNotice.clear();
    m_stitchTotalHeight = 0;
    m_stitchGaps = 0;
    m_stitchBands = 0;
    m_stitchRegionDevice = QRect();
    update();
    emit stitchAborted();
}

void OverlayWidget::setStitchOverlayHidden(bool hidden) {
    m_stitchOverlayHidden = hidden;
    if (hidden) {
        // 隐藏前把焦点还给页面:遮罩持有焦点时,滚轮会被它吞掉(它已隐藏,但
        // 焦点残留会让下一轮键盘输入落到一个不可见窗口上)。
        clearFocus();
        hide();
        qInfo() << "长截图:遮罩已隐藏(页面可交互,UI 由 HUD 承担)";
    } else {
        show();
        raise();
        qInfo() << "长截图:遮罩已恢复";
    }
}

QRect OverlayWidget::stitchCaptureRect() const {
    return m_stitchRegionDevice.isEmpty() ? selectionPhysical() : m_stitchRegionDevice;
}

QRect OverlayWidget::stitchPanelRect() const {
    return overlay::stitchPanelRectFor(
        m_selection.normalized(), size(),
        QSize(overlay::kStitchPanelWidth, overlay::kStitchPanelHeight),
        overlay::kBarMargin);
}

bool OverlayWidget::stitchPanelContains(const QPoint& pos) const {
    return stitchActive() && !m_stitchOverlayHidden && m_stitchPanelRect.contains(pos);
}

void OverlayWidget::handleStitchPanelClick(const QPoint& pos) {
    if (!stitchPanelContains(pos)) return;
    const QRect rc = m_stitchPanelRect;
    const int bw = rc.width() / overlay::kStitchButtons;
    const int index = qBound(0, (pos.x() - rc.x()) / bw, overlay::kStitchButtons - 1);
    if (index == 0) {
        toggleStitchCapture();
        return;
    }
    abortStitchFromPanel();
}

void OverlayWidget::leaveEvent(QEvent* e) {
    QWidget::leaveEvent(e);
    // 光标离开遮罩(切到别的屏 / 退到任务栏):浮条上不该留着高亮。
    setHoverButton(-1);

    // ---- 多屏:预选必须一起清掉 ----
    //
    // 单屏时鼠标永远不会"离开遮罩"(遮罩就是整屏),所以这条缺陷只在多屏出现:
    // 光标从 A 屏滑到 B 屏,Windows 给 A 屏发 Leave、给 B 屏发 Move。若只清
    // 高亮不清候选,**A 屏上会永远挂着那个虚线框** —— 用户看到两块屏同时"预选",
    // 分不清哪块是真的,而且鼠标已经不在那块屏上了。
    //
    // 用户实测反馈(2026-10-26):"多屏下的智能框选还存在问题"。
    //
    // 只清候选、不动选区:选区可能有已采纳的结果(浮条模式),那是用户的答案。
    smartClearCandidate();
    // 光标已离开本屏:重置悬停锚点,免得迟到的快照结果按旧位置落地
    // (快照本身保留 —— 它是整窗数据,与光标位置无关,回到本屏还能直接用)。
    m_lastHoverPos = QPoint(-1, -1);
    m_hoverStackOffset = 0;
}

void OverlayWidget::resizeEvent(QResizeEvent* e) {
    QWidget::resizeEvent(e);
    // 就绪态面板是算出来的几何,窗口尺寸变了要重算(采集期以 HUD 为准,与遮罩无关)
    if (stitchActive()) {
        m_stitchPanelRect = stitchPanelRect();
        update();
    }
}

void OverlayWidget::updateStitchProgress(int totalHeight, int gaps, int bands,
                                         const QString& reason) {
    m_stitchSampling = false;   // 本拍已回来,允许下一拍投递
    m_stitchTotalHeight = totalHeight;
    m_stitchGaps = gaps;
    m_stitchBands = bands;
    const qreal k = dpr();
    const QString heightText = QStringLiteral("已拼接 %1 px")
        .arg(qRound(totalHeight / (k > 0.01 ? k : 1.0)));
    if (reason == QLatin1String("no-overlap")) {
        // ⚠️ 这里以前一律写「滚动过快」,而真机上用户明明滚得很慢 —— 错的归因比不提示
        //    更糟:用户会照着提示放慢,然后仍然失败,最后认定"这功能坏了"。
        //
        // 真正的原因有三种,提示必须按**可观测的数值**分流:
        //  ① 相邻帧几乎全等(changedPct 很小)→ 跨度直接超过整屏,没有任何重叠可用;
        //  ② 帧间隔异常(远大于采样间隔)→ 采集卡顿,滚动在这一大段里走过去了;
        //  ③ 确实滚得快 → 原本的提示才成立。
        // 判据来自会话层刚记录的那一帧(MarkerFrame),见 capture_session.cpp。
        if (m_stitchLastChangedPct >= 0 && m_stitchLastChangedPct < 2) {
            m_stitchNotice = QStringLiteral(
                "这一屏换了整屏内容(无重叠):单次滚动跨度超过选区高度。"
                "请把选区拉高一些,或改用滚轮小幅滚动");
        } else if (m_stitchLastDtdMs > 1200) {
            m_stitchNotice = QStringLiteral(
                "采集出现卡顿(两帧间隔 %1 ms)。请重试;若反复出现请反馈日志")
                .arg(m_stitchLastDtdMs);
        } else {
            m_stitchNotice = QStringLiteral("滚动过快,有内容漏掉(缺口 %1)").arg(gaps);
        }
    } else if (reason == QLatin1String("backward")) {
        m_stitchNotice = QStringLiteral("已到顶部,无法继续向上拼接");
    } else if (reason == QLatin1String("limit")) {
        m_stitchNotice = QStringLiteral("已达高度上限,点「结束」生成");
    } else if (reason == QLatin1String("duplicate")) {
        // 未滚动:不打扰,保留上一次文案
    } else {
        m_stitchNotice = heightText;
    }
    // 采集期遮罩是隐藏的,文案必须送到 HUD —— 否则用户全程看不到任何进度
    if (m_stitchHud) m_stitchHud->setStatus(m_stitchNotice);
    if (!m_stitchOverlayHidden) update();
}

void OverlayWidget::startStitchSampling() {
    if (!m_stitchTimer) {
        m_stitchTimer = new QTimer(this);
        // 间隔默认取设置项(stitchSampleIntervalMs,默认 150ms);
        // 太快(低于 80ms)在 4K 上会把 CPU 吃满,太慢(高于 1000ms)快速滚动时
        // 相邻帧重叠不足 → 核心判 no-overlap → 长图缺行。
        m_stitchTimer->setInterval(overlay::kStitchSampleIntervalMs);
        // 定时拍:每拍请求一帧。核心按行指纹去重(duplicate 不占预算),
        // 所以"手停了还在拍"不会让长图膨胀,只是几行整数比对。
        connect(m_stitchTimer, &QTimer::timeout, this, [this] {
            if (!stitchCapturing()) return;   // 已结束/已取消:静默停拍
            // 上一拍投出去的请求若还没回来(核心慢),跳过本拍 —— 不要堆请求
            if (m_stitchSampling) return;
            m_stitchSampling = true;
            emit stitchFrameRequested();
        });
    }
    m_stitchSampling = false;
    m_stitchTimer->start();
    qInfo() << "长截图:开始采集,间隔" << m_stitchTimer->interval() << "ms";
}

void OverlayWidget::stopStitchSampling() {
    if (m_stitchTimer) m_stitchTimer->stop();
    m_stitchSampling = false;
}

void OverlayWidget::drawStitchPanel(QPainter& painter) const {
    // 采集期遮罩已隐藏,面板由 HUD 画;这里只负责**就绪态**(「开始」按钮)。
    if (!stitchActive() || m_stitchOverlayHidden) return;
    const ui::ThemeTokens& t = ui::themeTokens();
    const QRect rc = m_stitchPanelRect;

    // 底板与主浮条**同一套**(主题 surface + 用户档位 alpha + 1px border):
    // 长截图就绪态面板与浮条在同一次交互里先后出现,底色/圆角不一致会显得像两个控件。
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(QPen(ui::panelBorder(), 1));
    painter.setBrush(ui::panelPlate(barAlpha()));
    painter.drawRoundedRect(QRectF(rc).adjusted(0.5, 0.5, -0.5, -0.5), 8, 8);
    painter.setRenderHint(QPainter::Antialiasing, false);

    const int count = overlay::kStitchButtons;
    const int bw = rc.width() / count;
    for (int i = 0; i < count; ++i) {
        const QRect btn(rc.x() + i * bw, rc.y(), bw, rc.height());
        // 「开始」= success(推进动作),「取消」= error(丢弃)—— 语义色两套主题都成立。
        painter.setPen((i == 0) ? t.success : t.error);
        const QString label =
            (i == 0) ? QStringLiteral("开始") : QStringLiteral("取消");
        painter.drawText(btn, Qt::AlignCenter, label);
        if (i < count - 1) {
            painter.setPen(ui::withAlpha(t.borderStrong, 170));
            painter.drawLine(btn.topRight() + QPoint(0, 9),
                             btn.bottomRight() - QPoint(0, 9));
        }
    }

    if (!m_stitchNotice.isEmpty()) {
        // 就绪态:文案挂在面板下方。
        // ⚠️ 这段文字**不在面板底板上**,而是直接压在冻结底图上 —— 浅色页面上用
        //    主题前景色(浅色主题=深字)是对的,但深色页面上深字会消失。故按
        //    "是否已有面板底板"区分:有底板用主题正文色,没底板(浮在图上)用白字+描边。
        //    这里面板**总是**画了底板(见上),但文案在底板**外面** → 仍需自保证对比度。
        //    做法:先画深色描边再画白字,任意底图上都读得清(与尺寸提示同一手法)。
        const QRect textRect(rc.x() - 60, rc.bottom() + 6, rc.width() + 120, 20);
        painter.setPen(QColor(0, 0, 0, 160));
        for (const QPoint& d : {QPoint(1, 0), QPoint(-1, 0), QPoint(0, 1), QPoint(0, -1)})
            painter.drawText(textRect.translated(d), Qt::AlignCenter, m_stitchNotice);
        painter.setPen(QColor(0xFF, 0xFF, 0xFF, 235));
        painter.drawText(textRect, Qt::AlignCenter, m_stitchNotice);
    }
}

// ---- 标注态(S3)----

bool OverlayWidget::hasAnnotations() const {
    // 引擎存在且已有至少一条标注(撤销栈非空)
    return m_engine && m_engine->undoStack()->index() > 0;
}

void OverlayWidget::enterAnnotating() {
    if (m_engine) return;
    // 引擎吃**选区图**(物理像素):场景 = 选区**局部**物理像素(原点在选区左上),
    // 故鼠标换算一律走 overlay::toScene —— 别再拿全局 selectionPhysical() 去索引场景。
    const QImage crop = m_frozen.copy(selectionPhysical());
    m_engine = new AnnotationEngine(crop, this);
    m_engine->setTool(m_annoTool);
    m_engine->setColor(m_annoColor);
    m_engine->setStrokeWidth(m_penSize);
    m_engine->setFontSize(m_fontSize);
    m_subbarVisible = true;
    m_toolbarRect = toolbarRect();   // 先定浮条位置
    m_subbarRect = subbarRect();     // 二级条几何依赖浮条(文档 §16.1:叠在其上方)
    // 二级条换成**共享控件**(§17.3 A):与编辑器同一个 AnnotationToolbar,
    // 工具/颜色/粗细/字号的图标与选中态逻辑只此一份。遮罩上 QLineEdit 内联输入
    // 已是先例,子控件在遮罩窗口上工作正常。透明背景 → 底板仍由 paintEvent 画,
    // 视觉与主浮条一致(同一 barAlpha 三档)。
    if (!m_subbar) {
        m_subbar = new AnnotationToolbar(this);
        m_subbar->setAttribute(Qt::WA_TranslucentBackground);
        m_subbar->setAttribute(Qt::WA_NoMousePropagation);   // 事件别漏给遮罩
        m_subbar->setOverlayMode(true);                       // 无手型(遮罩无画布可拖)
        m_subbar->setGeometry(m_subbarRect);
        m_subbar->show();
        // 控件点按钮 → 引擎与浮条成员同步(取色器回退等仍走 setAnnoTool)
        connect(m_subbar, &AnnotationToolbar::toolChanged, this,
                [this](EditorTool tool) { setAnnoTool(tool); });
        connect(m_subbar, &AnnotationToolbar::colorChanged, this, [this](const QColor& c) {
            m_annoColor = c;
            saveAnnotationPrefs();   // 改了即记(与 cycleBarAlpha 同一口吻)
            if (m_engine) m_engine->setColor(c);
            update();
        });
        connect(m_subbar, &AnnotationToolbar::strokeWidthChanged, this, [this](int w) {
            m_penSize = w;
            saveAnnotationPrefs();   // 改了即记
            if (m_engine) m_engine->setStrokeWidth(w);
            update();
        });
        connect(m_subbar, &AnnotationToolbar::fontSizeChanged, this, [this](int px) {
            m_fontSize = px;
            saveAnnotationPrefs();   // 改了即记
            if (m_engine) m_engine->setFontSize(px);
            update();
        });
        // 控件初值 = 浮条成员(用户可能先点过主浮条的颜色再进标注态)
        m_subbar->setEngine(m_engine);
    }
    setCursor(crosshairCursor(palette().color(QPalette::Window).lightness() < 128, dpr()));
    update();
}

void OverlayWidget::exitAnnotating() {
    if (!m_engine) return;
    cancelInlineText();              // 退出标注态,未确认的文字一并丢弃
    m_engine->deleteLater();
    m_engine = nullptr;
    if (m_subbar) { m_subbar->hide(); m_subbar->deleteLater(); }   // 共享控件随标注态销毁
    m_subbarVisible = false;
    m_subbarRect = QRect();
    setCursor(Qt::CrossCursor);          // 回到框选语义的十字
    update();
}

// ---- 文字工具:宿主内联输入(浮条没有 QGraphicsView,引擎的文字图元收不到键盘)----

void OverlayWidget::beginInlineText(const QPoint& widgetPos) {
    if (!m_engine) return;
    cancelInlineText();   // 上一处未确认:丢弃(等价于换位置重开)
    m_textAnchor = widgetPos;
    auto* edit = new QLineEdit(this);
    m_textEdit = edit;
    edit->setFrame(false);
    edit->setPlaceholderText(QStringLiteral("输入文字,Enter 确认"));
    QFont f = edit->font();
    // 字号档位是**物理像素**(场景单位),控件上按逻辑像素显示才对得上落字效果
    f.setPixelSize(qBound(10, qRound(m_fontSize / dpr()), 96));
    edit->setFont(f);
    // 输入框跟随主题:底板 = 主题 surface(与浮条同一块面),描边 = accent(聚焦态),
    // 文字色 = 当前标注色(用户正在选的颜色就是输入内容的颜色,所见即所得)。
    // ⚠️ 原来是写死的深色 rgba(38,39,46,235):浅色主题下突然出现一块深色输入框。
    const ui::ThemeTokens& t = ui::themeTokens();
    edit->setStyleSheet(QStringLiteral("QLineEdit{background:rgba(%1,%2,%3,235);"
                                       "color:%4;border:1px solid %5;"
                                       "border-radius:3px;padding:2px 4px;"
                                       "selection-background-color:%5;selection-color:%6;}")
                            .arg(t.surface.red()).arg(t.surface.green()).arg(t.surface.blue())
                            .arg(m_annoColor.name(), t.accent.name(), t.accentText.name()));
    const int w = qBound(160, 12 * f.pixelSize(), 420);
    edit->setFixedWidth(w);
    edit->move(qBound(0, widgetPos.x(), qMax(0, width() - w)),
               qBound(0, widgetPos.y(), qMax(0, height() - 34)));
    edit->installEventFilter(this);
    setCursor(Qt::IBeamCursor);   // 输入期间整体保持竖线(含框外),与文本框连成一体
    connect(edit, &QLineEdit::returnPressed, this, [this] { commitInlineText(); });
    edit->show();
    edit->setFocus();
    update();
}

void OverlayWidget::commitInlineText() {
    if (!m_textEdit) return;
    QLineEdit* edit = m_textEdit;
    m_textEdit = nullptr;            // 先摘指针:防 FocusOut/returnPressed 重入
    const QString text = edit->text();
    edit->removeEventFilter(this);
    edit->hide();
    edit->deleteLater();
    if (m_engine && !text.trimmed().isEmpty()) {
        m_engine->addText(text,
                          overlay::toScene(m_textAnchor, m_selection.normalized(), dpr()),
                          m_annoColor, m_fontSize);
    }
    if (m_engine) setCursor(toolCursor(m_engine->tool()));   // 回到工具光标(文字工具=竖线)
    update();
}

void OverlayWidget::cancelInlineText() {
    if (!m_textEdit) return;
    QLineEdit* edit = m_textEdit;
    m_textEdit = nullptr;
    edit->removeEventFilter(this);
    edit->hide();
    edit->deleteLater();
    if (m_engine) setCursor(toolCursor(m_engine->tool()));
    update();
}

bool OverlayWidget::eventFilter(QObject* watched, QEvent* event) {
    if (watched == m_textEdit) {
        if (event->type() == QEvent::KeyPress) {
            auto* ke = static_cast<QKeyEvent*>(event);
            if (ke->key() == Qt::Key_Escape) {
                cancelInlineText();
                return true;   // Esc 只收掉这段文字,不结束整个截图会话
            }
        } else if (event->type() == QEvent::FocusOut) {
            commitInlineText();
        }
    }
    return QWidget::eventFilter(watched, event);
}

QRect OverlayWidget::subbarRect() const {
    // 叠在浮条上方;顶部放不下改到下方,并夹在窗口内(见 overlay::subbarRectFor)
    return overlay::subbarRectFor(m_toolbarRect,
                                  QSize(overlay::kSubbarWidth, overlay::kSubbarHeight),
                                  overlay::kBarGap, size());
}

bool OverlayWidget::subbarContains(const QPoint& pos) const {
    return m_subbarVisible && m_subbarRect.contains(pos);
}

bool OverlayWidget::subbarWidgetContains(const QPoint& pos) const {
    // 控件的真实边界(它有自己的内边距/按钮),比 m_subbarRect 更精确;
    // 控件不在(未进标注态)时退回几何判断,选区微调的拖拽不受影响。
    return m_subbar ? m_subbar->geometry().contains(pos) : subbarContains(pos);
}

QRect OverlayWidget::annotationSceneRect() const {
    return overlay::annotationSceneRect(m_selection.normalized(), dpr());
}

void OverlayWidget::setBarAlpha(int alpha) {
    // 只接受三档:设置校验已限定,这里再夹一次防越界值直接进来
    m_barAlpha = (alpha == kBarAlphaSolid || alpha == kBarAlphaMinimal) ? alpha : kBarAlphaHalf;
    update();
}

void OverlayWidget::cycleBarAlpha() {
    // 半透 → 极简 → 不透明 → 半透(默认档居中,两个方向都只需一次点击)
    const int next = m_barAlpha == kBarAlphaHalf      ? kBarAlphaMinimal
                     : m_barAlpha == kBarAlphaMinimal ? kBarAlphaSolid
                                                      : kBarAlphaHalf;
    setBarAlpha(next);
    // 持久化:同类工具的"记住上次选择"语义(贴图不透明度也是设置项)
    CoreBridge::instance().call("save_settings",
                                {{"captureBarAlpha", static_cast<int>(next)}});
}

void OverlayWidget::applyAnnotationPrefs(const QJsonObject& data) {
    // 容错优先:设置里可能是旧版本写的值、或手工改坏的值。这里**只取值、不抛错** ——
    // 一个坏值不该让用户无法截图。档位不合法就退回当前值(而 core 的 validate
    // 会把写入口挡住,所以真出现非法值说明是配置文件被手改过)。
    const QString color = data.value("annotationColor").toString();
    const QColor parsed(color);
    if (parsed.isValid()) m_annoColor = parsed;

    const int pen = data.value("annotationPenSize").toInt(m_penSize);
    if (strokeSizes().contains(pen)) m_penSize = pen;

    const int font = data.value("annotationFontSize").toInt(m_fontSize);
    if (textFontSizes().contains(font)) m_fontSize = font;
}

void OverlayWidget::saveAnnotationPrefs() {
    // 与 cycleBarAlpha 同一手法:单字段 save_settings(核心是深合并,
    // 只传要改的键,不会把其余设置清零 —— 见 core 的 merge_settings)。
    // ⚠️ 必须一次传**三个键**:颜色/粗细/字号的 UI 是三个互斥组,但语义上
    //    总是一起变化(用户换笔色时粗细往往也刚调过),分开传会多写两次盘。
    CoreBridge::instance().call("save_settings",
                                {{"annotationColor", m_annoColor.name()},
                                 {"annotationPenSize", m_penSize},
                                 {"annotationFontSize", m_fontSize}});
}

QString OverlayWidget::barAlphaTip() const {
    if (m_barAlpha >= kBarAlphaSolid) return QStringLiteral("底板不透明(点按切换)");
    if (m_barAlpha <= kBarAlphaMinimal) return QStringLiteral("底板极简(尽量不挡原图)");
    return QStringLiteral("底板半透(点按切换)");
}
void OverlayWidget::setAnnoTool(EditorTool tool) {
    if (!m_engine) return;
    m_annoTool = tool;
    m_engine->setTool(tool);          // 内部会先把进行中的文字图元烘焙掉
    m_engine->setColor(m_annoColor);
    m_engine->setStrokeWidth(m_penSize);
    m_engine->setFontSize(m_fontSize);
    setCursor(toolCursor(tool));      // 切工具立刻换光标
    update();
}

void OverlayWidget::drawSubbar(QPainter& painter) const {
    if (!m_subbarVisible || m_subbarRect.isNull()) return;
    // ⚠️ 只画**底板**。条目(工具/颜色/粗细/字号/撤销重做)已换成共享控件
    //    AnnotationToolbar(§17.3 A),不再自绘 —— 自绘版的"绘制与命中测试各写
    //    一份"是反复错位的来源。控件本体带透明背景,底板由这里统一画,
    //    视觉随主浮条(barAlpha 三档 + 主题 surface)。
    //
    // ⚠️ 底板颜色**必须与主浮条同源**:控件里的图标描边取的是 QPalette 的
    //    ButtonText(见 tool_icons.cpp iconInkFor),即**跟随主题**;底板若还写死
    //    深色,浅色主题下就是"浅底 + 深字"以外的错配 —— 深底配深图标,整条看不清。
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(QPen(ui::panelBorder(), 1));
    painter.setBrush(ui::panelPlate(barAlpha()));
    painter.drawRoundedRect(QRectF(m_subbarRect).adjusted(0.5, 0.5, -0.5, -0.5), 8, 8);
    painter.setRenderHint(QPainter::Antialiasing, false);
}

void OverlayWidget::bakeSaveDialog(const QImage& image) {
    // 格式(PNG/JPEG/WebP)与白底、质量等细节统一交给 image_save,
    // 详见该头文件开头的三条规则。
    const QString base = QStringLiteral("Nextboard-%1").arg(
        QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")));
    QString error;
    const QString saved = image_save::saveImageWithDialog(this, image, base, &error);
    if (saved.isEmpty() && !error.isEmpty())
        QMessageBox::warning(this, QStringLiteral("另存为"), error);
}

} // namespace nb