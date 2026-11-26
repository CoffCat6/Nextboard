//! 采集后端计时基准(docs/30 §1.1 的复现命令)。
//!
//! ```bash
//! cd core && cargo run --release --example capture_bench                       # 当前后端
//! cd core && NB_CAPTURE_BACKEND=xcap cargo run --release --example capture_bench  # 对照
//! ```
//!
//! 只做分段计时与尺寸自检,不做断言 —— 它是排障工具,环境相关的差异(显示器数量、
//! 缩放)都该被如实打出来,而不是判失败。
use std::time::Instant;

fn main() {
    let t = Instant::now();
    let list = nbcore::capture::monitors();
    println!("monitors() {:?} -> {} 台", t.elapsed(), list.len());
    for m in &list {
        println!("  {:8} {}x{} @{},{} scale={}", m.name, m.width, m.height, m.x, m.y, m.scale_factor);
    }
    println!("后端 = {:?}", nbcore::capture::backend::backend());

    for m in &list {
        let hint = nbcore::capture::MonitorHint {
            name: m.name.clone(), x: m.x, y: m.y, width: m.width, height: m.height,
            dpr: m.scale_factor,
        };
        let t = Instant::now();
        match nbcore::capture::capture_monitor_matched(&hint) {
            Ok(img) => println!("  整屏 {:8} {:7.1}ms {}x{}", m.name,
                t.elapsed().as_secs_f64() * 1000.0, img.width, img.height),
            Err(e) => println!("  整屏 {:8} 失败 {e}", m.name),
        }
    }

    // 区域采集:非主屏中心 400x300(覆盖 Wayland 原点缺陷与混合 DPI 两条路径)
    if let Some(m) = list.iter().max_by_key(|m| m.x) {
        let hint = nbcore::capture::MonitorHint {
            name: m.name.clone(), x: m.x, y: m.y, width: m.width, height: m.height,
            dpr: m.scale_factor,
        };
        let (rw, rh) = (400u32, 300u32);
        let (rx, ry) = (m.width.saturating_mul(2) / 4, m.height / 4);
        let t = Instant::now();
        match nbcore::capture::capture_monitor_region(&hint, rx, ry, rw, rh) {
            Ok(img) => println!("  区域 {:8} {:7.1}ms {}x{} (请求 {rw}x{rh})",
                m.name, t.elapsed().as_secs_f64() * 1000.0, img.width, img.height),
            Err(e) => println!("  区域 {:8} 失败 {e}", m.name),
        }
    }
}
