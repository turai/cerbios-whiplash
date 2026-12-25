//! Playing the console's sound, and handing it to the recorder.

use crate::protocol::PAIRS_PER_SECOND;
use cpal::traits::{DeviceTrait, HostTrait, StreamTrait};
use cpal::{FromSample, SampleFormat, SizedSample, StreamConfig};
use std::collections::VecDeque;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};

pub type Pair = [i16; 2];

/// Kept waiting before it is played: the network and the console's thread are not even.
const DELAY: usize = PAIRS_PER_SECOND as usize * 60 / 1000;
const TOO_MUCH: usize = DELAY * 4;
const GAP_MAX: u32 = PAIRS_PER_SECOND / 2; // a longer one is a new start, not loss
const LATE_MAX: u32 = PAIRS_PER_SECOND / 10; // further back: the console started over

#[derive(Default)]
struct Queue {
    pairs: VecDeque<Pair>,
    playing: bool, // enough came to begin
    next: Option<u32>,
    recorder: Option<VecDeque<Pair>>,
}

#[derive(Default)]
pub struct Player {
    queue: Mutex<Queue>,
    pub muted: AtomicBool,
}

impl Player {
    pub fn push(&self, position: u32, samples: &[u8]) {
        let mut q = self.queue.lock().unwrap();
        let lost = position.wrapping_sub(q.next.unwrap_or(position));
        if lost > u32::MAX / 2 {
            if lost > u32::MAX - LATE_MAX {
                return; // late
            }
        } else if lost <= GAP_MAX {
            for _ in 0..lost {
                q.add([0, 0]);
            }
        }
        q.next = Some(position.wrapping_add(samples.len() as u32 / 4));
        for p in samples.chunks_exact(4) {
            q.add([i16::from_le_bytes([p[0], p[1]]), i16::from_le_bytes([p[2], p[3]])]);
        }
        if q.pairs.len() > TOO_MUCH {
            let extra = q.pairs.len() - DELAY;
            q.pairs.drain(..extra);
        }
    }

    pub fn record(&self, on: bool) {
        self.queue.lock().unwrap().recorder = on.then(VecDeque::new);
    }

    /// Up to `most` recorded pairs.
    pub fn take_recorded(&self, most: usize) -> Vec<Pair> {
        let mut q = self.queue.lock().unwrap();
        q.recorder.as_mut().map(|r| r.drain(..r.len().min(most)).collect()).unwrap_or_default()
    }

    /// The next pair to play and how many wait behind it.
    fn next(q: &mut Queue) -> Pair {
        if !q.playing && q.pairs.len() >= DELAY {
            q.playing = true;
        }
        if !q.playing {
            return [0, 0];
        }
        q.pairs.pop_front().unwrap_or_else(|| {
            q.playing = false;
            [0, 0]
        })
    }
}

impl Queue {
    fn add(&mut self, pair: Pair) {
        self.pairs.push_back(pair);
        if let Some(recorder) = &mut self.recorder {
            if recorder.len() < PAIRS_PER_SECOND as usize {
                recorder.push_back(pair);
            }
        }
    }
}

/// The PC's sound output, at its own rate. It plays as long as the result is kept.
pub fn open(player: Arc<Player>) -> Result<cpal::Stream, String> {
    let device = cpal::default_host().default_output_device().ok_or("no sound output")?;
    let config = device.default_output_config().map_err(|e| e.to_string())?;
    let format = config.sample_format();
    let stream = match format {
        SampleFormat::F32 => build::<f32>(&device, config.into(), player),
        SampleFormat::I16 => build::<i16>(&device, config.into(), player),
        SampleFormat::I32 => build::<i32>(&device, config.into(), player),
        other => return Err(format!("sound output wants {other}")),
    }
    .map_err(|e| e.to_string())?;
    stream.play().map_err(|e| e.to_string())?;
    Ok(stream)
}

fn build<T: SizedSample + FromSample<f32>>(device: &cpal::Device, config: StreamConfig, player: Arc<Player>) -> Result<cpal::Stream, cpal::Error> {
    let step = PAIRS_PER_SECOND as f64 / config.sample_rate as f64;
    let channels = (config.channels as usize).max(1);
    let (mut now, mut next, mut place) = ([0i16; 2], [0i16; 2], 0f64);
    device.build_output_stream(
        config,
        move |out: &mut [T], _: &cpal::OutputCallbackInfo| {
            let mut q = player.queue.lock().unwrap();
            // The two clocks differ a little: play up to 0.5 % faster or slower to keep the delay.
            let off = (q.pairs.len() as f64 - DELAY as f64) / DELAY as f64;
            let step = step * (1.0 + (off * 0.005).clamp(-0.005, 0.005));
            let volume = if player.muted.load(Ordering::Relaxed) { 0.0 } else { 1.0 / 32768.0 };
            for frame in out.chunks_mut(channels) {
                place += step;
                while place >= 1.0 {
                    place -= 1.0;
                    now = next;
                    next = Player::next(&mut q);
                }
                let value = |c: usize| (now[c] as f32 + (next[c] as f32 - now[c] as f32) * place as f32) * volume;
                for (c, sample) in frame.iter_mut().enumerate() {
                    *sample = T::from_sample(match (channels, c) {
                        (1, _) => (value(0) + value(1)) / 2.0,
                        (_, 0 | 1) => value(c),
                        _ => 0.0,
                    });
                }
            }
        },
        |e| eprintln!("sound: {e}"),
        None,
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn lost_sound_is_silence_and_late_sound_is_dropped() {
        let p = Player::default();
        p.record(true);
        let two = [1, 0, 2, 0, 3, 0, 4, 0];
        p.push(100, &two);
        p.push(103, &two); // 102 is lost
        p.push(100, &two); // late
        assert_eq!(p.take_recorded(100), [[1, 2], [3, 4], [0, 0], [1, 2], [3, 4]]);
        p.push(90000, &two); // a long gap
        assert_eq!(p.take_recorded(100), [[1, 2], [3, 4]]);
        p.push(0, &two); // the console started over
        assert_eq!(p.take_recorded(100), [[1, 2], [3, 4]]);
    }
}
