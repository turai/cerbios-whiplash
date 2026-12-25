//! Screenshots (PNG) and videos (ffmpeg, which must be installed).

use crate::net::Stream;
use crate::protocol::{Picture, PAIRS_PER_SECOND};
use crate::sound::Player;
use std::io::{ErrorKind, Read, Write};
use std::net::{Ipv4Addr, TcpListener};
use std::path::{Path, PathBuf};
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

/// xdi-DATE-TIME.EXTENSION in the folder xdi was started in.
pub fn new_file(extension: &str) -> PathBuf {
    let now = chrono::Local::now().format("xdi-%Y%m%d-%H%M%S");
    (0..).map(|n| if n == 0 { format!("{now}.{extension}") } else { format!("{now}-{n}.{extension}") }.into()).find(|p: &PathBuf| !p.exists()).unwrap()
}

pub fn screenshot(picture: &Picture, path: &Path) -> Result<(), String> {
    let file = std::fs::File::create(path).map_err(|e| e.to_string())?;
    let mut encoder = png::Encoder::new(std::io::BufWriter::new(file), picture.width, picture.height);
    encoder.set_color(png::ColorType::Rgb);
    let rgb: Vec<u8> = picture.rgba.chunks_exact(4).flat_map(|p| [p[0], p[1], p[2]]).collect();
    let mut writer = encoder.write_header().map_err(|e| e.to_string())?;
    writer.write_image_data(&rgb).map_err(|e| e.to_string())
}

/// A video being written: a steady stream of frames and sound by the PC's
/// clock, whatever comes from the console, so that both stay together.
pub struct Recording {
    pub path: PathBuf,
    pub since: Instant,
    stop: Arc<AtomicBool>,
    thread: Option<JoinHandle<Result<(), String>>>,
}

impl Recording {
    pub fn start(stream: Arc<Mutex<Stream>>, player: Arc<Player>, wide: bool) -> Result<Recording, String> {
        let (width, height, fps) = {
            let s = stream.lock().unwrap();
            (s.picture.width, s.picture.height, s.status.as_ref().map_or(30, |s| s.fps.clamp(5, 60)))
        };
        if width == 0 {
            return Err("no picture yet".into());
        }
        let path = new_file("mp4");
        // ffmpeg reads the picture from its standard input and the sound from here.
        let sound = TcpListener::bind((Ipv4Addr::LOCALHOST, 0)).map_err(|e| e.to_string())?;
        let port = sound.local_addr().map_err(|e| e.to_string())?.port();
        let mut command = Command::new("ffmpeg");
        command
            .args(["-hide_banner", "-loglevel", "error", "-nostats"])
            .args(["-thread_queue_size", "64", "-f", "rawvideo", "-pix_fmt", "rgba", "-s", &format!("{width}x{height}"), "-r", &fps.to_string(), "-i", "pipe:0"])
            .args(["-thread_queue_size", "512", "-f", "s16le", "-ar", &PAIRS_PER_SECOND.to_string(), "-ac", "2", "-i", &format!("tcp://127.0.0.1:{port}")])
            // Twice the size: the video's colours have half the resolution, which would blur 240 lines.
            .args(["-vf", "scale=iw*2:ih*2:flags=lanczos", "-aspect", if wide { "16:9" } else { "4:3" }])
            .args(["-c:v", "libx264", "-preset", "veryfast", "-crf", "18", "-pix_fmt", "yuv420p", "-c:a", "aac", "-b:a", "192k"])
            .arg(&path)
            .stdin(Stdio::piped())
            .stdout(Stdio::null())
            .stderr(Stdio::piped());
        #[cfg(windows)]
        std::os::windows::process::CommandExt::creation_flags(&mut command, 0x0800_0000); // no console window
        let mut ffmpeg = command.spawn().map_err(|e| match e.kind() {
            ErrorKind::NotFound => "recording needs ffmpeg, which is not installed (or not in PATH)".to_string(),
            _ => format!("ffmpeg: {e}"),
        })?;
        let stop = Arc::new(AtomicBool::new(false));
        let since = Instant::now();
        player.record(true);
        let picture = ffmpeg.stdin.take().unwrap();
        let thread = std::thread::spawn({
            let stop = stop.clone();
            move || {
                let sound = std::thread::spawn({
                    let (stop, player) = (stop.clone(), player.clone());
                    move || write_sound(sound, &player, since, &stop)
                });
                write_frames(picture, &stream, (width, height, fps), since, &stop);
                stop.store(true, Ordering::Relaxed); // also when ffmpeg went away by itself
                let _ = sound.join();
                player.record(false);
                finish(&mut ffmpeg)
            }
        });
        Ok(Recording { path, since, stop, thread: Some(thread) })
    }

    /// ffmpeg gave up by itself (a full disk, a codec it lacks).
    pub fn ended(&self) -> bool {
        self.thread.as_ref().is_none_or(|t| t.is_finished())
    }

    /// Ends the video and waits until its file is complete.
    pub fn finish(mut self) -> Result<PathBuf, String> {
        self.end().map(|()| self.path.clone())
    }

    fn end(&mut self) -> Result<(), String> {
        self.stop.store(true, Ordering::Relaxed);
        self.thread.take().map_or(Ok(()), |t| t.join().unwrap_or_else(|_| Err("recording failed".into())))
    }
}

impl Drop for Recording {
    fn drop(&mut self) {
        let _ = self.end();
    }
}

fn finish(ffmpeg: &mut Child) -> Result<(), String> {
    let mut said = String::new();
    if let Some(mut errors) = ffmpeg.stderr.take() {
        let _ = errors.read_to_string(&mut said);
    }
    let status = ffmpeg.wait().map_err(|e| e.to_string())?;
    if status.success() {
        return Ok(());
    }
    eprint!("{said}");
    Err(format!("ffmpeg: {}", said.lines().next().unwrap_or("failed")))
}

fn write_frames(mut to: ChildStdin, stream: &Mutex<Stream>, (width, height, fps): (u32, u32, u32), since: Instant, stop: &AtomicBool) {
    let mut frame = Vec::new();
    for n in 0u64.. {
        let due = since + Duration::from_micros(n * 1_000_000 / fps as u64);
        std::thread::sleep(due.saturating_duration_since(Instant::now()));
        if stop.load(Ordering::Relaxed) {
            return;
        }
        let picture = &stream.lock().unwrap().picture;
        if (picture.width, picture.height) == (width, height) {
            frame.clone_from(&picture.rgba);
        } else if picture.width != 0 {
            // Another title with another size: fitted to the video's.
            frame.clear();
            for y in 0..height {
                let line = (y * picture.height / height * picture.width) as usize;
                for x in 0..width {
                    let at = (line + (x * picture.width / width) as usize) * 4;
                    frame.extend_from_slice(&picture.rgba[at..at + 4]);
                }
            }
        }
        if to.write_all(&frame).is_err() {
            return; // ffmpeg is gone
        }
    }
}

fn write_sound(listener: TcpListener, player: &Player, since: Instant, stop: &AtomicBool) {
    let _ = listener.set_nonblocking(true);
    let mut to = loop {
        match listener.accept() {
            Ok((to, _)) => break to,
            Err(_) if stop.load(Ordering::Relaxed) => return,
            Err(_) => std::thread::sleep(Duration::from_millis(5)),
        }
    };
    let _ = to.set_nonblocking(false);
    let slack = PAIRS_PER_SECOND as usize / 10;
    let mut written = 0;
    while !stop.load(Ordering::Relaxed) {
        let due = (since.elapsed().as_micros() as u64 * PAIRS_PER_SECOND as u64 / 1_000_000) as usize;
        let mut pairs = player.take_recorded((due + slack).saturating_sub(written));
        if written + pairs.len() + slack < due {
            pairs.resize(due - written, [0, 0]); // nothing comes: the console is silent or away
        }
        written += pairs.len();
        let bytes: Vec<u8> = pairs.iter().flatten().flat_map(|s| s.to_le_bytes()).collect();
        if to.write_all(&bytes).is_err() {
            return;
        }
        std::thread::sleep(Duration::from_millis(10));
    }
}
