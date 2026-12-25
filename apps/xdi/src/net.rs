//! The thread that asks the console for its stream and takes it in.

use crate::protocol::{hello, parse, Packet, Picture, Status, PORT};
use crate::sound::Player;
use std::net::{IpAddr, Ipv4Addr, SocketAddr, UdpSocket};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

const HELLO: Duration = Duration::from_secs(1);
const LOST: Duration = Duration::from_secs(4);

/// What the window shows and the recorder writes.
#[derive(Default)]
pub struct Stream {
    pub picture: Picture,
    pub frames: u64, // counts every change of the picture
    pub console: Option<IpAddr>,
    pub status: Option<Status>,
    pub fps: f32,
    pub bytes_per_second: f32,
}

pub fn start(target: Option<IpAddr>, stream: Arc<Mutex<Stream>>, player: Arc<Player>, wake: impl Fn() + Send + 'static) -> std::io::Result<()> {
    let socket = UdpSocket::bind((Ipv4Addr::UNSPECIFIED, 0))?;
    socket.set_broadcast(true)?;
    socket.set_read_timeout(Some(Duration::from_millis(200)))?;
    std::thread::spawn(move || run(socket, target, stream, player, wake));
    Ok(())
}

fn run(socket: UdpSocket, target: Option<IpAddr>, stream: Arc<Mutex<Stream>>, player: Arc<Player>, wake: impl Fn()) {
    let mut console: Option<SocketAddr> = None;
    let (mut asked, mut heard) = (None::<Instant>, Instant::now());
    let (mut since, mut frames, mut bytes) = (Instant::now(), 0u32, 0usize);
    let mut data = [0; 2048];
    loop {
        if console.is_some() && heard.elapsed() > LOST {
            console = None;
            let mut s = stream.lock().unwrap();
            s.console = None;
            s.status = None;
            drop(s);
            wake();
        }
        if asked.is_none_or(|at| at.elapsed() >= HELLO) {
            asked = Some(Instant::now());
            let to = console.unwrap_or_else(|| SocketAddr::new(target.unwrap_or(Ipv4Addr::BROADCAST.into()), PORT));
            let _ = socket.send_to(&hello(), to); // the network may be down for now
        }
        if since.elapsed() >= Duration::from_secs(1) {
            let seconds = since.elapsed().as_secs_f32();
            let mut s = stream.lock().unwrap();
            s.fps = frames as f32 / seconds;
            s.bytes_per_second = bytes as f32 / seconds;
            drop(s);
            (since, frames, bytes) = (Instant::now(), 0, 0);
            wake();
        }

        let (length, from) = match socket.recv_from(&mut data) {
            Ok(got) => got,
            Err(e) => {
                // Windows reports a console that is not there yet as an error at once.
                if !matches!(e.kind(), std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut) {
                    std::thread::sleep(Duration::from_millis(50));
                }
                continue;
            }
        };
        let Some(packet) = parse(&data[..length]) else { continue };
        if *console.get_or_insert(from) != from {
            continue; // another console
        }
        heard = Instant::now();
        bytes += length;
        match packet {
            Packet::Status(status) => {
                let mut s = stream.lock().unwrap();
                s.console = Some(from.ip());
                s.status = Some(status);
            }
            Packet::Video(video) => {
                let mut s = stream.lock().unwrap();
                s.picture.apply(&video);
                if video.last {
                    s.frames += 1;
                    frames += 1;
                    drop(s);
                    wake();
                }
            }
            Packet::Sound(position, samples) => player.push(position, samples),
        }
    }
}
