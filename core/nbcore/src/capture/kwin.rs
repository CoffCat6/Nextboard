//! KWin ScreenShot2 采集后端(docs/30 `4.2)。
//!
//! ## 为什么需要它
//!
//! Wayland 会话下 xcap 按环境变量 `XDG_SESSION_TYPE=wayland` 选路,即使本进程
//! 窗口跑在 XWayland,采集也走 xdg-desktop-portal Screenshot:合成器把**整个
//! 桌面**编码成 PNG 写到 `~/Pictures`,客户端读文件、解码、裁剪。实测三屏
//! **638~660ms/屏**(实机:eDP-1 3072x1920)。而 KWin 自带的
//! `org.kde.KWin.ScreenShot2` 通过 DBus 直接给原始像素,同机 **9.6~43.2ms/屏**,
//! 不写盘、不产生临时 PNG,且能看到 Wayland 原生窗口。
//!
//! ## 协议要点(Plasma 5.27 / 6.x)
//!
//! `接口 org.kde.KWin.ScreenShot2
//!   CaptureScreen(s output, a{sv} options, h pipe) -> a{sv}
//!     options: native-resolution(bool) / include-cursor(bool)
//!     返回: width, height, stride, format, scale, type("raw")
//! `
//!
//! * `output` 就是 `QScreen::name()`(eDP-1 / DP-1 …),与宿主配对口径天然一致;
//! * `format` 是 **QImage::Format** 枚举值:16 = RGBX8888、17 = RGBA8888;
//!   其余格式一律报错交给上层降级(宁可慢一步走 portal,也不画出错色的图);
//! * 像素从 `pipe` 的写端流过来,**必须按 `stride` 逐行搬**(本机三种分辨率下
//!   stride 恰好 = width*4,但协议允许 padding);
//! * 方法返回**早于**数据写完,所以先拿回复、再带超时读管道。
//!
//! ## 与其他后端的关系
//!
//! 本后端**只做采集**,不做枚举:显示器清单仍走 xcap(randr/EWMH,6.8ms),
//! 因为宿主布置遮罩用的是自己的 `QScreen` 几何,核心只需要"给这个名字的屏
//! 交一张图"。服务不在 / 名字对不上 / 格式不支持时,调用方回退 xcap(见
//! `capture.rs` 的 `capture_monitor_matched`)。

use std::collections::HashMap;
use std::io::Read;
use std::os::fd::{AsRawFd, FromRawFd, RawFd};
use std::time::{Duration, Instant};

use super::CapturedImage;
use crate::error::{AppError, AppResult};

const SERVICE: &str = "org.kde.KWin";
const PATH: &str = "/org/kde/KWin/ScreenShot2";
const IFACE: &str = "org.kde.KWin.ScreenShot2";

/// 读管道的总超时。正常 <100ms 完成;超时说明合成器异常,报错让上层降级,
/// 绝不允许"截图卡死界面"。
const PIPE_TIMEOUT: Duration = Duration::from_millis(3000);

/// 原始帧头 + 像素(a{sv} 里的定长字段)。
struct RawFrame {
    width: u32,
    height: u32,
    stride: u32,
    format: u32,
    data: Vec<u8>,
}

/// KWin ScreenShot2 客户端(一条会话总线连接,只做调用)。
pub struct KWinCapture {
    conn: zbus::blocking::Connection,
}

impl KWinCapture {
    /// 连接会话总线。失败 = 没有 DBus,调用方降级。
    pub fn connect() -> AppResult<Self> {
        let conn = zbus::blocking::Connection::session()
            .map_err(|e| AppError::Internal(format!("连接会话总线失败: {e}")))?;
        Ok(Self { conn })
    }

    /// 服务是否在总线上(只查名字属主,不发请求)。
    pub fn service_present(conn: &zbus::blocking::Connection) -> bool {
        conn.call_method(
            Some("org.freedesktop.DBus"),
            "/org/freedesktop/DBus",
            Some("org.freedesktop.DBus"),
            "NameHasOwner",
            &(SERVICE,),
        )
        .ok()
        .and_then(|msg| msg.body().deserialize::<bool>().ok())
        .unwrap_or(false)
    }

    /// 采集指定 output 的整屏(物理像素)。
    ///
    /// `native_resolution=true`:返回显示器**原生分辨率**(1.5 倍屏上是物理
    /// 像素数,与宿主冻结底图的既有契约一致);false 返回逻辑尺寸(会缩小)。
    pub fn capture_screen(&self, output: &str, native_resolution: bool) -> AppResult<CapturedImage> {
        let raw = self.capture_raw(output, native_resolution)?;
        let rgba = compact_rows(&raw.data, raw.width, raw.height, raw.stride)?;
        check_format(raw.format)?;
        Ok(CapturedImage {
            rgba,
            width: raw.width,
            height: raw.height,
        })
    }

    /// 只取原始行数据(不转格式)。拆出来是为了让转换/校验可单测。
    fn capture_raw(&self, output: &str, native_resolution: bool) -> AppResult<RawFrame> {
        let (read_fd, write_fd) = pipe_pair()?;

        // include-cursor 显式 false —— 默认值随版本变过,截图工具**不能**把
        // 光标拍进去(用户框选时看的底图不该有箭头)。
        let mut options: HashMap<&str, zvariant::Value<'_>> = HashMap::new();
        options.insert("native-resolution", zvariant::Value::Bool(native_resolution));
        options.insert("include-cursor", zvariant::Value::Bool(false));

        // 写端交给合成器:zvariant::OwnedFd 持有所有权,消息发送时按
        // SCM_RIGHTS 传过去;本进程这份在请求发出后即关闭。
        // SAFETY: write_fd 由 pipe_pair 刚创建,所有权在此唯一转移。
        let write_owned = unsafe { std::os::fd::OwnedFd::from_raw_fd(write_fd) };
        let fd = zvariant::OwnedFd::from(write_owned);

        let reply: HashMap<String, zvariant::OwnedValue> = match self
            .conn
            .call_method(Some(SERVICE), PATH, Some(IFACE), "CaptureScreen", &(output, options, fd))
        {
            Ok(msg) => match msg.body().deserialize() {
                Ok(map) => map,
                Err(e) => {
                    // SAFETY: 读端尚未交给 File,此处是唯一关闭点
                    unsafe { libc::close(read_fd) };
                    return Err(AppError::Internal(format!(
                        "KWin CaptureScreen 回复无法解析: {e}"
                    )));
                }
            },
            Err(e) => {
                // SAFETY: 同上,读端唯一关闭点(写端已随 fd 释放)
                unsafe { libc::close(read_fd) };
                return Err(AppError::Internal(format!(
                    "KWin CaptureScreen({output}) 失败: {e}"
                )));
            }
        };

        let width = match field_u32(&reply, "width") {
            Some(v) => v,
            None => {
                unsafe { libc::close(read_fd) };
                return Err(AppError::Internal("KWin 回复缺少 width".into()));
            }
        };
        let height = match field_u32(&reply, "height") {
            Some(v) => v,
            None => {
                unsafe { libc::close(read_fd) };
                return Err(AppError::Internal("KWin 回复缺少 height".into()));
            }
        };
        let stride = match field_u32(&reply, "stride") {
            Some(v) => v,
            None => {
                unsafe { libc::close(read_fd) };
                return Err(AppError::Internal("KWin 回复缺少 stride".into()));
            }
        };
        let format = match field_u32(&reply, "format") {
            Some(v) => v,
            None => {
                unsafe { libc::close(read_fd) };
                return Err(AppError::Internal("KWin 回复缺少 format".into()));
            }
        };
        if width == 0 || height == 0 {
            unsafe { libc::close(read_fd) };
            return Err(AppError::Internal("KWin 返回空图像".into()));
        }
        if stride < width.saturating_mul(4) {
            unsafe { libc::close(read_fd) };
            return Err(AppError::Internal(format!(
                "KWin stride 异常: {stride} < {}",
                width * 4
            )));
        }

        let data = read_pipe_exact(read_fd, stride as usize * height as usize, PIPE_TIMEOUT)?;
        Ok(RawFrame {
            width,
            height,
            stride,
            format,
            data,
        })
    }
}

/// a{sv} 里取 u32 字段(`OwnedValue` → u32)。
fn field_u32(map: &HashMap<String, zvariant::OwnedValue>, key: &str) -> Option<u32> {
    map.get(key).and_then(|v| v.downcast_ref::<u32>().ok())
}

/// 只接受字节序已经等价于 RGBA 的两种格式。
fn check_format(format: u32) -> AppResult<()> {
    match format {
        // QImage::Format_RGBX8888 / Format_RGBA8888 —— 字节序都是 R,G,B,A(X)
        16 | 17 => Ok(()),
        _ => Err(AppError::Internal(format!(
            "KWin 返回了不支持的像素格式 {format}(仅支持 RGBX8888=16 / RGBA8888=17)"
        ))),
    }
}

/// 建一对 CLOEXEC 管道。
fn pipe_pair() -> AppResult<(RawFd, RawFd)> {
    let mut fds = [0 as libc::c_int; 2];
    // SAFETY: fds 是长度为 2 的合法数组
    let rc = unsafe { libc::pipe2(fds.as_mut_ptr(), libc::O_CLOEXEC) };
    if rc != 0 {
        return Err(AppError::Io(std::io::Error::last_os_error()));
    }
    Ok((fds[0], fds[1]))
}

/// 读满 `expected` 字节(或直到 EOF / 超时)。**消费并关闭** `fd`。
///
/// 用 poll 做超时:合成器异常时管道永远不会被写完,而无超时的 read 会把
/// 调用线程永久挂住 —— 对"按热键就出现"的功能这是最坏的失败模式。
fn read_pipe_exact(fd: RawFd, expected: usize, timeout: Duration) -> AppResult<Vec<u8>> {
    // SAFETY: fd 由 pipe_pair 创建,所有权在此唯一转入 File,离开作用域关闭一次。
    let mut file = unsafe { std::fs::File::from_raw_fd(fd) };
    let mut out = Vec::with_capacity(expected);
    let mut buf = vec![0u8; 1 << 18];
    let deadline = Instant::now() + timeout;
    while out.len() < expected {
        let remain = deadline.saturating_duration_since(Instant::now());
        if remain.is_zero() {
            return Err(AppError::Internal(format!(
                "KWin 像素管道超时:已读 {} / {expected} 字节",
                out.len()
            )));
        }
        let mut pfd = libc::pollfd {
            fd: file.as_raw_fd(),
            events: libc::POLLIN,
            revents: 0,
        };
        let ms = remain.as_millis().min(i32::MAX as u128) as i32;
        // SAFETY: 单个合法 pollfd
        let rc = unsafe { libc::poll(&mut pfd, 1, ms) };
        if rc < 0 {
            let err = std::io::Error::last_os_error();
            if err.kind() == std::io::ErrorKind::Interrupted {
                continue;
            }
            return Err(AppError::Io(err));
        }
        if rc == 0 {
            continue; // 超时由上面的 deadline 判定
        }
        let want = (expected - out.len()).min(buf.len());
        match file.read(&mut buf[..want]) {
            Ok(0) => {
                // 管道关闭但字节不够:合成器中途失败。已读部分是**不完整**的
                // 行数据,绝不能当成功返给上层。
                return Err(AppError::Internal(format!(
                    "KWin 像素管道提前关闭:已读 {} / {expected} 字节",
                    out.len()
                )));
            }
            Ok(n) => out.extend_from_slice(&buf[..n]),
            Err(e) if e.kind() == std::io::ErrorKind::Interrupted => continue,
            Err(e) => return Err(AppError::Io(e)),
        }
    }
    Ok(out)
}

/// 按 `stride` 把原始缓冲压成紧凑 RGBA(**同时强制 alpha=255**)。
///
/// 两件事必须同时做:① stride 可能大于 width*4,逐行搬才不会画出斜切的图;
/// ② RGBX8888 的第 4 字节语义未定义,某些驱动给 0x00 —— 直接当 alpha 用会
/// 让整幅截图变透明(入库缩略图全空,是"截图成功但图是空白"的经典成因)。
pub fn compact_rows(raw: &[u8], width: u32, height: u32, stride: u32) -> AppResult<Vec<u8>> {
    let row_bytes = width as usize * 4;
    if (stride as usize) < row_bytes {
        return Err(AppError::Internal(format!(
            "stride {stride} 小于行宽 {row_bytes}"
        )));
    }
    let need = stride as usize * height as usize;
    if raw.len() < need {
        return Err(AppError::Internal(format!(
            "像素缓冲不足:期望 {need} 字节,实得 {}",
            raw.len()
        )));
    }
    let mut out = Vec::with_capacity(row_bytes * height as usize);
    for row in 0..height as usize {
        let start = row * stride as usize;
        out.extend_from_slice(&raw[start..start + row_bytes]);
    }
    for px in out.chunks_exact_mut(4) {
        px[3] = 255;
    }
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn compact_rows_strips_padding_and_sets_alpha() {
        // 2x2,stride = 12(2*4 + 4 填充),第 4 字节均为 0(模拟 RGBX 未定义)
        let mut raw = Vec::new();
        for row in 0..2u8 {
            for x in 0..2u8 {
                raw.extend_from_slice(&[row * 10 + x, 100, 200, 0]);
            }
            raw.extend_from_slice(&[0xde, 0xad, 0xbe, 0xef]); // padding
        }
        let out = compact_rows(&raw, 2, 2, 12).expect("应成功");
        assert_eq!(out.len(), 16);
        assert_eq!(&out[0..4], &[0, 100, 200, 255]);
        assert_eq!(&out[4..8], &[1, 100, 200, 255]);
        // 第二行不能被 padding 污染
        assert_eq!(&out[8..12], &[10, 100, 200, 255]);
        assert_eq!(&out[12..16], &[11, 100, 200, 255]);
    }

    #[test]
    fn compact_rows_rejects_short_stride_and_short_buffer() {
        assert!(compact_rows(&[0; 8], 4, 1, 8).is_err());   // stride < 16
        assert!(compact_rows(&[0; 8], 2, 2, 8).is_err());   // 缓冲不足 16
    }

    #[test]
    fn check_format_accepts_rgbx_and_rgba_only() {
        assert!(check_format(16).is_ok());
        assert!(check_format(17).is_ok());
        assert!(check_format(4).is_err());
        assert!(check_format(0).is_err());
    }
}
