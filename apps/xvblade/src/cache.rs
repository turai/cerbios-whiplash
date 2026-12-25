// SPDX-License-Identifier: GPL-3.0-or-later
//! Image reads, kept off the network thread.
//!
//! A client asks for one datagram's worth at a time (up to ~1.4 KiB). Images are read in 256 KiB chunks, kept in memory, so most
//! requests are answered from there at once. A request whose chunk is not in
//! memory waits on that chunk while reader threads fetch it, and is answered by
//! the reader that brings it in; the network thread never waits for the disk,
//! so one slow read (a seek on a busy pool can take hundreds of ms) holds up
//! only the requests that need that chunk. Requests a client waits for are
//! read before read-ahead, and while requests for an image run in sequence the
//! next chunks are read ahead. ZFS has no asynchronous buffered reads (io_uring
//! would hand them to kernel worker threads too), so the readers are threads.

use std::collections::{HashMap, HashSet, VecDeque};
use std::fs::File;
use std::io;
use std::net::SocketAddrV4;
use std::sync::{Arc, Condvar, Mutex};
use std::thread;
use std::time::{Duration, Instant};

use crate::sys::FileAt;

pub const CHUNK: u64 = 256 * 1024;
const KEEP: usize = 64; // chunks kept in memory, all images together (16 MiB)
const AHEAD: u64 = 4; // chunks read ahead of a sequential stream (1 MiB)
// Reader threads: one per core (a CCI is decompressed in them), but never fewer
// than one console keeps busy, as they mostly wait for the disk: a read of its
// spans two chunks at most, and two more read ahead.
const READERS_MIN: usize = 4;
const READERS_MAX: usize = 16;
// Readers that may be reading ahead at once: the rest stay free for requests a
// client waits for, which would otherwise queue behind read-ahead when the
// pool is slow (a busy raidz takes up to ~800 ms for a chunk).
const AHEAD_READERS: usize = 2;

type Key = (u64, u64); // (image id, chunk index)

/// Where an image's bytes come from: a plain file, or a CCI decoded on the fly.
pub enum Source {
    File(File),
    Cci(crate::cci::Cci),
}

impl crate::title::ReadAt for Source {
    fn read_at(&self, buf: &mut [u8], offset: u64) -> io::Result<()> {
        Source::read_at(self, buf, offset)
    }
}

impl Source {
    fn read_at(&self, buf: &mut [u8], offset: u64) -> io::Result<()> {
        match self {
            Source::File(f) => f.read_exact_at(buf, offset),
            Source::Cci(c) => c.read_at(buf, offset),
        }
    }
}

/// An image as the cache sees it.
#[derive(Clone)]
pub struct Image {
    pub id: u64,
    pub source: Arc<Source>,
    pub size: u64, // bytes
}

/// A request waiting for its data. The reader that completes it calls the
/// responder with the data, or with None if the image could not be read.
pub struct Waiter {
    pub client: SocketAddrV4,
    pub request: Vec<u8>,
    pub major: u16,
    pub minor: u8,
    pub arrived: Instant,
    image: Image,
    offset: u64,
    length: usize,
}

impl Waiter {
    /// Same client, same tag: a resend of a request already waiting.
    fn same_request(&self, other: &Waiter) -> bool {
        self.client == other.client && crate::tag_of(&self.request) == crate::tag_of(&other.request)
    }
}

pub type Responder = dyn Fn(&Waiter, Option<&[u8]>) + Send + Sync;

struct Job {
    key: Key,
    source: Arc<Source>,
    length: usize,
}

#[derive(Default, Clone, Copy)]
pub struct Counters {
    pub disk_reads: u32,
    pub disk_time: Duration,
    pub deferred: u32, // requests that waited for a chunk
    pub deferred_time: Duration,
    pub deferred_worst: Duration,
    pub resends_joined: u32, // resends of a request already waiting, not queued twice
    pub ahead_reads: u32,    // of disk_reads, read-ahead
    pub ahead_used: u32,     // read-ahead chunks a request then needed
    pub ahead_wasted: u32,   // read-ahead chunks evicted without any request needing them
}

#[derive(Default)]
struct State {
    chunks: HashMap<Key, (Arc<Vec<u8>>, u64)>, // data, last use
    pending: HashMap<Key, Vec<Waiter>>,         // chunks queued or being read, and who waits for them
    demand: VecDeque<Job>,                     // chunks a client waits for
    ahead: VecDeque<Job>,                      // read-ahead
    clock: u64,
    last_chunk: HashMap<u64, u64>, // per image, the chunk of its last request
    ahead_running: usize,          // readers reading ahead now
    unused_ahead: HashSet<Key>,    // read-ahead chunks in memory no request has needed yet
    counters: Counters,
}

pub struct Cache {
    shared: Arc<(Mutex<State>, Condvar)>,
}

fn chunk_length(size: u64, index: u64) -> usize {
    (size - index * CHUNK).min(CHUNK) as usize
}

fn read_chunk(source: &Source, index: u64, length: usize) -> io::Result<Vec<u8>> {
    let mut data = vec![0u8; length];
    source.read_at(&mut data, index * CHUNK)?;
    Ok(data)
}

enum Assembled {
    Ready(Vec<u8>),
    Missing(u64), // first chunk not in memory
}

impl State {
    /// Copies the bytes from memory, if every chunk they span is there.
    fn assemble(&mut self, image: &Image, offset: u64, length: usize) -> Assembled {
        self.clock += 1;
        let mut out = vec![0u8; length];
        let end = offset + length as u64;
        let mut position = offset;
        while position < end {
            let index = position / CHUNK;
            let Some((data, used)) = self.chunks.get_mut(&(image.id, index)) else {
                return Assembled::Missing(index);
            };
            *used = self.clock;
            if self.unused_ahead.remove(&(image.id, index)) {
                self.counters.ahead_used += 1;
            }
            let start = (position - index * CHUNK) as usize;
            let take = ((end - position) as usize).min(data.len() - start);
            let at = (position - offset) as usize;
            out[at..at + take].copy_from_slice(&data[start..start + take]);
            position += take as u64;
        }
        Assembled::Ready(out)
    }

    /// Makes `waiter` wait for chunk `index`, queueing its read unless one is
    /// queued already (a queued read-ahead moves to the front).
    fn wait_for(&mut self, waiter: Waiter, index: u64) {
        let key = (waiter.image.id, index);
        if let Some(waiting) = self.pending.get_mut(&key) {
            if waiting.iter().any(|w| w.same_request(&waiter)) {
                self.counters.resends_joined += 1;
                return;
            }
            waiting.push(waiter);
            if let Some(k) = self.ahead.iter().position(|job| job.key == key) {
                let job = self.ahead.remove(k).expect("found");
                self.demand.push_front(job);
            }
            return;
        }
        let job = Job { key, source: waiter.image.source.clone(), length: chunk_length(waiter.image.size, index) };
        self.pending.insert(key, vec![waiter]);
        self.demand.push_back(job);
    }

    /// Queues the next chunks of a sequential stream: one that just moved on to
    /// the chunk after its last one. Scattered reads (GTA: ~4 KiB here and
    /// there, several requests within one chunk) get none: a MiB of read-ahead
    /// per jump would sit in front of the next real request on the disks.
    fn read_ahead(&mut self, image: &Image, end: u64) {
        if end == 0 {
            return; // a read of nothing at the start
        }
        let last = (end - 1) / CHUNK;
        let previous = self.last_chunk.insert(image.id, last);
        // By its end: the request that crosses into a chunk starts in the one before.
        if !previous.is_some_and(|p| last == p + 1) {
            return;
        }
        let chunks = image.size.div_ceil(CHUNK);
        for index in last + 1..=(last + AHEAD).min(chunks.saturating_sub(1)) {
            let key = (image.id, index);
            if self.chunks.contains_key(&key) || self.pending.contains_key(&key) {
                continue;
            }
            self.pending.insert(key, vec![]);
            self.ahead.push_back(Job { key, source: image.source.clone(), length: chunk_length(image.size, index) });
        }
    }

    fn evict(&mut self) {
        while self.chunks.len() > KEEP {
            let Some(oldest) = self.chunks.iter().min_by_key(|(_, (_, used))| *used).map(|(k, _)| *k) else {
                return;
            };
            self.chunks.remove(&oldest);
            if self.unused_ahead.remove(&oldest) {
                self.counters.ahead_wasted += 1;
            }
        }
    }
}

fn reader(shared: Arc<(Mutex<State>, Condvar)>, respond: Arc<Responder>) {
    let (lock, ready) = &*shared;
    loop {
        let (job, ahead) = {
            let mut state = lock.lock().unwrap();
            loop {
                if let Some(job) = state.demand.pop_front() {
                    break (job, false);
                }
                if state.ahead_running < AHEAD_READERS {
                    if let Some(job) = state.ahead.pop_front() {
                        state.ahead_running += 1;
                        break (job, true);
                    }
                }
                state = ready.wait(state).unwrap();
            }
        };
        let start = Instant::now();
        let data = read_chunk(&job.source, job.key.1, job.length);
        let took = start.elapsed();

        let mut answers: Vec<(Waiter, Option<Vec<u8>>)> = vec![];
        {
            let mut state = lock.lock().unwrap();
            state.counters.disk_reads += 1;
            state.counters.disk_time += took;
            let waiting = state.pending.remove(&job.key).unwrap_or_default();
            let read_ok = data.is_ok();
            if ahead {
                state.ahead_running -= 1;
                state.counters.ahead_reads += 1;
                if read_ok && waiting.is_empty() {
                    state.unused_ahead.insert(job.key);
                } else if read_ok {
                    state.counters.ahead_used += 1; // a request came for it while it was being read
                }
            }
            if let Ok(data) = data {
                let clock = state.clock;
                state.chunks.insert(job.key, (Arc::new(data), clock));
            }
            for waiter in waiting {
                if !read_ok {
                    answers.push((waiter, None));
                    continue;
                }
                match state.assemble(&waiter.image, waiter.offset, waiter.length) {
                    Assembled::Ready(bytes) => answers.push((waiter, Some(bytes))),
                    Assembled::Missing(index) => state.wait_for(waiter, index), // spans another chunk
                }
            }
            for (waiter, _) in &answers {
                let waited = waiter.arrived.elapsed();
                state.counters.deferred += 1;
                state.counters.deferred_time += waited;
                state.counters.deferred_worst = state.counters.deferred_worst.max(waited);
            }
            state.evict();
            if !state.demand.is_empty() || !state.ahead.is_empty() {
                ready.notify_all();
            }
        }
        for (waiter, bytes) in &answers {
            respond(waiter, bytes.as_deref());
        }
    }
}

impl Cache {
    pub fn new(respond: Arc<Responder>) -> Cache {
        let shared = Arc::new((Mutex::new(State::default()), Condvar::new()));
        let cores = thread::available_parallelism().map_or(READERS_MIN, |n| n.get());
        for _ in 0..cores.clamp(READERS_MIN, READERS_MAX) {
            let (shared, respond) = (shared.clone(), respond.clone());
            thread::spawn(move || reader(shared, respond));
        }
        Cache { shared }
    }

    /// The `length` bytes at `offset` of `image` if they are in memory; if not,
    /// the request is parked and a reader answers it later (None).
    pub fn read(&self, image: &Image, offset: u64, length: usize, client: SocketAddrV4, request: Vec<u8>, major: u16, minor: u8) -> Option<Vec<u8>> {
        let (lock, ready) = &*self.shared;
        let mut state = lock.lock().unwrap();
        let answer = match state.assemble(image, offset, length) {
            Assembled::Ready(bytes) => Some(bytes),
            Assembled::Missing(index) => {
                let waiter =
                    Waiter { client, request, major, minor, arrived: Instant::now(), image: image.clone(), offset, length };
                state.wait_for(waiter, index);
                None
            }
        };
        state.read_ahead(image, offset + length as u64);
        if !state.demand.is_empty() || !state.ahead.is_empty() {
            ready.notify_all();
        }
        answer
    }

    /// Counters since the last call.
    pub fn take_counters(&self) -> Counters {
        let mut state = self.shared.0.lock().unwrap();
        std::mem::take(&mut state.counters)
    }

    /// Forgets an image's chunks (it was replaced or removed).
    pub fn forget(&self, id: u64) {
        let mut state = self.shared.0.lock().unwrap();
        state.chunks.retain(|(image, _), _| *image != id);
        state.unused_ahead.retain(|(image, _)| *image != id);
        state.last_chunk.remove(&id);
    }
}
