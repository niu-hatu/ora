// pbx — minimal Pebble host CLI (gabbro). Step 2 scope: ping, install, log, shot.
// Wire formats mirrored from coredevices/libpebble2 (protocol/*.py, transports/websocket)
// and coredevices/mobileapp (libpebble3 .../devconnection/*.kt). std only: no deps.
//
// Dev Connection LAN framing (phone:9000, WebSocket binary messages):
//   client -> phone : [0x01] + pebble packet            relay to watch
//                     [0x04] + pbw bytes                install bundle
//   phone -> client : [0x00] + pebble packet            relay from watch
//                     [0x02] + text                     PKJS console.log
//                     [0x05] + u32 BE status            install status (0 = ok)
//                     [0x07] + u8                       connection status
// pebble packet = [len u16 BE][endpoint u16 BE][payload; fields BE unless noted]

use std::env;
use std::fs;
use std::io::{self, Read, Write};
use std::net::TcpStream;
use std::process;
use std::time::{Duration, Instant};

const EP_WATCH_VERSION: u16 = 0x10;
const EP_PHONE_VERSION: u16 = 0x11;
const EP_APP_LOGS: u16 = 2006;
const EP_PING: u16 = 2001;
const EP_SCREENSHOT: u16 = 8000;

// ---------------------------------------------------------------- websocket

struct Ws {
    s: TcpStream,
}

impl Ws {
    fn connect(host: &str) -> io::Result<Ws> {
        let mut s = TcpStream::connect(host)?;
        s.set_nodelay(true)?;
        let key = b64(&rand16());
        let req = format!(
            "GET / HTTP/1.1\r\nHost: {}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\
             Sec-WebSocket-Key: {}\r\nSec-WebSocket-Version: 13\r\n\r\n",
            host, key
        );
        s.write_all(req.as_bytes())?;
        let mut head = Vec::new();
        let mut b = [0u8; 1];
        while !head.ends_with(b"\r\n\r\n") {
            s.read_exact(&mut b)?;
            head.push(b[0]);
            if head.len() > 4096 {
                return Err(io::Error::new(io::ErrorKind::InvalidData, "bad handshake"));
            }
        }
        if !head.starts_with(b"HTTP/1.1 101") {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "no 101 upgrade"));
        }
        Ok(Ws { s })
    }

    fn send(&mut self, payload: &[u8]) -> io::Result<()> {
        let mut h = Vec::with_capacity(14 + payload.len());
        h.push(0x82); // FIN + opcode 2 (binary); 0x81 = TEXT is rejected by the phone
        let n = payload.len();
        if n < 126 {
            h.push(0x80 | n as u8);
        } else if n <= 0xffff {
            h.push(0x80 | 126);
            h.extend_from_slice(&(n as u16).to_be_bytes());
        } else {
            h.push(0x80 | 127);
            h.extend_from_slice(&(n as u64).to_be_bytes());
        }
        let m = rand16();
        h.extend_from_slice(&m[..4]);
        for (i, c) in payload.iter().enumerate() {
            h.push(c ^ m[i & 3]);
        }
        self.s.write_all(&h)
    }

    /// Next binary/text frame payload; None on close. Answers pings.
    fn recv(&mut self) -> io::Result<Option<Vec<u8>>> {
        loop {
            let mut hh = [0u8; 2];
            self.s.read_exact(&mut hh)?;
            let op = hh[0] & 0x0f;
            let masked = hh[1] & 0x80 != 0;
            let mut n = (hh[1] & 0x7f) as u64;
            if n == 126 {
                let mut x = [0u8; 2];
                self.s.read_exact(&mut x)?;
                n = u16::from_be_bytes(x) as u64;
            } else if n == 127 {
                let mut x = [0u8; 8];
                self.s.read_exact(&mut x)?;
                n = u64::from_be_bytes(x);
            }
            let mut mask = [0u8; 4];
            if masked {
                self.s.read_exact(&mut mask)?;
            }
            let mut p = vec![0u8; n as usize];
            self.s.read_exact(&mut p)?;
            if masked {
                for i in 0..p.len() {
                    p[i] ^= mask[i & 3];
                }
            }
            match op {
                0x9 => {
                    // ping -> pong
                    let mut f = vec![0x8a, 0x80];
                    let m = rand16();
                    f.extend_from_slice(&m[..4]);
                    for (i, c) in p.iter().enumerate() {
                        f.push(c ^ m[i & 3]);
                    }
                    self.s.write_all(&f)?;
                }
                0xa => continue,
                0x8 => return Ok(None),
                _ => return Ok(Some(p)),
            }
        }
    }

    fn set_timeout(&self, d: Option<Duration>) {
        let _ = self.s.set_read_timeout(d);
    }
}

fn rand16() -> [u8; 16] {
    // Not cryptographic: fine for the WS key and frame masks.
    use std::time::{SystemTime, UNIX_EPOCH};
    let mut out = [0u8; 16];
    let t = SystemTime::now().duration_since(UNIX_EPOCH).unwrap_or_default();
    let mut x = t.as_nanos() as u64 ^ (process::id() as u64).wrapping_mul(0x9e3779b97f4a7c15);
    for c in out.chunks_mut(8) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        c.copy_from_slice(&x.to_be_bytes());
    }
    out
}

fn b64(inp: &[u8]) -> String {
    const T: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::new();
    for c in inp.chunks(3) {
        let b = [c[0], *c.get(1).unwrap_or(&0), *c.get(2).unwrap_or(&0)];
        let n = ((b[0] as u32) << 16) | ((b[1] as u32) << 8) | b[2] as u32;
        out.push(T[(n >> 18) as usize & 63] as char);
        out.push(T[(n >> 12) as usize & 63] as char);
        out.push(if c.len() > 1 { T[(n >> 6) as usize & 63] as char } else { '=' });
        out.push(if c.len() > 2 { T[n as usize & 63] as char } else { '=' });
    }
    out
}

// ---------------------------------------------------------------- protocol

fn packet(ep: u16, payload: &[u8]) -> Vec<u8> {
    let mut v = Vec::with_capacity(4 + payload.len());
    v.extend_from_slice(&(payload.len() as u16).to_be_bytes());
    v.extend_from_slice(&ep.to_be_bytes());
    v.extend_from_slice(payload);
    v
}

fn relay(ep: u16, payload: &[u8]) -> Vec<u8> {
    let mut v = vec![0x01];
    v.extend_from_slice(&packet(ep, payload));
    v
}

fn cstr(b: &[u8]) -> String {
    let end = b.iter().position(|&c| c == 0).unwrap_or(b.len());
    String::from_utf8_lossy(&b[..end]).into_owned()
}

// Protocol numbers -> WatchType. Table: coredevices/mobileapp
// libpebble3 .../metadata/WatchHardwarePlatform.kt (protocolNumber -> watchType).
fn platform_name(hw: u8) -> &'static str {
    match hw {
        1..=6 | 254 | 255 => "aplite",
        7 | 8 | 10 | 252 | 253 => "basalt",
        9 | 11 | 251 => "chalk",
        12 | 14 | 248 | 250 => "diorite",
        15 | 246 => "flint",
        13 | 16..=18 | 243..=245 | 247 | 249 => "emery",
        19..=21 | 242 => "gabbro",
        _ => "unknown",
    }
}

// ---------------------------------------------------------------- session

struct Session {
    ws: Ws,
}

impl Session {
    fn open(host: &str) -> io::Result<Session> {
        Ok(Session { ws: Ws::connect(host)? })
    }

    /// Read next protocol message from the watch: (endpoint, payload). Answers
    /// the phone-version handshake like libpebble2's PebbleConnection does.
    fn next_watch(&mut self) -> io::Result<Option<(u16, Vec<u8>)>> {
        loop {
            let f = match self.ws.recv()? {
                Some(f) => f,
                None => return Ok(None),
            };
            if f.is_empty() {
                continue;
            }
            match f[0] {
                0x00 => {
                    if f.len() < 5 {
                        continue;
                    }
                    let ep = u16::from_be_bytes([f[3], f[4]]);
                    let payload = f[5..].to_vec();
                    if ep == EP_PHONE_VERSION && payload.first() == Some(&0) {
                        // AppVersionResponse (libpebble2 values)
                        let mut p = vec![0x01u8];
                        p.extend_from_slice(&0xFFFF_FFFFu32.to_be_bytes());
                        p.extend_from_slice(&0x8000_0000u32.to_be_bytes());
                        p.extend_from_slice(&50u32.to_be_bytes());
                        p.extend_from_slice(&[2, 3, 0, 0]);
                        p.extend_from_slice(&0xFFFF_FFFF_FFFF_FFFFu64.to_be_bytes());
                        self.ws.send(&relay(EP_PHONE_VERSION, &p))?;
                        continue;
                    }
                    return Ok(Some((ep, payload)));
                }
                0x02 => {
                    println!("[pkjs] {}", String::from_utf8_lossy(&f[1..]));
                }
                0x07 => {}
                _ => {}
            }
        }
    }
}

// ---------------------------------------------------------------- commands

fn cmd_ping(host: &str) -> io::Result<()> {
    let mut s = Session::open(host)?;
    s.ws.set_timeout(Some(Duration::from_secs(5)));
    // 1. handshake / version: WatchVersion request (ep 0x10, cmd 0)
    s.ws.send(&relay(EP_WATCH_VERSION, &[0x00]))?;
    let t0 = Instant::now();
    let mut got_version = false;
    while t0.elapsed() < Duration::from_secs(5) {
        match s.next_watch() {
            Ok(Some((EP_WATCH_VERSION, p))) if p.first() == Some(&1) && p.len() >= 48 => {
                let tag = cstr(&p[5..37]);
                let git = cstr(&p[37..45]);
                let hw = p[46];
                println!("watch firmware {} (git {}), platform {} ({})", tag, git, platform_name(hw), hw);
                got_version = true;
                break;
            }
            Ok(Some(_)) => {}
            Ok(None) => break,
            Err(e) if e.kind() == io::ErrorKind::WouldBlock || e.kind() == io::ErrorKind::TimedOut => break,
            Err(e) => return Err(e),
        }
    }
    if !got_version {
        eprintln!("no WatchVersion response");
        return Err(io::Error::new(io::ErrorKind::TimedOut, "no version"));
    }
    // 2. PingPong (ep 2001): cmd 0, cookie, idle=false
    let cookie: u32 = 0x1234_5678;
    let mut p = vec![0x00u8];
    p.extend_from_slice(&cookie.to_be_bytes());
    p.push(0x00);
    s.ws.send(&relay(EP_PING, &p))?;
    let t1 = Instant::now();
    while t1.elapsed() < Duration::from_secs(5) {
        match s.next_watch() {
            Ok(Some((EP_PING, q))) if q.first() == Some(&1) && q.len() >= 5 => {
                let c = u32::from_be_bytes([q[1], q[2], q[3], q[4]]);
                if c == cookie {
                    println!("pong");
                    return Ok(());
                }
            }
            Ok(Some(_)) => {}
            Ok(None) => break,
            Err(e) if e.kind() == io::ErrorKind::WouldBlock || e.kind() == io::ErrorKind::TimedOut => break,
            Err(e) => return Err(e),
        }
    }
    eprintln!("no pong");
    Err(io::Error::new(io::ErrorKind::TimedOut, "no pong"))
}

fn cmd_install(host: &str, path: &str) -> io::Result<()> {
    let pbw = fs::read(path)?;
    let mut s = Session::open(host)?;
    s.ws.set_timeout(Some(Duration::from_secs(60)));
    let mut frame = Vec::with_capacity(1 + pbw.len());
    frame.push(0x04);
    frame.extend_from_slice(&pbw);
    println!("installing {} ({} bytes) ...", path, pbw.len());
    s.ws.send(&frame)?;
    loop {
        match s.ws.recv()? {
            None => return Err(io::Error::new(io::ErrorKind::UnexpectedEof, "ws closed")),
            Some(f) if f.is_empty() => continue,
            Some(f) if f[0] == 0x05 && f.len() >= 5 => {
                let st = u32::from_be_bytes([f[1], f[2], f[3], f[4]]);
                if st == 0 {
                    println!("install ok");
                    return Ok(());
                }
                eprintln!("install failed (status {})", st);
                return Err(io::Error::new(io::ErrorKind::Other, "install failed"));
            }
            Some(f) if f[0] == 0x02 => {
                println!("[pkjs] {}", String::from_utf8_lossy(&f[1..]));
            }
            Some(_) => {}
        }
    }
}

fn cmd_log(host: &str, secs: u64) -> io::Result<()> {
    let mut s = Session::open(host)?;
    s.ws.set_timeout(Some(Duration::from_millis(500)));
    s.ws.send(&relay(EP_APP_LOGS, &[0x01]))?; // AppLogShippingControl enable
    let t0 = Instant::now();
    while t0.elapsed() < Duration::from_secs(secs) {
        match s.next_watch() {
            Ok(Some((EP_APP_LOGS, p))) if p.len() >= 40 => {
                let ts = u32::from_be_bytes([p[16], p[17], p[18], p[19]]);
                let level = p[20];
                let mlen = p[21] as usize;
                let line = u16::from_be_bytes([p[22], p[23]]);
                let file = cstr(&p[24..40]);
                let msg = String::from_utf8_lossy(&p[40..(40 + mlen).min(p.len())]).into_owned();
                println!("{} {:>3} {}:{} {}", ts, level, file, line, msg);
            }
            Ok(Some(_)) => {}
            Ok(None) => break,
            Err(e) if e.kind() == io::ErrorKind::WouldBlock || e.kind() == io::ErrorKind::TimedOut => {}
            Err(e) if e.kind() == io::ErrorKind::UnexpectedEof => break,
            Err(e) => return Err(e),
        }
    }
    Ok(())
}

fn cmd_shot(host: &str, out: &str) -> io::Result<()> {
    let mut s = Session::open(host)?;
    s.ws.set_timeout(Some(Duration::from_secs(10)));
    s.ws.send(&relay(EP_SCREENSHOT, &[0x00]))?; // ScreenshotRequest
    let mut data: Vec<u8> = Vec::new();
    let mut hdr: Option<(u32, usize, usize)> = None;
    let t0 = Instant::now();
    while t0.elapsed() < Duration::from_secs(30) {
        match s.next_watch() {
            Ok(Some((EP_SCREENSHOT, p))) => {
                data.extend_from_slice(&p);
                if hdr.is_none() && data.len() >= 13 {
                    let rc = data[0];
                    let ver = u32::from_be_bytes([data[1], data[2], data[3], data[4]]);
                    let w = u32::from_be_bytes([data[5], data[6], data[7], data[8]]) as usize;
                    let h = u32::from_be_bytes([data[9], data[10], data[11], data[12]]) as usize;
                    if rc != 0 {
                        return Err(io::Error::new(io::ErrorKind::Other, format!("screenshot error {}", rc)));
                    }
                    hdr = Some((ver, w, h));
                }
                if let Some((ver, w, h)) = hdr {
                    let need = match ver {
                        1 => (w * h) / 8,
                        2 => w * h,
                        _ => return Err(io::Error::new(io::ErrorKind::Other, "bad screenshot version")),
                    };
                    if data.len() >= 13 + need {
                        write_bmp(out, &data[13..13 + need], w, h, ver)?;
                        println!("{} {}x{} v{}", out, w, h, ver);
                        return Ok(());
                    }
                }
            }
            Ok(Some(_)) => {}
            Ok(None) => break,
            Err(e) if e.kind() == io::ErrorKind::WouldBlock || e.kind() == io::ErrorKind::TimedOut => break,
            Err(e) => return Err(e),
        }
    }
    Err(io::Error::new(io::ErrorKind::TimedOut, "incomplete screenshot"))
}

fn write_bmp(path: &str, px: &[u8], w: usize, h: usize, ver: u32) -> io::Result<()> {
    let row = (w * 3 + 3) & !3;
    let size = 54 + row * h;
    let mut o = Vec::with_capacity(size);
    o.extend_from_slice(b"BM");
    o.extend_from_slice(&(size as u32).to_le_bytes());
    o.extend_from_slice(&[0, 0, 0, 0]);
    o.extend_from_slice(&54u32.to_le_bytes());
    o.extend_from_slice(&40u32.to_le_bytes());
    o.extend_from_slice(&(w as i32).to_le_bytes());
    o.extend_from_slice(&(h as i32).to_le_bytes());
    o.extend_from_slice(&1u16.to_le_bytes());
    o.extend_from_slice(&24u16.to_le_bytes());
    o.extend_from_slice(&0u32.to_le_bytes());
    o.extend_from_slice(&((row * h) as u32).to_le_bytes());
    o.extend_from_slice(&[0x13, 0x0b, 0, 0]);
    o.extend_from_slice(&[0, 0, 0, 0]);
    o.extend_from_slice(&0u32.to_le_bytes()); // clrUsed
    o.extend_from_slice(&0u32.to_le_bytes()); // clrImportant
    for y in (0..h).rev() {
        let mut line = Vec::with_capacity(row);
        for x in 0..w {
            let (r, g, b) = if ver == 2 {
                let v = px[y * w + x];
                (((v >> 4) & 3) * 85, ((v >> 2) & 3) * 85, (v & 3) * 85)
            } else {
                let bit = (px[(y * w + x) / 8] >> ((y * w + x) % 8)) & 1;
                let v = bit * 255;
                (v, v, v)
            };
            line.push(b);
            line.push(g);
            line.push(r);
        }
        while line.len() < row {
            line.push(0);
        }
        o.extend_from_slice(&line);
    }
    fs::write(path, &o)
}

// ---------------------------------------------------------------- main

fn usage() -> ! {
    eprintln!("pbx — Pebble host CLI (gabbro, Dev Connection LAN)");
    eprintln!("usage: pbx <command> --phone <ip> [args]");
    eprintln!("  ping    --phone <ip>          handshake, print watch firmware, PingPong");
    eprintln!("  install --phone <ip> <pbw>    install a .pbw bundle");
    eprintln!("  log     --phone <ip> [secs]   stream APP_LOG + PKJS console (default 10s)");
    eprintln!("  shot    --phone <ip> <out.bmp> screenshot from the watch");
    process::exit(2);
}

fn main() {
    let a: Vec<String> = env::args().skip(1).collect();
    if a.is_empty() {
        usage();
    }
    let cmd = a[0].as_str();
    let mut phone = env::var("PBX_PHONE").ok();
    let mut rest: Vec<String> = Vec::new();
    let mut i = 1;
    while i < a.len() {
        if a[i] == "--phone" && i + 1 < a.len() {
            phone = Some(a[i + 1].clone());
            i += 2;
        } else {
            rest.push(a[i].clone());
            i += 1;
        }
    }
    let phone = match phone {
        Some(p) => if p.contains(':') { p } else { format!("{}:9000", p) },
        None => {
            eprintln!("--phone <ip> required (or PBX_PHONE)");
            process::exit(2);
        }
    };
    let r = match cmd {
        "ping" => cmd_ping(&phone),
        "install" => match rest.first() {
            Some(p) => cmd_install(&phone, p),
            None => usage(),
        },
        "log" => cmd_log(&phone, rest.first().and_then(|s| s.parse().ok()).unwrap_or(10)),
        "shot" => match rest.first() {
            Some(p) => cmd_shot(&phone, p),
            None => usage(),
        },
        _ => usage(),
    };
    if let Err(e) = r {
        eprintln!("pbx {}: {}", cmd, e);
        process::exit(1);
    }
}
