# 30 · Linux 截图延迟与常驻内存:实测、根因与改进方案

| 项 | 内容 |
| --- | --- |
| 版本 | v3(2026-11-26:区域采集改走 KWin、验收流改子进程页面;纠正 v1 的错误否决) |
| 状态 | **已落地**;§7 记录实测否决与遗留项 |
| 环境 | KDE Plasma / Wayland 会话,程序默认走 XWayland(xcb);实测机为**三屏**(eDP-1 3072×1920@1.5、DP-1 1920×1080@1.0、HDMI-A-1 1080×1920@1.0) |
| 关联 | [06-memory-optimization.md](./06-memory-optimization.md) · [27-smart-capture-latency.md](./27-smart-capture-latency.md) · [29-linux-migration.md](./29-linux-migration.md) |

---

## 0. 结论先行

**截图慢的主因不是 QML、不是遮罩,而是 Linux 采集后端选错了。**

Wayland 会话下 xcap 按环境变量 `XDG_SESSION_TYPE=wayland` 选路,即使本进程窗口跑在 XWayland,采集也走 xdg-desktop-portal Screenshot:合成器把**整个桌面**编码成 PNG 落盘、客户端再解码裁剪。实测 **638~660ms/屏**。

而 KDE 自带的 `org.kde.KWin.ScreenShot2` 通过 DBus 直接交原始像素,同机 **10~48ms/屏**。

### 0.1 已落地改动与实测收益

| 改动 | 改动前 | 改动后 | 位置 |
| --- | --- | --- | --- |
| **KWin ScreenShot2 采集后端**(整屏) | 576~660ms/屏 | **46~48ms/屏** | `core/nbcore/src/capture/kwin.rs` |
| **两屏遮罩全部就绪**(含采集) | ~1.28s | **60~79ms** | 同上 + 异步补图 |
| **去掉固定 150ms 等待** | 每次截图 +150ms | 0(实测 hide 后立即抓屏 30/30 干净) | `hotkeys.cpp` / `tray.cpp` 等 |
| **判据屏同步抓,其余屏异步补图**(2026-12-01 重做,取代旧"懒抓") | 副屏黑屏、要动鼠标才出画面 | 副屏立即出中性底 + 11~50ms 内换上真实底图 | `capture_session.cpp` |
| **热键注册串行等待** | 5 个热键 +500ms 启动 | **同毫秒内全部完成** | `hotkeys.cpp`(self-pipe 唤醒) |
| **内存探针口径** | RSS/私有 | RSS + **PSS** + 匿名(RSS 不是私有内存) | `memory_probe.cpp` |
| **截图结束归还空闲堆** | — | `malloc_trim` 实测单次可还 13.3MB | `alloc_tuning.cpp` |

### 0.2 与 Windows 的内存差异:主要是口径

用户看到"Linux 占 162MB、Windows 只占 90MB",两个数**不是同一口径**:

| 口径 | Linux 实测 | 说明 |
| --- | --- | --- |
| RSS(VmRSS) | 162.2MB | 含 Qt/字体/驱动的**共享只读页**约 85MB,可回收 |
| **PSS** | **83.8MB** | 共享页按比例摊派,最接近"真实占用" |
| 私有(Private_Clean+Dirty) | 84.5MB | 与 Windows 的 PrivateUsage 同义 |

docs/06 记录的 Windows 隐藏态私有约 **87~90MB** —— Linux 并不更高。预算与跨平台对比应改用 **PSS 或私有**,不要用 RSS。

---

## 1. 测量环境与方法

| 项 | 值 |
| --- | --- |
| 会话 | `XDG_SESSION_TYPE=wayland`,`QT_QPA_PLATFORM=xcb`(程序默认) |
| 屏幕 | eDP-1 3072×1920@1.5;HDMI-A-1 1080×1920@1.0 |
| 采集延时 | `cargo run --example capture_bench`(分段计时,双后端可 A/B) |
| Portal 延时 | Python + dbus-python 调 `org.freedesktop.portal.Screenshot` |
| KWin 延时 | Python + dbus-python 调 `org.kde.KWin.ScreenShot2.CaptureScreen`,读回 pipe 原始像素 |
| 内存 | `/proc/<pid>/status`、`smaps_rollup`、gdb 调 `malloc_info` / `malloc_trim` |

### 1.1 复现采集计时

```bash
cd core && cargo run --release --example capture_bench          # 当前后端(KWin)
cd core && NB_CAPTURE_BACKEND=xcap cargo run --release --example capture_bench   # 对照
```

`NB_CAPTURE_BACKEND=xcap` 也是**运行时逃生口**:怀疑快路有问题时不必改代码,设这个环境变量即可整体退回旧路径。

---

## 2. 现状链路与实测

### 2.1 热键 → 遮罩(改动后)

```
X11 热键线程(XGrabKey)
  → QueuedConnection 投递到 GUI 线程
  → hidePanelThenCapture()
      panel.hideForCapture()(先打透明再隐藏,零等待)
      startCaptureSession()  ← 同步,不再排 150ms 定时器
          smart::probeWindows()            (EWMH,实测 0~1ms)
          光标屏:core.captureMonitorMatched → KWin 46ms
          其余屏:先建无底遮罩,指针进入才抓(实测 15ms)
          overlay->showFullScreen()
```

### 2.2 实测:采集耗时

| 路径 | 单屏 | 双屏合计 |
| --- | --- | --- |
| xcap → portal(改动前) | **576~660ms** | ~1.28s |
| KWin ScreenShot2(改动后) | **46~48ms**(eDP)/ 17~18ms(HDMI) | **60~79ms**(含懒加载接线) |
| 其中 xcap 分段 | `monitors()` 5~8ms + portal 530ms + PNG 解码 120~158ms | — |

> 旧值说明:portal 路径每次采集都要整桌面截图(4692×3540 PNG,3.3~4.3MB),三屏就是三次。

### 2.3 实测:内存

| 场景 | RSS | PSS | 匿名 |
| --- | --- | --- | --- |
| 干净启动、隐藏态 | 110~112MB | 44.5MB | 28.2MB |
| 一次真实框选会话后 | 110~122MB | 47.2MB | 29.7MB |
| 连续 8 轮两种验收流后 | 126MB | — | 33.8MB |

启动分段(`--hidden`,实测):

```
app-init     RSS  57.2MB · PSS  9.9MB
core-ready   RSS  62.3MB · PSS 15.4MB
panel-built  RSS 103.4MB · PSS 39.3MB
startup      RSS 105.3MB · PSS 40.9MB
```

**结论:面板 QML 树是最大的一跳(+41MB RSS / +30MB PSS),这部分已由 docs/06 的软件渲染决策收口,本次未动。**

---

## 3. 根因(已实施部分)

### R1 ✅ Wayland 会话被 xcap 强制走 portal 截图

`core/nbcore/src/capture/mod.rs` 原本只是 xcap 的薄封装,选路由 xcap 自己的 `wayland_detect()` 决定 —— 只要会话是 Wayland 就走 portal,与本进程用哪个 QPA 插件无关。

**改法**:Linux 上整屏采集**先试 KWin**(`Backend::KWin`),失败才回退 xcap。探测一次缓存(`OnceLock`);服务不在总线 / 名字对不上 / 格式不支持都降级并留日志。

### R2 ✅ 固定 150ms 等待 + 同步采集

`hotkeys.cpp` / `tray.cpp` / `quick_commands.cpp` / `core_facade.cpp` 各有 `singleShot(150)`,共四处。

**为什么能删**:2026-11-24 实测(KWin + xcb,30 次采样):`hide()` 返回后**立即**整屏抓屏,窗口 30/30 次不在画面里。另外 `PanelWindow::hideForCapture()` 会先把不透明度打到 0 再隐藏,给其它合成器留保险(`showEvent` 统一恢复)。

### R3 ✅ 每屏一整张物理分辨率冻结底图

1.5 倍屏上同一块逻辑区域的像素数是 100% 屏的 **2.25 倍**。双屏即 40MB,三屏 58MB。

**改法**:光标屏同步抓(遮罩立刻可用),其余屏建**无底**遮罩,指针首次进入时补抓(实测 15ms)。`selectionUsable()` 增加"无底图不可确认"守卫,避免裁出空白图入库。

### R4 ✅ 热键线程 100ms 心跳拖慢注册

命令入队后要等下一拍 `select` 超时(100ms),5 个热键 = 串行 500ms 启动延迟。

**改法**:入队时向 self-pipe 写 1 字节,`select` 同时监听 X fd 与管道;心跳放宽到 1s 兜底。实测 5 个热键注册时间戳落在**同一毫秒**。

---

## 4. 已落地改动的设计要点

### 4.1 KWin ScreenShot2 后端(`capture/kwin.rs`)

```
接口 org.kde.KWin.ScreenShot2
  CaptureScreen(s output, a{sv} options, h pipe) -> a{sv}
    返回: width, height, stride, format, scale, type("raw")
```

实现要点:

1. **`output` 就是 `QScreen::name()`**(eDP-1 / DP-1 …),与宿主配对口径天然一致。
2. **`format=16` 是 `QImage::Format_RGBX8888`**,第 4 字节语义未定义 —— **必须强制置 255**,否则某些驱动给 0,整张截图会变透明(入库缩略图全空)。只接受 16/17,其余格式报错降级。
3. **按 `stride` 逐行搬**,不能假设 `width*4`。
4. **读管道带 3s 超时**(`poll`):合成器异常时管道永远写不满,无超时的 read 会把调用线程永久挂住。
5. **先拿回复再读管道**:方法返回早于数据写完,顺序反了会死锁。
6. `include-cursor=false` 显式给:默认值随版本变过,截图工具不该把光标拍进去。

**几何校验只比宽高比**(容差 1.5%):名字指错屏时比例几乎必然不同;而"尺寸口径不同"必须放过 —— Qt 在 XWayland 混合 DPI 下的 `devicePixelRatio()` 与实际 output scale 会脱节(实测 DP-1 报 1.5 而 KWin 报 1.0),宿主本来就用底图实拍尺寸推导 DPR。

### 4.2 底图补齐:判据屏同步 + 其余屏异步(2026-12-01 重做)

*(上一版是"指针进入才抓"的懒加载。它省内存,但用户看到副屏一片黑、要移动鼠标才出画面,判定为错误方向,已废弃 —— 见 §7.7。)*

* **判据屏同步抓**:会话开头 `smart::decideCaptureScreen()` 定下"这次该在哪块屏框",该屏在遮罩建出来之前就抓完,遮罩一显示立刻可框。
* **其余屏异步补图**:遮罩**立即**建立并显示中性深底 +「正在准备该屏幕…」,工作线程采集完回 GUI 线程 `setFrozenImage()`。KWin 采集 11~50ms,用户几乎看不到中间态,但**即使看到也不会误以为坏了**。
* **工作线程只拿纯值**:`QScreen*` 是 QObject,`geometry()/name()/devicePixelRatio()` 必须在 GUI 线程取好再传进去(早期版本在池线程里读 `QScreen`,属于跨线程访问 QObject)。
* **补图失败有恢复路径**:该屏停在"正在准备…"且 `selectionUsable() == false`。用户在它上面按下鼠标 → `ensureFrozenImage()` → `emit frozenRequested()` → 会话层的槽**同步**重抓一次。没有这条槽时失效是**完全静默**的(不崩不报,日志一个字都没有),`--overlay-backfill-flow` 专门钉住它。
* `regionConfirmed` 的 lambda **不捕获构造期的 `frozen`**,改为信号到达时取 `overlay->frozenImage()` —— 否则异步补图的屏会带着空图去裁剪。
* `selectionUsable()` 要求底图非空:没底图就不允许确认,而不是裁出空白图入库。
* `setFrozenImage()` **不再**作废预合成缓存 —— `m_maskedBase` 已于 2026-12-01 整体删除。它一直是 `if (false && ...)` 后面的死代码(从未启用),却每屏多持一张 4K≈33MB 的 QPixmap;拖选的局部重绘已把每帧成本压下来,没有实测收益支撑这笔内存。**要复活请先量。**

### 4.3 内存

* `memory_probe` 增加 PSS / RssAnon / RssFile,日志格式:
  `mem[tag] RSS 162.2 MB · PSS 83.8 MB · 私有 84.5 MB · 匿名 59.5 MB · 峰值 280.3 MB`
* `trimHeap()`(`malloc_trim`)在两个时点调用:截图会话真正结束、面板收起 1s 后(防抖定时器)。

---

## 5. 验收结果(2026-12-01,三屏实测;新增三条遮罩流)

| 验收流 | 结果 |
| --- | --- |
| `--smart-capture-flow` | **0 failures** |
| `--smart-live-flow` | **2 failures**(既有,非本次引入;见 §7.6a) |
| `--stitch-flow` | **0 failures** |
| `--stitch-live-flow` | **0 failures**(4/4 复跑稳定) |
| `--editor-flow` | **0 failures** |
| `--capture-toolbar-flow` | **0 failures** |
| `--overlay-screen-flow <屏名>` | **0 failures**(判据跟随前台、单屏/多屏建罩) |
| `--overlay-hotkey-flow <屏名>` | **0 failures**(复刻热键时序,面板参与) |
| `--overlay-backfill-flow <屏名>` | **0 failures**(异步补图失败后的恢复路径;去掉接收者时变红,已做反证) |
| `--settings-flow` | 通过 |
| `--note-flow` | 通过(STEP2 偶发,见 §7.5) |
| `cargo test --release` | **405 passed / 0 failed** |

分段 trace(`NB_CAPTURE_TRACE=1`,三屏真实框选会话):

```
CAPTURE-TRACE 屏 "eDP-1" 异步补图,t=2ms
CAPTURE-TRACE 屏 "HDMI-A-1" 异步补图,t=6ms
CAPTURE-TRACE 屏 "DP-1" 同步采集 t=39ms "1920x1080"
CAPTURE-TRACE 全部遮罩就绪(含采集)t=42ms,屏数 3,后端 "kwin"
CAPTURE-TRACE 屏 HDMI-A-1 1080x1920 异步补图完成 15ms (会话已 21ms)
CAPTURE-TRACE 屏 eDP-1 3072x1920 异步补图完成 43ms (会话已 45ms)
```

> 上面的 trace 是 §7.7 之前的旧版本输出(措辞"懒加载"),留作历史对照;
> 现在的日志措辞以 `capture_session.cpp` 为准("异步补图"/"按需重抓")。

---

## 6. 目标 vs 实际

| 指标 | 改动前 | 目标 | **实际** |
| --- | --- | --- | --- |
| 热键 → 遮罩(KDE Wayland 三屏) | ~2.1s | <200ms | **42~44ms**(采集段) |
| 单屏整屏采集 | 576~698ms | <50ms | **11~50ms** |
| 三屏采集合计 | ~1.9s | <100ms | **42ms** |
| 单屏区域采集(长截图每帧) | **701ms** | 保持 150ms 节拍 | **16.8~20ms** |
| 长截图采样节拍 | 413~1376ms(抖动) | ≤150ms | **133~166ms(稳定)** |
| 热键注册 5 个 | ~500ms | <50ms | **<1ms** |
| 截图会话额外底图内存 | 58MB(三屏) | ≤+45MB | **三屏全持有 ≈58MB**(同步 1 张 + 异步补 2 张,见下) |

> 端到端总延迟还包含遮罩首帧绘制(软件光栅,双屏约 20~40ms),未单独优化 —— 当前已不是瓶颈。

**关于"截图会话额外底图内存"这一行:它没有达到 ≤+45MB,如实记在这里。**

`captureAllScreens=true`(默认)时,异步补图完成后**每块屏都持有一张整屏冻结底图**,
与 §7.7 之前那个"懒加载最终状态"内存相同 —— 只是更快到那儿。省内存的路径只有
`captureAllScreens=false`(用户显式选择"只截当前屏"),那时才真的是 1 张。

这一点曾经被写成"内存减半",是**错的**(见 §9)。真正的取舍是:
更快出画面(v1 的黑屏是用户直接报障的缺陷)换整屏底图常驻,且这份内存随遮罩析构回收。
若要压这笔内存,正确的方向是降采样保底图(裁剪再回核心取原图),而不是回到"用户动鼠标才出图"。
这条**未实施**,是已知遗留项。

---

## 7. 实测**否决**的方案与遗留项(重要)

### 7.1 ❌ mallopt 调参:量不出收益,已回退

原计划设 `M_ARENA_MAX=2` / `M_MMAP_THRESHOLD=1MB` / `M_TRIM_THRESHOLD=1MB`。同机 A/B(隐藏态 + 连续 5 次真实框选 + 连续 8 轮验收流):

| 配置 | 隐藏态 RSS | 负载后 arena 总量 |
| --- | --- | --- |
| 调参后 | 111.7MB | 43MB |
| 基线(默认) | 111.1MB | 35MB |

**没有收益,arena 总量反而更高**。既然量不出来就不留 —— 多两个旋钮只会在排障时多两个可疑变量。`alloc_tuning` 只保留 `trimHeap()`。

### 7.2 ✅ 区域采集已改走 KWin(2026-11-26 修正了上一版的错误结论)

**v1 曾判定"区域采集不能走 KWin"** —— 依据是:同一个 X 窗口,同进程用 ScreenShot2
自抓得到 **0 像素**,外部进程抓同一块得到 **406 像素**。

**这个结论的适用范围被误判了**。合成器排除的是「**请求方自己的**窗口」,而真实场景下
长截图采的是**别的应用**的窗口 —— 完全不受影响。v1 把"验收流的测试页面恰好是本进程
窗口"当成了产品的普遍情况。

复测(HDMI-A-1 1080x1920,选区 600x450,**外部进程**页面):

| 路径 | 耗时 | 内容 |
| --- | --- | --- |
| xcap 区域采集(改前) | **701.1ms** | 正确 |
| KWin 整屏 + 内存裁剪(改后) | **20.0ms**(整屏 19.5 + 裁剪 0.48) | 正确(色数 561) |

**35 倍**,且不是"换后端换来的":根因是 xcap 的 Wayland 区域采集每次都重抓整桌面 PNG。
"整屏一次 + 内存裁剪"本来就是正确的采样模型。

改后逐像素比对:**same=270000 / diff=0**,与原路径完全一致。

**长截图采样节拍同步恢复**(这是用户能直接感知的收益):

```
改前:dt = 413 / 1376 / 444ms   (远达不到 150ms 设计节拍,快速滚动必漏行)
改后:dt = 150 / 151 / 166 / 133 / 160 / 141 / 152 / 139ms   (稳定在设计节拍)
```

**为什么不是直接调 KWin 的 `CaptureArea`**:它吃**逻辑**桌面坐标,而 KWin 的 per-output
scale 与 Qt 在 XWayland 下看到的全局 scale 不是一回事(实测 HDMI-A-1:KWin scale=1.0、
Qt dpr=1.5),三方对齐错一步就是"长截图拼错了屏"。整屏 + 内存裁剪多花 20ms,但坐标域
就是设备像素,与拼接契约天然一致。

### 7.3 ✅ 验收流改为「子进程页面」,采样断言回到硬判定

v1 的做法是在**本进程**里造测试页面。KWin 排除请求方自己的窗口 ⇒ 采样永远拿不到页面 ⇒
断言只能降级成 SOFT(靠"长图高度"兜底)。这是**验收被实现细节绑住**,不是产品该有的形态。

现在 `--stitch-live-flow` 用 `QProcess` 拉起自身(`--acceptance-page <x> <y> <w> <h>`)
画一个外部页面进程 —— 于是 KWin 正常把它交给采集方,采样点能读到真实画面:

```
sample[start]        got=#e72f80    (页面色带,蓝通道恒 128)
sample[after-scroll] got=#a73880    (滚动后像素真的变了)
RESULT failures = 0                  (没有 SOFT,全是 PASS)
```

判据同时从"与页面自报 offset 逐值相等"改成三条与 offset 无关的(详见代码注释):
画面是彩色色带 / 与遮罩残影可区分 / 滚动后像素变化 —— 对"链路断了"的检出能力等价。

### 7.3a ✅ 顺带修掉一个真实缺陷:非主屏上长截图 HUD 盖住选区

这条是**改验收时暴露出来的产品 bug**,不是测试问题。

`StitchHud` 算面板位置时,把**全局**坐标的选区传给了 `stitchPanelCandidates`
(该函数以传入矩形为基准做相对布局),而边界用的是**屏内**尺寸(2048x1280),
拿到结果后又 `translated(geo.topLeft())` 平移了一次 —— 等于把屏原点加了两遍。

| 屏 | 屏原点 | 结果 |
| --- | --- | --- |
| 主屏(任意分辨率) | (0,0) | 两遍加法恰好等价 → **一直没暴露** |
| 本机 eDP-1 | (0,1620) | 面板偏到屏内局部 (207,207),**盖住选区** |

用户可见后果:在**非主屏**上框选长截图时,HUD 的「结束/取消」压在选区上,
既挡住内容,又让"面板与选区零相交"这条设计约定失效 —— 之前 `--capture-toolbar-flow`
里那两条"面板候选与选区零相交"的断言只算了纯函数(局部域输入),没覆盖真实调用链。

修法:统一在**屏内局部域**计算,结果再转全局一次(见 `stitch_hud.cpp` 的注释)。
`--stitch-live-flow` 的采样点从此稳定读到页面内容,4/4 复跑全绿。
### 7.4 ⚠️ 遗留:Wayland 原生会话的全局热键(未实施)

`HotkeyPortal::waylandNativeSession()` 的判据仍是"QPA 是否为 wayland";K13 默认强制 xcb 后,portal 腿在 Wayland 会话下**永不启用**,于是热键只覆盖 XWayland 焦点(Wayland 原生窗口持有焦点时不触发)。

**为什么没做**:portal GlobalShortcuts 要求调用方有**已安装的 app-id**。开发态实测直接拒绝:

```
org.freedesktop.portal.Error.NotAllowed: An app id is required
```

而成功路径要先装 `.desktop` + 走 KDE 确认对话框,在当前环境无法验证 —— 不臆造未验证的调用链。建议在有装包环境的机器上做,并按 §4.7 的顺序(改判据 → 失败回落 X11 → 最坏接 KGlobalAccel)。

### 7.5 ⚠️ 基线既有失败(非本次引入,已用 git stash 对照确认)

| 验收流 | 现象 | 状态 |
| --- | --- | --- |
| `--capture-toolbar-flow` | "OCR 面板贴紧选区"/"完整落在屏幕内" 2 项 | 三屏复测 **0 failures** |
| `--note-flow` | "STEP2 窗口右边与可用区右边对齐" | **偶发**(8 次里 1 次红),见下 |
| `--smart-live-flow` | "第二块屏也能框住自己的窗口(得 0x0)" + "屏 DP-1:可见候选都能被框住(漏框 1 个)" | **稳定红 2 项**,见 §7.6a |

`--capture-toolbar-flow` 那两条是**断言硬编码单屏几何**(`QRect(0,0,1920,1080)`),
显示器布局一变就红 —— 验的不是产品漂移,是断言不健壮。

`--note-flow` 的 STEP2 是**真 bug 级的偶发**:便签拖到右边缘吸附后,偶尔断言
"窗口右边 == 可用区右边"差了几个像素。它在基线构建上同样偶发,与本次改动无关;
根因指向吸附动画与落库时序(与 docs/29 K15 记录的"setEdge 先起动画再落库"同族)。

**这是验收基础设施的债**:两条都该改成从 `QGuiApplication::screens()` 取实际几何,
并给便签吸附加"等动画结束再断言"的时序栅。

### 7.6 ⚠️ 三屏未复测

本次会话中途显示器配置从三屏变为双屏(DP-1 断开),所有实测基于双屏。三屏的行为由同一套逻辑推导(每屏独立抓取 / 异步补图),但**未实测**,下次接回三屏应补跑 §5 的流程。

### 7.6a ⚠️ `--smart-live-flow` 的 2 项稳定失败(既有,与本次改动无关)

实测日志(三屏:HDMI-A-1 1080×1920 竖屏 / eDP-1 3072×1920 / DP-1 2880×1620):

```
串台检查:屏 "HDMI-A-1" 候选 = QRect(0,0 1080x1920)  屏 "DP-1" 候选 = QRect(0,0 0x0)
FAIL 第二块屏也能框住自己的窗口(得 0x0)
漏框: "Wayland 到 X 录像桥接程序" 采样点 QPoint(959,539)
FAIL 屏 DP-1:可见候选都能被框住(漏框 1 个)
```

**已用 `git stash` 在基线构建上复现同样的 2 项失败**,确认不是本次改动引入。

第一条的性质要先说清楚:断言要求"第二块屏也能框住自己的窗口",但当前桌面在 DP-1 上
**本来就没有窗口**(候选全部落在 eDP-1 / HDMI-A-1),`0x0` 是正确答案而不是缺陷 ——
这条断言假设了"每块屏上都开着窗口",在真实桌面上不成立。

第二条是**真缺陷的线索**:候选窗口的采样点 (959,539) 落在 DP-1 的物理矩形内,但框选
命中失败。DP-1 是 2880×1620 而 Qt 逻辑 1920×1080(dpr 1.5,但 KWin 实际 scale 1.0)——
正是 K15 那族"逻辑/物理口径脱节"的坐标换算问题。**未修**,记录在此。

### 7.7 ❌ "指针进入才抓"的懒加载:已废弃

v1 的方案是:只有判据屏抓底图,其余屏**等指针进入**才 `emit frozenRequested()` 抓。
省内存(双屏 40MB→22.5MB),但用户看到的是**副屏一片黑,要移动鼠标才出画面**,
直接报障为"截图坏了"。

判定为方向错误并重做为"异步补图"(§4.2):遮罩立即显示中性底 + 提示,后台线程抓完即换。
代价是异步补完就持有 —— 每屏一张整屏底图,**内部存并没有变少**(见 §6 的说明)。
取舍是明确的:用户对"黑屏"的容忍度是零,对"整屏底图常驻会话期"的感知是零。

---

## 8. 关键代码位置

| 主题 | 位置 |
| --- | --- |
| KWin 后端 | `core/nbcore/src/capture/kwin.rs` |
| 后端选路 / 降级 | `core/nbcore/src/capture/mod.rs`(`backend` 模块、`kwin_capture_checked`) |
| 采集后端诊断名 | `ffi.rs` 的 `capture_backend` / `core_bridge.cpp` 的 `captureBackendName` |
| 落屏判据 | `smart_capture.cpp` 的 `foregroundWindowRect()` / `decideCaptureScreen()` |
| 底图补齐(同步 + 异步 + 失败重抓) | `capture_session.cpp`(`frozenRequested` 接线、`ensureFrozenImage`、`setFrozenImage`) |
| 去 150ms | `hotkeys.cpp`(`hidePanelThenCapture`)、`tray.cpp`、`quick_commands.cpp`、`core_facade.cpp` |
| 面板透明收起 | `panel_window.cpp`(`hideForCapture`、`showEvent` 恢复不透明度) |
| 热键唤醒管道 | `hotkeys.cpp`(`x11WakeThread` / `x11DrainWakePipe`) |
| 内存口径 | `memory_probe.cpp/hpp` |
| 空闲堆回收 | `alloc_tuning.cpp/hpp`,`malloc_trim` 调用点在 `capture_session.cpp` / `panel_window.cpp` |
| 采集计时探针 | `capture_bench.rs`;运行时 `NB_CAPTURE_TRACE=1` |

---

## 9. 一句话

**把 Linux 采集从"每屏一次 portal PNG"换成"KWin 原始像素直出",再删掉固定 150ms、修掉热键注册的 100ms 心跳** —— 热键响应从 ~2.1 秒降到 **~44 毫秒**。

(上一版这里写的是"会话底图内存减半"—— **那是错的**,已收回:异步补图完成后每块屏都持有
整屏底图,与旧的懒加载**最终状态**相同。省内存只发生在 `captureAllScreens=false` 时。
真正的取舍见 §6 末尾。)

区域采集(长截图每帧)也从 701ms 降到 20ms —— v1 曾误判"这条路不能走",v2 用外部进程复测后纠正:**合成器排除的只是请求方自己的窗口,不影响真实使用**。

被实测否决并保留回退的有两项:**mallopt 调参**(没有收益,arena 反而更大,§7.1)、
**"指针进入才抓"的懒加载**(省内存但副屏黑屏,§7.7)。

