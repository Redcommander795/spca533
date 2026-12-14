// spca533-cam: Userspace-Capture fuer Sunplus SPCA533 (USB 04fc:5330).
//
// Liest die Kamera per libusb (WinUSB/libusbK, gebunden mit Zadig) aus und
// stellt die JPEG-Bilder als MJPEG-Strom auf http://127.0.0.1:8080/video bereit.
// OBS kann diesen Strom als Quelle nehmen und per "Virtuelle Kamera" als
// Webcam fuer Teams, Zoom usw. ausgeben.
//
// Protokoll und Registerfolge: Linux gspca/sunplus.c (GPL-2.0), geprueft gegen
// einen usbmon-Mitschnitt derselben Kamera.
// UNGETESTET unter Windows: bitte Rueckmeldung bei Fehlern.

use libusb1_sys as ffi;
use rusb::{request_type, Context, DeviceHandle, Direction, Recipient, RequestType, UsbContext};
use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream};
use std::os::raw::c_void;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};
use std::{env, process, slice, thread};

const VID: u16 = 0x04fc;
const PID: u16 = 0x5330;
const EP_IN: u8 = 0x81;
const TMO: Duration = Duration::from_millis(500);

// Alt-Setting 6 = 896 Byte pro Paket (so hat es Linux gewaehlt).
const DEFAULT_ALT: u8 = 6;
const PKT_SIZE: usize = 896;
const PKTS_PER_XFER: usize = 32;
const NUM_XFERS: usize = 8;

// libusb-Konstanten (numerisch, damit es nicht auf Re-Exports ankommt)
const XFER_TYPE_ISO: u8 = 1;
const ST_CANCELLED: i32 = 3;
const ST_NO_DEVICE: i32 = 5;

static STOP: AtomicBool = AtomicBool::new(false);

// JPEG-Header (JFIF, DQT Qualitaet 85, SOF0 464x480 mit 2x2-Subsampling,
// Standard-Huffman, SOS). Breite/Hoehe werden bei Bedarf gepatcht.
static JPEG_HDR_464: [u8; 623] = [
    0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00, 0x00, 0x01,
    0x00, 0x01, 0x00, 0x00, 0xff, 0xdb, 0x00, 0x43, 0x00, 0x05, 0x03, 0x04, 0x04, 0x04, 0x03, 0x05,
    0x04, 0x04, 0x04, 0x05, 0x05, 0x05, 0x06, 0x07, 0x0c, 0x08, 0x07, 0x07, 0x07, 0x07, 0x0f, 0x0b,
    0x0b, 0x09, 0x0c, 0x11, 0x0f, 0x12, 0x12, 0x11, 0x0f, 0x11, 0x11, 0x13, 0x16, 0x1c, 0x17, 0x13,
    0x14, 0x1a, 0x15, 0x11, 0x11, 0x18, 0x21, 0x18, 0x1a, 0x1d, 0x1d, 0x1f, 0x1f, 0x1f, 0x13, 0x17,
    0x22, 0x24, 0x22, 0x1e, 0x24, 0x1c, 0x1e, 0x1f, 0x1e, 0xff, 0xdb, 0x00, 0x43, 0x01, 0x05, 0x05,
    0x05, 0x07, 0x06, 0x07, 0x0e, 0x08, 0x08, 0x0e, 0x1e, 0x14, 0x11, 0x14, 0x1e, 0x1e, 0x1e, 0x1e,
    0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e,
    0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e,
    0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0xff, 0xc0,
    0x00, 0x11, 0x08, 0x01, 0xe0, 0x01, 0xd0, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11,
    0x01, 0xff, 0xc4, 0x00, 0x1f, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09,
    0x0a, 0x0b, 0xff, 0xc4, 0x00, 0xb5, 0x10, 0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05,
    0x05, 0x04, 0x04, 0x00, 0x00, 0x01, 0x7d, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21,
    0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23,
    0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17,
    0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a,
    0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a,
    0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
    0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
    0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7,
    0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5,
    0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1,
    0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xff, 0xc4, 0x00, 0x1f, 0x01, 0x00, 0x03,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0xff, 0xc4, 0x00, 0xb5, 0x11, 0x00,
    0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01, 0x02, 0x77, 0x00,
    0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13,
    0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15,
    0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27,
    0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88,
    0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6,
    0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4,
    0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9,
    0xfa, 0xff, 0xda, 0x00, 0x0c, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3f, 0x00,
];

fn make_header(w: u16, h: u16) -> Vec<u8> {
    let mut v = JPEG_HDR_464.to_vec();
    let p = v
        .windows(2)
        .position(|x| x[0] == 0xff && x[1] == 0xc0)
        .expect("SOF0 nicht gefunden");
    v[p + 5] = (h >> 8) as u8;
    v[p + 6] = h as u8;
    v[p + 7] = (w >> 8) as u8;
    v[p + 8] = w as u8;
    v
}

// ---------------------------------------------------------------- Kamera --

struct Cam<'a> {
    h: &'a DeviceHandle<Context>,
}

impl<'a> Cam<'a> {
    // gspca reg_w_riv(req, index, value): Vendor-OUT ohne Daten
    fn w_riv(&self, req: u8, index: u16, value: u16) -> rusb::Result<()> {
        let rt = request_type(Direction::Out, RequestType::Vendor, Recipient::Device);
        self.h.write_control(rt, req, value, index, &[], TMO).map(|_| ())
    }

    // gspca reg_w_1(req, value, index, byte): Vendor-OUT mit einem Datenbyte
    fn w_1(&self, req: u8, value: u16, index: u16, byte: u8) -> rusb::Result<()> {
        let rt = request_type(Direction::Out, RequestType::Vendor, Recipient::Device);
        self.h.write_control(rt, req, value, index, &[byte], TMO).map(|_| ())
    }

    // gspca reg_r(req, index, 1): Vendor-IN, ein Byte
    fn r(&self, req: u8, index: u16) -> rusb::Result<u8> {
        let rt = request_type(Direction::In, RequestType::Vendor, Recipient::Device);
        let mut b = [0u8; 1];
        self.h.read_control(rt, req, 0, index, &mut b, TMO)?;
        Ok(b[0])
    }

    fn polling_data_ready(&self) -> rusb::Result<()> {
        for _ in 0..100 {
            if self.r(0x21, 0)? & 0x01 == 0 {
                break;
            }
            thread::sleep(Duration::from_millis(10));
        }
        Ok(())
    }

    fn wait_cmd_status(&self) -> rusb::Result<()> {
        for _ in 0..50 {
            if self.r(0x21, 1)? != 0 {
                self.w_1(0x21, 0, 1, 0)?;
                self.r(0x21, 1)?;
                self.polling_data_ready()?;
                break;
            }
            thread::sleep(Duration::from_millis(10));
        }
        Ok(())
    }

    // spca504B_SetSizeType, Zweig SPCA533
    fn set_size_type(&self, size: u8) -> rusb::Result<()> {
        self.w_riv(0x31, 0, 0)?;
        self.wait_cmd_status()?;
        self.polling_data_ready()?;
        self.w_1(0x24, 0, 8, 2)?; // type
        self.r(0x24, 8)?;
        self.w_1(0x25, 0, 4, size)?; // size
        self.r(0x25, 4)?;
        self.polling_data_ready()?;
        self.w_riv(0x31, 4, 0)?;
        self.wait_cmd_status()?;
        self.polling_data_ready()?;
        Ok(())
    }

    // sd_start + init_ctl_reg
    fn start(&self, size: u8) -> rusb::Result<()> {
        self.set_size_type(size)?;
        self.w_riv(0x31, 4, 0)?;
        self.wait_cmd_status()?;
        self.polling_data_ready()?;
        self.w_riv(0x00, 0x21ad, 0x00)?; // hue
        self.w_riv(0x00, 0x21ac, 0x01)?; // sat/hue
        self.w_riv(0x00, 0x21a3, 0x00)?; // gamma
        self.polling_data_ready()?;
        Ok(())
    }

    // sd_stopN
    fn stop(&self) -> rusb::Result<()> {
        self.w_riv(0x31, 0, 0)?;
        self.wait_cmd_status()?;
        self.polling_data_ready()?;
        Ok(())
    }
}

// ----------------------------------------------------- Frame-Zusammenbau --

struct Hub {
    m: Mutex<(u64, Option<Arc<Vec<u8>>>)>,
    cv: Condvar,
}

impl Hub {
    fn new() -> Hub {
        Hub { m: Mutex::new((0, None)), cv: Condvar::new() }
    }
    fn publish(&self, jpg: Vec<u8>) {
        let mut g = self.m.lock().unwrap();
        g.0 += 1;
        g.1 = Some(Arc::new(jpg));
        self.cv.notify_all();
    }
    fn latest(&self) -> Option<Arc<Vec<u8>>> {
        self.m.lock().unwrap().1.clone()
    }
    fn wait_next(&self, last: u64) -> Option<(u64, Arc<Vec<u8>>)> {
        let mut g = self.m.lock().unwrap();
        loop {
            if g.0 > last {
                if let Some(f) = &g.1 {
                    return Some((g.0, f.clone()));
                }
            }
            let (ng, to) = self.cv.wait_timeout(g, Duration::from_secs(5)).unwrap();
            g = ng;
            if to.timed_out() {
                return None;
            }
        }
    }
}

// Entspricht sd_pkt_scan (SPCA533) plus gspca-Frame-Logik.
struct Assembler {
    hdr: Vec<u8>,
    cur: Option<Vec<u8>>,
    expect: u8,
    bad: bool,
    hub: Arc<Hub>,
    frames: u64,
    dropped: u64,
}

impl Assembler {
    fn push(&mut self, d: &[u8]) {
        if d.len() < 2 {
            return;
        }
        let body: &[u8];
        if d[0] == 0xff {
            if d[1] != 0x01 {
                return; // Paket verwerfen
            }
            self.finish();
            let mut v = Vec::with_capacity(64 * 1024);
            v.extend_from_slice(&self.hdr);
            self.cur = Some(v);
            self.expect = 0;
            self.bad = false;
            if d.len() <= 16 {
                return;
            }
            body = &d[16..];
        } else {
            if self.cur.is_none() {
                return;
            }
            if d[0] != self.expect {
                self.bad = true; // Paketverlust: Frame wird verworfen
            }
            self.expect = if d[0] == 0xfe { 0 } else { d[0].wrapping_add(1) };
            body = &d[1..];
        }
        let cur = self.cur.as_mut().unwrap();
        for &b in body {
            cur.push(b);
            if b == 0xff {
                cur.push(0x00); // Byte-Stuffing wie im Treiber
            }
        }
    }

    fn finish(&mut self) {
        if let Some(mut v) = self.cur.take() {
            if self.bad || v.len() < self.hdr.len() + 1000 {
                self.dropped += 1;
                return;
            }
            v.extend_from_slice(&[0xff, 0xd9]);
            self.frames += 1;
            self.hub.publish(v);
        }
    }
}

// ----------------------------------------------------------- Isochron-USB --

struct Shared {
    asm: Assembler,
    alive: usize,
}

extern "system" fn iso_cb(t: *mut ffi::libusb_transfer) {
    unsafe {
        let sh = &mut *((*t).user_data as *mut Shared);
        let status = (*t).status as i32;
        if status == ST_CANCELLED || status == ST_NO_DEVICE || STOP.load(Ordering::SeqCst) {
            sh.alive -= 1;
            return;
        }
        let n = (*t).num_iso_packets as usize;
        for i in 0..n {
            let d = &*(*t).iso_packet_desc.as_ptr().add(i);
            if d.status == 0 && d.actual_length > 0 {
                let p = (*t).buffer.add(i * PKT_SIZE);
                let pkt = slice::from_raw_parts(p, d.actual_length as usize);
                sh.asm.push(pkt);
            }
        }
        if ffi::libusb_submit_transfer(t) != 0 {
            sh.alive -= 1;
        }
    }
}

// ------------------------------------------------------------ HTTP-Server --

fn serve(hub: Arc<Hub>, port: u16) {
    let l = match TcpListener::bind(("127.0.0.1", port)) {
        Ok(l) => l,
        Err(e) => {
            eprintln!("HTTP-Port {} nicht verfuegbar: {}", port, e);
            return;
        }
    };
    for s in l.incoming() {
        if let Ok(s) = s {
            let hub = hub.clone();
            thread::spawn(move || {
                let _ = client(s, hub);
            });
        }
    }
}

fn client(mut s: TcpStream, hub: Arc<Hub>) -> std::io::Result<()> {
    s.set_write_timeout(Some(Duration::from_secs(10)))?;
    let mut buf = [0u8; 2048];
    let n = s.read(&mut buf)?;
    let req = String::from_utf8_lossy(&buf[..n]).to_string();
    let path = req.split_whitespace().nth(1).unwrap_or("/").to_string();
    match path.as_str() {
        "/video" => {
            s.write_all(
                b"HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\n\
Cache-Control: no-cache\r\nConnection: close\r\n\r\n",
            )?;
            let mut last = 0u64;
            while let Some((seq, f)) = hub.wait_next(last) {
                last = seq;
                write!(s, "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: {}\r\n\r\n", f.len())?;
                s.write_all(&f)?;
                s.write_all(b"\r\n")?;
            }
        }
        "/snapshot.jpg" => match hub.latest() {
            Some(f) => {
                write!(
                    s,
                    "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
                    f.len()
                )?;
                s.write_all(&f)?;
            }
            None => s.write_all(b"HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\n\r\n")?,
        },
        _ => {
            let body = "<html><body style='background:#111;color:#eee;font-family:sans-serif'>\
<h3>spca533-cam</h3><img src='/video'></body></html>";
            write!(
                s,
                "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                body.len(),
                body
            )?;
        }
    }
    Ok(())
}

// ------------------------------------------------------------------- main --

fn arg_val(args: &[String], name: &str) -> Option<String> {
    args.iter().position(|a| a == name).and_then(|i| args.get(i + 1)).cloned()
}

fn die(msg: &str) -> ! {
    eprintln!("{}", msg);
    process::exit(1);
}

fn main() {
    let args: Vec<String> = env::args().collect();
    if args.iter().any(|a| a == "--help" || a == "-h") {
        println!(
            "spca533-cam [--size 464|320] [--port 8080] [--alt 6]\n\
             \x20           [--brightness -128..127] [--contrast 0..255] [--saturation 0..255]"
        );
        return;
    }
    let (w, h, size_code) = match arg_val(&args, "--size").as_deref() {
        Some("320") => (320u16, 240u16, 2u8),
        _ => (464u16, 480u16, 1u8),
    };
    let port: u16 = arg_val(&args, "--port").and_then(|v| v.parse().ok()).unwrap_or(8080);
    let alt: u8 = arg_val(&args, "--alt").and_then(|v| v.parse().ok()).unwrap_or(DEFAULT_ALT);

    ctrlc::set_handler(|| STOP.store(true, Ordering::SeqCst)).ok();

    let ctx = Context::new().unwrap_or_else(|e| die(&format!("libusb-Init fehlgeschlagen: {}", e)));
    let handle = ctx.open_device_with_vid_pid(VID, PID).unwrap_or_else(|| {
        die("Kamera 04fc:5330 nicht gefunden. Mit Zadig (Interface 0) an WinUSB oder libusbK gebunden?")
    });
    handle
        .claim_interface(0)
        .unwrap_or_else(|e| die(&format!("claim_interface(0) fehlgeschlagen: {}", e)));
    handle
        .set_alternate_setting(0, alt)
        .unwrap_or_else(|e| die(&format!("set_alternate_setting({}) fehlgeschlagen: {}", alt, e)));

    let cam = Cam { h: &handle };
    cam.start(size_code)
        .unwrap_or_else(|e| die(&format!("Start-Sequenz fehlgeschlagen: {}", e)));

    if let Some(v) = arg_val(&args, "--brightness").and_then(|v| v.parse::<i16>().ok()) {
        let _ = cam.w_riv(0x00, 0x21a7, (v as i8) as u8 as u16);
    }
    if let Some(v) = arg_val(&args, "--contrast").and_then(|v| v.parse::<u8>().ok()) {
        let _ = cam.w_riv(0x00, 0x21a8, v as u16);
    }
    if let Some(v) = arg_val(&args, "--saturation").and_then(|v| v.parse::<u8>().ok()) {
        let _ = cam.w_riv(0x00, 0x21ae, v as u16);
    }

    let hub = Arc::new(Hub::new());
    {
        let hub = hub.clone();
        thread::spawn(move || serve(hub, port));
    }

    let shared = Box::into_raw(Box::new(Shared {
        asm: Assembler {
            hdr: make_header(w, h),
            cur: None,
            expect: 0,
            bad: false,
            hub: hub.clone(),
            frames: 0,
            dropped: 0,
        },
        alive: 0,
    }));

    let mut xfers: Vec<*mut ffi::libusb_transfer> = Vec::new();
    unsafe {
        for _ in 0..NUM_XFERS {
            let t = ffi::libusb_alloc_transfer(PKTS_PER_XFER as i32);
            if t.is_null() {
                die("libusb_alloc_transfer fehlgeschlagen");
            }
            let total = PKT_SIZE * PKTS_PER_XFER;
            let buf: &'static mut [u8] = Box::leak(vec![0u8; total].into_boxed_slice());
            (*t).dev_handle = handle.as_raw();
            (*t).flags = 0;
            (*t).endpoint = EP_IN;
            (*t).transfer_type = XFER_TYPE_ISO;
            (*t).timeout = 0;
            (*t).length = total as i32;
            (*t).num_iso_packets = PKTS_PER_XFER as i32;
            (*t).buffer = buf.as_mut_ptr();
            (*t).callback = iso_cb;
            (*t).user_data = shared as *mut c_void;
            for i in 0..PKTS_PER_XFER {
                (*(*t).iso_packet_desc.as_mut_ptr().add(i)).length = PKT_SIZE as u32;
            }
            let r = ffi::libusb_submit_transfer(t);
            if r != 0 {
                eprintln!(
                    "Isochron-Submit fehlgeschlagen (libusb-Fehler {}). Bei -12/NOT_SUPPORTED: \
                     in Zadig libusbK statt WinUSB waehlen.",
                    r
                );
                ffi::libusb_free_transfer(t);
                break;
            }
            (*shared).alive += 1;
            xfers.push(t);
        }
    }
    if xfers.is_empty() {
        let _ = cam.stop();
        die("Kein Isochron-Transfer gestartet.");
    }

    println!("Stream laeuft: http://127.0.0.1:{}/  (Strom: /video)   Beenden mit Strg+C", port);
    let mut t0 = Instant::now();
    let mut f0 = 0u64;
    while !STOP.load(Ordering::SeqCst) {
        let _ = ctx.handle_events(Some(Duration::from_millis(200)));
        let (alive, frames, dropped) =
            unsafe { ((*shared).alive, (*shared).asm.frames, (*shared).asm.dropped) };
        if alive == 0 {
            eprintln!("Alle Transfers beendet (Kamera abgezogen?).");
            break;
        }
        if t0.elapsed() >= Duration::from_secs(1) {
            println!("{} fps ({} Frames, {} verworfen)", frames - f0, frames, dropped);
            f0 = frames;
            t0 = Instant::now();
        }
    }

    // Aufraeumen
    STOP.store(true, Ordering::SeqCst);
    unsafe {
        for t in &xfers {
            ffi::libusb_cancel_transfer(*t);
        }
        for _ in 0..50 {
            if (*shared).alive == 0 {
                break;
            }
            let _ = ctx.handle_events(Some(Duration::from_millis(100)));
        }
        if (*shared).alive == 0 {
            for t in &xfers {
                ffi::libusb_free_transfer(*t);
            }
            drop(Box::from_raw(shared));
        }
        // sonst: absichtlich nicht freigeben, libusb koennte noch schreiben
    }
    let _ = cam.stop();
    let _ = handle.set_alternate_setting(0, 0);
    let _ = handle.release_interface(0);
}
