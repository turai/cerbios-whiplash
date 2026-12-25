//! xdi: shows what an original Xbox with xdi.dll (plugins/xdi) is playing.
#![cfg_attr(all(windows, not(debug_assertions)), windows_subsystem = "windows")]

mod net;
mod protocol;
mod record;
mod sound;
mod view;

use net::Stream;
use record::Recording;
use sound::Player;
use std::net::IpAddr;
use std::path::Path;
use std::sync::atomic::Ordering;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};
use winit::application::ApplicationHandler;
use winit::dpi::LogicalSize;
use winit::event::{ElementState, WindowEvent};
use winit::event_loop::{ActiveEventLoop, ControlFlow, EventLoop};
use winit::keyboard::{Key, NamedKey};
use winit::window::{Fullscreen, Window, WindowId};

const USAGE: &str = "xdi [CONSOLE]             shows the console's picture and plays its sound
xdi --shot FILE [CONSOLE]  saves one picture as a PNG and ends, without a window

CONSOLE is its IP address. Without one, the first console on the network that answers.

Keys: S screenshot, R start/stop recording (needs ffmpeg), M mute, W 4:3 or 16:9,
      F full screen, Q or Esc quit. Files go to the folder xdi was started in.";

const MESSAGE_SECONDS: Duration = Duration::from_secs(5);

struct App {
    stream: Arc<Mutex<Stream>>,
    player: Arc<Player>,
    _sound: Option<cpal::Stream>,
    window: Option<(Arc<Window>, view::View)>,
    shown: u64,
    wide: Option<bool>, // W was pressed; else by the title's mode
    recording: Option<Recording>,
    message: Option<(String, Instant)>,
    title: String,
}

impl App {
    fn wide(&self) -> bool {
        // 480p games do not say which one they draw for; 720p and 1080i are always wide.
        self.wide.unwrap_or_else(|| {
            let s = self.stream.lock().unwrap();
            s.status.as_ref().is_some_and(|s| s.source.0 * 2 > s.source.1 * 3)
        })
    }

    fn say(&mut self, text: String) {
        eprintln!("{text}");
        self.message = Some((text, Instant::now()));
    }

    fn stop_recording(&mut self) {
        if let Some(recording) = self.recording.take() {
            match recording.finish() {
                Ok(path) => self.say(format!("saved {}", path.display())),
                Err(e) => self.say(e),
            }
        }
    }

    fn key(&mut self, key: &Key, events: &ActiveEventLoop) {
        let letter = match key {
            Key::Character(c) => c.to_lowercase(),
            Key::Named(NamedKey::Escape) => "q".into(),
            Key::Named(NamedKey::F11) => "f".into(),
            _ => return,
        };
        match letter.as_str() {
            "q" => events.exit(),
            "m" => {
                self.player.muted.fetch_xor(true, Ordering::Relaxed);
            }
            "w" => self.wide = Some(!self.wide()),
            "f" => {
                if let Some((window, _)) = &self.window {
                    window.set_fullscreen(if window.fullscreen().is_some() { None } else { Some(Fullscreen::Borderless(None)) });
                }
            }
            "s" => {
                let picture = self.stream.lock().unwrap().picture.clone();
                if picture.width == 0 {
                    return self.say("no picture yet".into());
                }
                let path = record::new_file("png");
                match record::screenshot(&picture, &path) {
                    Ok(()) => self.say(format!("saved {}", path.display())),
                    Err(e) => self.say(format!("{}: {e}", path.display())),
                }
            }
            "r" if self.recording.is_some() => self.stop_recording(),
            "r" => match Recording::start(self.stream.clone(), self.player.clone(), self.wide()) {
                Ok(recording) => self.recording = Some(recording),
                Err(e) => self.say(e),
            },
            _ => {}
        }
        self.update_title();
    }

    fn update_title(&mut self) {
        let mut parts = vec!["XDI".to_string()];
        if self.message.as_ref().is_some_and(|(_, at)| at.elapsed() > MESSAGE_SECONDS) {
            self.message = None;
        }
        if let Some((text, _)) = &self.message {
            parts.push(text.clone());
        }
        if let Some(recording) = &self.recording {
            let seconds = recording.since.elapsed().as_secs();
            parts.push(format!("RECORDING {}:{:02}", seconds / 60, seconds % 60));
        }
        {
            let s = self.stream.lock().unwrap();
            match (&s.console, &s.status) {
                (Some(console), Some(status)) => {
                    parts.push(console.to_string());
                    if let Some(problem) = status.problem() {
                        parts.push(problem.into());
                    } else {
                        parts.push(format!("{}x{} of {}x{}", s.picture.width, s.picture.height, status.source.0, status.source.1));
                        parts.push(format!("{:.0} fps", s.fps));
                        parts.push(format!("{:.2} MB/s", s.bytes_per_second / 1e6));
                        let how = if status.gpu_scaled { "" } else { ", shrunk by the CPU" };
                        parts.push(format!("{:.1} ms per frame{how}", status.encode_us as f32 / 1000.0));
                        parts.push(format!("{} KB free", status.free_kb));
                    }
                }
                _ => parts.push("looking for a console".into()),
            }
        }
        if self.player.muted.load(Ordering::Relaxed) {
            parts.push("muted".into());
        }
        let title = parts.join(" - ");
        if let (true, Some((window, _))) = (title != self.title, &self.window) {
            window.set_title(&title);
            self.title = title;
        }
    }
}

impl ApplicationHandler<()> for App {
    fn resumed(&mut self, events: &ActiveEventLoop) {
        if self.window.is_some() {
            return;
        }
        let attributes = Window::default_attributes().with_title("XDI").with_inner_size(LogicalSize::new(960, 720));
        let opened = events.create_window(attributes).map_err(|e| e.to_string()).and_then(|window| {
            let window = Arc::new(window);
            view::View::new(window.clone()).map(|view| (window, view))
        });
        match opened {
            Ok(window) => self.window = Some(window),
            Err(e) => {
                eprintln!("no window: {e}");
                events.exit();
            }
        }
    }

    // The network thread: a new frame, or a second went by.
    fn user_event(&mut self, _: &ActiveEventLoop, _: ()) {
        if self.recording.as_ref().is_some_and(|r| r.ended()) {
            self.stop_recording();
        }
        self.update_title();
        if let Some((window, _)) = &self.window {
            window.request_redraw();
        }
    }

    fn window_event(&mut self, events: &ActiveEventLoop, _: WindowId, event: WindowEvent) {
        match event {
            WindowEvent::CloseRequested => events.exit(),
            WindowEvent::KeyboardInput { event, .. } if event.state == ElementState::Pressed && !event.repeat => {
                self.key(&event.logical_key, events);
                if let Some((window, _)) = &self.window {
                    window.request_redraw();
                }
            }
            WindowEvent::Resized(size) => {
                if let Some((window, view)) = &mut self.window {
                    view.resize(size.width, size.height);
                    window.request_redraw();
                }
            }
            WindowEvent::RedrawRequested => {
                let aspect = if self.wide() { 16.0 / 9.0 } else { 4.0 / 3.0 };
                if let Some((_, view)) = &mut self.window {
                    let s = self.stream.lock().unwrap();
                    if s.frames != self.shown {
                        self.shown = s.frames;
                        view.update(&s.picture);
                    }
                    drop(s);
                    view.draw(aspect);
                }
            }
            _ => {}
        }
    }

    fn exiting(&mut self, _: &ActiveEventLoop) {
        self.stop_recording();
    }
}

fn shot(path: &Path, console: Option<IpAddr>) -> Result<(), String> {
    let stream = Arc::new(Mutex::new(Stream::default()));
    net::start(console, stream.clone(), Default::default(), || {}).map_err(|e| e.to_string())?;
    let start = Instant::now();
    loop {
        std::thread::sleep(Duration::from_millis(20));
        let s = stream.lock().unwrap();
        if s.picture.complete() {
            return record::screenshot(&s.picture, path);
        }
        if start.elapsed() > Duration::from_secs(15) {
            return Err(match &s.status {
                Some(status) => status.problem().unwrap_or("the picture did not arrive whole").into(),
                None => "no console answered (or it has another viewer)".to_string(),
            });
        }
    }
}

fn main() {
    let mut arguments: Vec<String> = std::env::args().skip(1).collect();
    let fail = |text: &str| -> ! {
        eprintln!("{text}");
        std::process::exit(1)
    };
    let picture = arguments.iter().position(|a| a == "--shot").map(|at| {
        if at + 1 >= arguments.len() {
            fail(USAGE);
        }
        arguments.remove(at);
        arguments.remove(at)
    });
    let console = match arguments.as_slice() {
        [] => None,
        [address] => Some(address.parse().unwrap_or_else(|_| fail(USAGE))),
        _ => fail(USAGE),
    };
    if let Some(path) = picture {
        return shot(Path::new(&path), console).unwrap_or_else(|e| fail(&e));
    }

    let events = EventLoop::new().unwrap_or_else(|e| fail(&e.to_string()));
    events.set_control_flow(ControlFlow::Wait);
    let (stream, player) = (Arc::new(Mutex::new(Stream::default())), Arc::new(Player::default()));
    let proxy = events.create_proxy();
    net::start(console, stream.clone(), player.clone(), move || {
        let _ = proxy.send_event(()); // fails once the window is closed
    })
    .unwrap_or_else(|e| fail(&e.to_string()));
    let sound = sound::open(player.clone()).map_err(|e| eprintln!("no sound: {e}")).ok();
    let mut app = App {
        stream,
        player,
        _sound: sound,
        window: None,
        shown: 0,
        wide: None,
        recording: None,
        message: None,
        title: String::new(),
    };
    if let Err(e) = events.run_app(&mut app) {
        fail(&e.to_string());
    }
}
