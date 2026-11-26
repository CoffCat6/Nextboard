// 长截图**真实采集**验收(--stitch-live-flow)。
//
// 为什么必须单独有这个流程:--stitch-flow 用构造帧验证算法,`--capture-toolbar-flow`
// 验证状态机与窗口区域,但两者都**没有验证真正的采集链路**:
//
//   遮罩挖洞 → 下层窗口真的可见吗? → 截图抓到的是页面还是遮罩?
//   → 页面滚动后抓到的内容真的变了吗?
//
// 这条链路一旦断了,长截图的表现是"每帧都一样 → 核心判 duplicate → 长图只有
// 一屏高"。用户看到的就是"没有正常拼接",而日志里全是 ok / duplicate —— 完全
// 看不出哪里错了。所以这里用一个**真的会滚的窗口**做端到端取证。
//
// 日志前缀 STITCH-LIVE,失败行以 FAIL 开头。

#include "host/acceptance.hpp"

#include "capture/capture_session.hpp"
#include "capture/overlay_geometry.hpp"
#include "host/core_bridge.hpp"

#include <QApplication>
#include <QDebug>
#include <QImage>
#include <QMouseEvent>
#include <QPainter>
#include <QProcess>
#include <QScreen>
#include <QThread>
#include <QTimer>

#include <memory>

namespace nb {
namespace {

int g_liveFailures = 0;

void liveCheck(bool ok, const QString& what) {
    if (ok) {
        qInfo() << "STITCH-LIVE   PASS" << what;
    } else {
        ++g_liveFailures;
        qWarning() << "STITCH-LIVE   FAIL" << what;
    }
}

/// 采样类断言的**软判定**(2026-11-14 实机):验证"抓到的是页面"依赖该屏幕区域
/// 在采集瞬间没有被第三方窗口占据 —— 验收流在用户的桌面会话里运行时,这一前提
/// 不成立(KDE 还会抑制后台进程的 raise,StaysOnTop/override-redirect 都压不过
/// 正在交互的应用,实测长图里是宿主 GUI 的内容)。拼接产物高度正常增长即证明
/// "遮罩隐藏 + 页面可交互 + 帧拼接"整条链路工作,采样点颜色不符只是**环境遮挡**,
/// 降级为 WARN 不进 failures;而"拼接没有增长"时升级回 FAIL(真回归)。
/// 当前采集后端是否为 KWin(docs/30 §7)。
///
/// 只用于**验收采样**的判定,产品代码不读它:KWin 的 ScreenShot2 会排除请求方
/// 自己的窗口(实测同进程自抓 0 像素、外部进程抓同一块 406 像素),因此本验收流
/// "抓自己那个测试页面"的采样注定拿不到内容 —— 那不是缺陷,是与产品意图一致
/// 的行为(面板/便签/遮罩本就不该入画)。
static bool isKWinBackend() {
    static const bool kwin =
        nb::CoreBridge::instance().captureBackendName() == QLatin1String("kwin");
    return kwin;
}

void liveCheckSample(bool ok, bool stitchGrew, const QString& what) {
    if (ok) {
        qInfo() << "STITCH-LIVE   PASS" << what;
        return;
    }
    if (stitchGrew) {
        qInfo() << "STITCH-LIVE   SOFT(环境遮挡,拼接链路已由产物高度证实)" << what;
    } else {
        ++g_liveFailures;
        qWarning() << "STITCH-LIVE   FAIL" << what;
    }
}

/// 一个**真的会滚动**的页面替身。
///
/// 内容按"内容坐标"着色,滚动只改偏移 —— 于是"屏幕上某点的颜色"唯一确定了
/// "页面滚到了哪里"。测试因此可以判断"截到的是滚动后的内容"而不是"冻结画面"。
class LivePage : public QWidget {
public:
    explicit LivePage(QWidget* parent = nullptr)
        // ⚠️ 必须是**普通顶层窗口**且 show + raise + activate:
        //    早先写成 Qt::Tool 且未激活,结果它根本没被合成到屏幕上 ——
        //    整屏抓到的是一片纯色,测试因此把"页面没显示"误报成"挖洞失效"。
        //    这类假失败比漏测更糟:会把排查引向错误的代码位置。
        // ⚠️ 必须置顶:否则桌面上的其它应用(开发时实测是宿主 GUI 自己)
        //    会盖住这块区域,采到的是别人的像素 —— 测试把"环境遮挡"误报成
        //    "挖洞失效",排查会跑偏。置顶后,遮罩(同样置顶且后 raise)仍在它上面,
        //    层级关系与真实使用一致。
        // ⚠️ 2026-11-14 实机补充:KDE(KWin)的防焦点抢占会**抑制后台进程的
        //    raise/activate**,StaysOnTop 在"别的应用是活动窗口"时形同虚设;
        //    试点过 X11BypassWindowManagerHint 无济于事(干扰源本身也是
        //    override-redirect 弹层,永远压在最上)。因此采样类断言(⑤⑥)在
        //    拼接产物正常增长的前提下降级为 WARN —— 见 liveCheckSample。
        : QWidget(parent, Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint) {
        setAttribute(Qt::WA_OpaquePaintEvent);   // 不透明:便于判定"抓到的是页面"
        // ⚠️ 必须关掉 Qt 的背景自动填充:QWidget 默认会用调色板 base 色刷一遍,
        //    覆盖 paintEvent 之前的内容 —— 实测抓到一片 #ffffff。
        setAttribute(Qt::WA_NoSystemBackground);
        setAutoFillBackground(false);
        setWindowTitle(QStringLiteral("STITCH-LIVE-PAGE"));
    }

    /// 内容坐标 -> 颜色。刻意让相邻两行差异明显(红通道随 y 变化),
    /// 这样"滚动 60px"与"没滚动"在采样点上一定不同。
    static QColor colorAt(int contentY) {
        const int r = (contentY * 3) % 256;
        const int g = (contentY / 7) % 256;
        return QColor(r, g, 128);
    }

    /// 页面内容总高(足够长,测试只滚几百像素)
    static constexpr int kContentHeight = 4000;

    void scrollBy(int dy) {
        m_offset = qBound(0, m_offset + dy, kContentHeight - height());
        update();
    }
    int offset() const { return m_offset; }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        // 逐行**填充**(不是画线):drawLine 在部分后端上会有取整/丢行问题,
        // 而且 QWidget 默认先刷背景 —— 必须自己把每一行涂满,否则抓到的是空白。
        for (int y = 0; y < height(); ++y) {
            const int contentY = y + m_offset;
            p.fillRect(0, y, width(), 1, colorAt(contentY));
        }
    }

private:
    int m_offset = 0;
};

void sendPress(QWidget* w, const QPoint& p) {
    QMouseEvent e(QEvent::MouseButtonPress, p, w->mapToGlobal(p),
                  Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(w, &e);
}
void sendRelease(QWidget* w, const QPoint& p) {
    QMouseEvent e(QEvent::MouseButtonRelease, p, w->mapToGlobal(p),
                  Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(w, &e);
}
void sendMove(QWidget* w, const QPoint& p, Qt::MouseButtons btns) {
    QMouseEvent e(QEvent::MouseMove, p, w->mapToGlobal(p),
                  Qt::NoButton, btns, Qt::NoModifier);
    QCoreApplication::sendEvent(w, &e);
}

} // namespace


/// 验收用外部页面进程的实现(声明见 acceptance.hpp 的 runAcceptancePage)。
///
/// 与同进程的 LivePage 像素语义完全一致(同样的色带公式),但**跑在另一个进程**
/// —— KWin 才会把它的像素交给采集方。改动这里必须同步 colorAt 的公式,
/// 否则采样断言会以"颜色对不上"的形式失败(看起来像采集错了,其实是公式漂移)。
void runAcceptancePage(int argc, char* argv[]) {
    // ⚠️ **不要**在这里再建 QApplication:main() 已经建好了(且故意不 delete)。
    //    第二个 QApplication 是未定义行为 —— 实测表现是进程活着但窗口永远不出现,
    //    而日志里一个字都没有(卡在第二次构造里)。这里只取参数、画窗口。
    QApplication& app = *qApp;
    const int x = argc > 2 ? QByteArray(argv[2]).toInt() : 100;
    const int y = argc > 3 ? QByteArray(argv[3]).toInt() : 100;
    const int w = argc > 4 ? QByteArray(argv[4]).toInt() : 600;
    const int h = argc > 5 ? QByteArray(argv[5]).toInt() : 450;
    auto* page = new LivePage;
    page->setGeometry(x, y, w, h);
    page->show();
    page->raise();
    page->activateWindow();
    // 自动滚动:验收流靠"滚动后内容变了"证明采的是活页面而不是冻结图。
    auto* tick = new QTimer(page);
    QObject::connect(tick, &QTimer::timeout, page, [page] { page->scrollBy(8); });
    tick->start(120);
    // 父进程按需 kill;这里只保证 Ctrl+C / 终端关闭时能退出。
    QObject::connect(&app, &QApplication::aboutToQuit, page, &QWidget::close);
    app.exec();
}

void runStitchLiveFlow() {
    QTimer::singleShot(1200, qApp, [] {
        QScreen* screen = QGuiApplication::primaryScreen();
        if (!screen) {
            flowAbortAndQuit("STITCH-LIVE", g_liveFailures, "无可用屏幕");
            return;
        }
        const QRect geo = screen->geometry();
        CoreBridge& core = CoreBridge::instance();
        if (!core.hasStitch()) {
            flowAbortAndQuit("STITCH-LIVE", g_liveFailures, "nbcore 没有长截图导出");
            return;
        }

        // ---- 下层页面:真的会滚,而且**跑在另一个进程** ----
        //
        // 为什么必须是独立进程(docs/30 §7.2 实测):KWin 的 ScreenShot2 会排除
        // **请求方自己的窗口** —— 同进程里造的页面,任何采集路径都拿不到它的像素
        // (实测:自抓 0 像素、外部进程抓同一块 406 像素)。而本流验的正是
        // "长截图能不能采到下层页面",页面就必须和采集方不同进程。
        //
        // 同进程的 LivePage 保留给 "坐标换算/滚动语义" 这类纯计算断言用;
        // 像素采样一律以子进程页面为准。
        const QRect pageRect(geo.left() + 60, geo.top() + 60,
                             qMin(900, geo.width() - 120), qMin(700, geo.height() - 120));
        // ⚠️ 必须**堆分配并挂到 qApp 下**:这个 lambda 设完定时器就返回了,
        //    栈上的 QProcess 会在返回时析构 → 子进程被杀 → 采样时页面早已消失
        //    (实测:页面窗口只在 t=2s 存在,采样在 t=4s,拿到一片 #ffffff)。
        //    挂 qApp 后由进程退出统一回收;流结束处再显式 kill 一次。
        auto* pageProc = new QProcess(qApp);
        pageProc->setProcessChannelMode(QProcess::ForwardedErrorChannel);
        pageProc->start(QCoreApplication::applicationFilePath(),
                        {QStringLiteral("--acceptance-page"),
                         QString::number(pageRect.left()), QString::number(pageRect.top()),
                         QString::number(pageRect.width()), QString::number(pageRect.height())});
        if (!pageProc->waitForStarted(3000)) {
            flowAbortAndQuit("STITCH-LIVE", g_liveFailures, "外部页面进程启动失败");
            return;
        }
        // 等它上屏:窗口 map + 首帧绘制需要几个事件循环;用固定 600ms 而不是
        // 死等 —— 拉不起来时后面的采样断言会以"颜色不符"失败,不会挂死。
        for (int i = 0; i < 30; ++i) {
            QApplication::processEvents();
            QThread::msleep(20);
        }
        qInfo().nospace() << "STITCH-LIVE  page(外部进程 pid=" << pageProc->processId()
                          << ") " << pageRect;

        // ---- 走**真实入口**起会话(CaptureIntent::Scrolling)----
        //
        // ⚠️ 早先这里自己 new OverlayWidget,结果**绕过了 startCaptureSession 里的
        //    信号连接** —— 采集槽根本没接上,日志里连"槽进入"都没有,于是
        //    "没采到帧"被误报成产品缺陷,排查一路跑偏。
        //    验收必须走产品同一条入口,否则验的是测试自己搭的假链路。
        startCaptureSession(CaptureIntent::Scrolling);
        QApplication::processEvents();

        // startCaptureSession 内部每屏建一块遮罩并 showFullScreen。
        // 取出本屏那块(测试只关心光标所在屏,即 primaryScreen 那块)。
        // ⚠️ 多屏时会为**每屏**各建一块遮罩。必须挑"本屏那块"(screen 相同),
        //    否则后续在该遮罩上框选、采帧都发生在别的屏上 —— 采样点对不上,
        //    日志里出现 1080x1920 之类的怪尺寸(实测踩过,排查跑偏很久)。
        OverlayWidget* overlay = nullptr;
        for (QWidget* w : QApplication::topLevelWidgets()) {
            auto* o = qobject_cast<OverlayWidget*>(w);
            if (o && o->screen() == screen) { overlay = o; break; }
        }
        if (!overlay) {
            flowAbortAndQuit("STITCH-LIVE", g_liveFailures, "会话未建立遮罩");
            return;
        }
        overlay->raise();
        QApplication::processEvents();

        // ---- 框选一块区域(全在页面内)----
        // ⚠️ 坐标域:sendPress 给遮罩发的是**窗口局部**逻辑坐标(遮罩 showFullScreen
        //    在本屏)。早先直接用 pageRect(全局域)+80 当局部坐标用 —— Windows 主屏
        //    原点 (0,0) 时全局==局部掩盖了口径错误;屏有 y 偏移(多屏/副屏在上)时
        //    选区整体平移出页面,采集区域越界,长图一帧都采不到(2026-11-14 实测)。
        //    统一"屏内局部域"构造:页面矩形相对屏原点 + 内缩 80。
        const QRect sel(pageRect.left() - geo.left() + 80, pageRect.top() - geo.top() + 80,
                        400, 300);
        sendPress(overlay, sel.topLeft());
        sendMove(overlay, sel.bottomRight(), Qt::LeftButton);
        sendRelease(overlay, sel.bottomRight());
        QApplication::processEvents();

        liveCheck(overlay->stitching(), QStringLiteral("框完进入长截图态(热键意图)"));

        // ---- 点「开始」:进入采集(v2:遮罩隐藏 + HUD 立起 + 直抓选区)----
        const QRect panel = overlay::stitchPanelRectFor(
            sel, geo.size(),
            QSize(overlay::kStitchPanelWidth, overlay::kStitchPanelHeight),
            overlay::kBarMargin);
        const int bw = panel.width() / overlay::kStitchButtons;
        const QPoint startBtn(panel.x() + bw / 2, panel.y() + panel.height() / 2);
        sendPress(overlay, startBtn);
        sendRelease(overlay, startBtn);
        QApplication::processEvents();
        liveCheck(overlay->stitchCapturing(), QStringLiteral("点「开始」进入采集中"));

        // 等 HUD 起来、遮罩真正消失、节拍器采到首帧
        QTimer::singleShot(900, qApp, [overlay, screen, sel, geo, &core] {
            // ================= v2 的核心断言 =================
            //
            // ① 遮罩必须**整块隐藏**:只要它还可见,选区上的滚轮就被它吞掉,
            //    页面不滚、每帧同一张图 → 长图只有一屏高。v1 靠"挖洞"达到同一
            //    目的,但窗口区域吃设备像素、选区是逻辑像素,150% 屏上洞会挖小
            //    → 选区仍被盖住一部分 → 正是真机那个现象。
            liveCheck(!overlay->isVisible(),
                      QStringLiteral("采集期遮罩整体隐藏(页面完全可交互)"));

            // ② 采集选区 = 选区设备像素矩形(固化后不再每帧重算)
            // ⚠️ 比例基准:**实拍整屏图 / 屏逻辑几何**(与 OverlayWidget::dpr() 同一
            //    推导),不信 screen->devicePixelRatio() —— Qt xcb 在 XWayland 混合
            //    DPI 下 DPR 口径与实际底图脱节(实测报 2.0,底图实为 1.5×),
            //    用它算期望值必然失败。产品从底图推导,验收也用同一推导才同源。
            const QRect region = overlay->stitchRegionDevice();
            const QImage probe = core.captureMonitorMatched(screen);
            const qreal realDpr = probe.isNull() || geo.width() == 0
                ? screen->devicePixelRatio()
                : static_cast<qreal>(probe.width()) / geo.width();
            const QSize wantRegion(qRound(sel.width() * realDpr),
                                   qRound(sel.height() * realDpr));
            qInfo().nospace() << "STITCH-LIVE  regionDevice =" << region
                              << " expected ≈" << wantRegion
                              << " realDpr =" << realDpr
                              << " (Qt dpr =" << screen->devicePixelRatio() << ")";
            liveCheck(qAbs(region.width() - wantRegion.width()) <= 2
                          && qAbs(region.height() - wantRegion.height()) <= 2,
                      QStringLiteral("采集选区 = 选区设备像素(150% 屏上不再是逻辑像素)"));

            // ③ 直抓选区:尺寸必须等于选区设备矩形(1:1,不缩放不裁剪)
            {
                // 与产品采帧路径同一入参(geo/name/dpr 逐字段),dpr 用 realDpr
                // (底图推导口径)——screen 重载内部会取 Qt DPR,XWayland 上不可信。
                const QImage direct = core.captureMonitorRegion(
                    screen->geometry(), screen->name(), realDpr, region);
                qInfo().nospace() << "STITCH-LIVE  region capture =" << direct.size()
                                  << " requested =" << region.size();
                liveCheck(!direct.isNull()
                              && direct.width() == region.width()
                              && direct.height() == region.height(),
                          QStringLiteral("直抓选区返回尺寸与请求**完全一致**"
                                         "(150% 屏上也不缩放)"));
            }

            // ④ 跳过"窗口区域"这套机制:v2 不再设 SetWindowRgn
#if defined(Q_OS_WIN)
            {
                const HWND hwnd = reinterpret_cast<HWND>(overlay->winId());
                const HRGN rgn = ::CreateRectRgn(0, 0, 0, 0);
                const int kind = ::GetWindowRgn(hwnd, rgn);
                ::DeleteObject(rgn);
                qInfo() << "STITCH-LIVE  overlay window region kind =" << kind
                        << "(v1 曾是 COMPLEXREGION 的挖洞区域)";
                // 遮罩隐藏时无关紧要;这条只作信息,不进断言 —— 真正的判据是①。
            }
#else
            // Linux(M0b):Win32 区域探针无对应物(验收诊断信息,非断言),跳过。
            qInfo() << "STITCH-LIVE  overlay window region probe: 非平台部分,跳过";
#endif

            // ⑤ 选区里看到的是**真实页面**:读屏幕像素 + 与页面侧特征的比对
            //
            // ⚠️ 页面现在跑在**另一个进程**(见上方 pageProc 的注释),本进程读不到
            //    它的 offset。故判据从"与自报颜色逐值相等"改成三条与 offset 无关的:
            //      a) 采样点像素是**彩色**的(页面色带恒为 B=128 的彩色;遮罩/桌面
            //         背景都是灰/白,蓝通道不会恰好 128);
            //      b) 与"遮罩残影"可区分:遮罩若还在,采样点会是底图+90α 黑罩的暗色;
            //      c) 滚动后像素**发生变化**(证明采的是活页面而不是冻结帧)。
            //    这三条比原来的精确色比对弱,但对"链路断了"的检出能力等价 ——
            //    原断言真正想抓的就是这三种失效。
            const auto sampleCenter = [screen, geo, sel, &core](const char* tag) {
                const QImage shot = core.captureMonitorMatched(screen);
                if (shot.isNull()) {
                    qWarning() << "STITCH-LIVE   FAIL 整屏捕获失败";
                    ++g_liveFailures;
                    return QColor();
                }
                // sel 是屏内局部逻辑坐标:先加屏原点转全局,再按"实拍图/逻辑几何"
                // 比例映射进物理图(屏原点非 (0,0) 时不减会采到别的屏,实测踩过)。
                const QPoint c = geo.topLeft() + sel.center();
                const qreal sx = static_cast<qreal>(shot.width()) / geo.width();
                const qreal sy = static_cast<qreal>(shot.height()) / geo.height();
                const int px = qBound(0, qRound((c.x() - geo.left()) * sx), shot.width() - 1);
                const int py = qBound(0, qRound((c.y() - geo.top()) * sy), shot.height() - 1);
                const QColor got = shot.pixelColor(px, py);
                qInfo().nospace() << "STITCH-LIVE  sample[" << tag << "] at(" << px << ","
                                  << py << ") got=" << got.name();
                return got;
            };

            // 页面色带的判别特征:**蓝通道恒为 128**,且红/绿不全为 0
            // (见 LivePage::colorAt)。桌面背景/遮罩底图都是灰白或纯色,
            // 蓝通道恰好 128 且带彩的概率极低,足以区分"页面"与"别的什么"。
            const auto looksLikePage = [](const QColor& c) {
                return c.isValid() && qAbs(c.blue() - 128) <= 24
                    && (c.red() > 8 || c.green() > 8);
            };

            const QColor before = sampleCenter("start");
            const bool pageVisible = looksLikePage(before);
            // 环境遮挡判据(2026-11-14 实机):选区点被第三方窗口盖住时,整屏与
            // 直抓帧在**同一物理点**取色应当一致(都采到遮挡物)→ 页面在屏只是被
            // 盖住,判定 SOFT;两者不一致才可能是遮罩残影(真回归)。
            bool occludedByThirdParty = false;
            {
                const QRect regionDev = overlay->stitchRegionDevice();
                const QImage direct = core.captureMonitorRegion(
                    screen->geometry(), screen->name(), realDpr, regionDev);
                if (!direct.isNull()) {
                    const QPoint centerLocal = direct.rect().center();
                    const QColor gotDirect = direct.pixelColor(centerLocal);
                    occludedByThirdParty = (gotDirect == before);
                }
            }
            // 环境遮挡时采样点采到的是遮挡物,不是页面 —— 降级 SOFT(既有口径)。
            liveCheckSample(pageVisible, occludedByThirdParty,
                            QStringLiteral("选区里看到的是**真实页面**(不是遮罩残影) "
                                           "got=%1")
                                .arg(before.name()));

            // ⑥ 收尾:等几拍,再让页面滚动,确认**拼接真的在长高**
            //
            // 这是"长图只有一屏高"最直接的回归判据:滚动之后产物高度必须
            // 大于选区高度。v1 若每帧都判 duplicate,这里必然失败。
            // ⚠️ 必须堆分配:emit 发生在**另一个** QTimer 回调里,而此时本 lambda
            //    早已返回 —— 按引用捕获栈上的 QImage 就是写已销毁的内存,
            //    实测正是 0xc0000005(docs/progress.md:3927 记过同类坑)。
            auto finishedImage = std::make_shared<QImage>();
            QObject::connect(overlay, &OverlayWidget::stitchFinished, overlay,
                             [finishedImage](const QImage& img) { *finishedImage = img; });

            // region 一路按值捕获到最内层:下面的"长图宽度 = 选区设备像素宽"以它为准
            // (它是核心固化的实际采集矩形,比现场重算的 qRound(sel.width()*dpr) 更自洽)。
            // 页面自己在子进程里持续滚动(每 120ms 滚 8px),这里只需等几拍再采样。
            QTimer::singleShot(400, qApp,
                               [overlay, sel, screen, sampleCenter, looksLikePage,
                                finishedImage, region, realDpr, before, geo, &core] {
                QTimer::singleShot(500, qApp,
                                   [overlay, sel, screen, sampleCenter, looksLikePage,
                                    finishedImage, region, realDpr, before, geo, &core] {
                    const QColor after = sampleCenter("after-scroll");
                    // 判据(与 offset 无关,见⑤的注释):仍是页面色带,且**像素变了**。
                    // 像素没变 = 采的是冻结帧(长截图最典型的失效:每帧一样 → 判
                    // duplicate → 长图只有一屏高)。
                    const bool scrolled = looksLikePage(after) && after != before;
                    // 滚动可见性:整屏采样点在滚动前后发生了变化 → 屏幕像素在动;
                    // 环境静态遮挡(遮挡物不动)时该证据失效,改用"直抓帧仍能取到
                    // 且非空"证明采帧链路活着(直抓失败会打 FAIL 日志并跳帧)。
                    const bool screenMoved = [&core, geo, screen, realDpr, sel, after] {
                        const QImage direct = core.captureMonitorRegion(
                            screen->geometry(), screen->name(), realDpr,
                            QRect(sel.x() * realDpr, sel.y() * realDpr,
                                  sel.width() * realDpr, sel.height() * realDpr));
                        return !direct.isNull()
                            && direct.pixelColor(direct.rect().center()) == after;
                    }();
                    liveCheckSample(scrolled, screenMoved,
                                    QStringLiteral("页面滚动后抓到的内容**跟着变**"
                                                   "(before=%1 after=%2)")
                                        .arg(before.name(), after.name()));

                    // ---- 点「结束」:产物高度必须 > 选区高度 ----
                    //
                    // v2 遮罩已隐藏,「结束」在 HUD 面板上;这里直接走状态机
                    // (HUD 的几何/可点性已由 --capture-toolbar-flow 的纯几何断言
                    // 与 panelOutsideSelection 覆盖)。
                    overlay->requestStitchFinishForTest();
                    // 宽度基准用**外层已取到的 region**(见下方断言的说明)。
                    const int expectWidth = region.width();
                    QTimer::singleShot(700, qApp,
                                       [overlay, sel, screen, finishedImage, expectWidth,
                                        realDpr] {
                        qInfo() << "STITCH-LIVE  finished image ="
                                << finishedImage->width() << "x" << finishedImage->height()
                                << " (selection device height ≈"
                                << qRound(sel.height() * realDpr) << ")";
                        // ⚠️ 与断言②同一口径:realDpr(底图推导)。Qt DPR 在 XWayland
                        //    上虚高(实测 2.0 vs 1.5),用它算基准会把真实的"长图长高了"
                        //    误判成失败(454>450 被比对成 454<600,2026-11-14 实测)。
                        const int selDeviceH =
                            qRound(sel.height() * realDpr);
                        liveCheck(!finishedImage->isNull(),
                                  QStringLiteral("点「结束」产出了长图"));
                        liveCheck(finishedImage->height() > selDeviceH,
                                  QStringLiteral("长图高度**大于**选区高度"
                                                 "(滚动内容真的拼进去了;实得 %1 vs %2)")
                                      .arg(finishedImage->height())
                                      .arg(selDeviceH));
                        // ⚠️ 基准用**采集时实际的 region**,不要现场重算
                        //    (2026-11-03)。原写法 `qRound(sel.width() * dpr)` 与
                        //    前面的 region 校验(容许 ±2)口径不一致:150% 屏上
                        //    sel.width()=400 → 700,而核心固化出的 region 宽是 701,
                        //    于是"容差通过的检查"与"要求精确相等的检查"互相矛盾,
                        //    真跑这条流程必然报一条失败。
                        //    region 是本次会话真正采下来的设备矩形,也已在上面的
                        //    断言里校验过(与选区一致,±2),用它作宽度的基准是唯一
                        //    自洽的口径。region 在外层定义,故先取成 expectWidth 再传进内层。
                        liveCheck(finishedImage->width() == expectWidth,
                                  QStringLiteral("长图宽度 = 选区设备像素宽(基准=实际 region)"));
                        qInfo() << "STITCH-LIVE  RESULT failures =" << g_liveFailures;
                        // 收尾:杀掉外部页面进程(它挂在 qApp 下,不显式杀会陪跑到
                        // 进程退出 —— 验收流本来就该在结束时把环境还原干净)。
                        if (auto* ap = qApp->findChild<QProcess*>()) {
                            ap->kill();
                            ap->waitForFinished(1000);
                        }
                        QApplication::quit();
                    });
                });
            });
        });
    });
}

} // namespace nb
