// SPDX-License-Identifier: GPL-3.0-or-later
//! Throughput statistics (-t): a line every 10 seconds while requests come in,
//! to tell a slow server from a slow network or client.

use crate::cache::Cache;
use std::collections::HashMap;
use std::net::SocketAddrV4;
use std::time::{Duration, Instant};

const EVERY: Duration = Duration::from_secs(10);

pub struct Stats {
    since: Instant,
    requests: u64,
    bytes: u64,
    busy: Duration,
    worst: Duration,
    queued: u64, // requests that were already waiting when the last one was done
    // Reads by (client, tag) and when they arrived, to time repeats: a
    // client sends a read again when no answer came in time (netiso: 200 ms).
    recent: HashMap<(SocketAddrV4, u32), Instant>,
    repeats: [u32; 3], // the repeat arrived <20 ms, 20-150 ms, 150 ms or more after the first
    skipped: u32,      // repeats left unanswered (they came right behind the first)
}

impl Stats {
    pub fn new() -> Stats {
        Stats::new_empty()
    }

    /// One request: `waited` is how long recv blocked for it, `took` the time
    /// the network thread spent on it (requests waiting for the disk are
    /// counted by the cache), `bytes` the data it asked for.
    pub fn record(&mut self, waited: Duration, took: Duration, bytes: u64) {
        self.requests += 1;
        self.bytes += bytes;
        self.busy += took;
        self.worst = self.worst.max(took);
        if waited < Duration::from_micros(20) {
            self.queued += 1;
        }
    }

    /// A read request arrived. A repeat arriving right after the first means
    /// the first was held up on its way here (both came together); one about
    /// a client timeout later means the first was answered and the answer was
    /// lost or late on its way back.
    pub fn read_arrived(&mut self, client: SocketAddrV4, tag: u32, arrived: Instant) {
        let Some(first) = self.recent.insert((client, tag), arrived) else { return };
        let gap = arrived - first;
        let bucket = if gap < Duration::from_millis(20) {
            0
        } else if gap < Duration::from_millis(150) {
            1
        } else {
            2
        };
        self.repeats[bucket] += 1;
        self.recent.insert((client, tag), first);
    }

    pub fn repeat_skipped(&mut self) {
        self.skipped += 1;
    }

    pub fn report_if_due(&mut self, cache: &Cache) {
        let elapsed = self.since.elapsed();
        if elapsed < EVERY {
            return;
        }
        let seconds = elapsed.as_secs_f64();
        let average = if self.requests > 0 { self.busy.as_micros() as u64 / self.requests } else { 0 };
        let c = cache.take_counters();
        let waited_average = if c.deferred > 0 { c.deferred_time.as_millis() as u32 / c.deferred } else { 0 };
        eprintln!(
            "xvblade: {:.0} s: {} requests ({:.0}/s), {:.2} MB/s; answering {:.0}% of the time, {} us each on average, {} us worst; \
             {:.0}% already queued; disk reads {} ({} ms in all, {} of them read-ahead; read-ahead used {}, evicted unused {}); requests that waited for the disk {} ({} ms on average, {} ms worst), \
             resends joining a read in progress {}; repeated reads {} (arrived with the first {}, 20-150 ms after {}, 150 ms or more after {}; {} left unanswered)",
            seconds,
            self.requests,
            self.requests as f64 / seconds,
            self.bytes as f64 / seconds / 1e6,
            self.busy.as_secs_f64() / seconds * 100.0,
            average,
            self.worst.as_micros(),
            if self.requests > 0 { self.queued as f64 / self.requests as f64 * 100.0 } else { 0.0 },
            c.disk_reads,
            c.disk_time.as_millis(),
            c.ahead_reads,
            c.ahead_used,
            c.ahead_wasted,
            c.deferred,
            waited_average,
            c.deferred_worst.as_millis(),
            c.resends_joined,
            self.repeats.iter().sum::<u32>(),
            self.repeats[0],
            self.repeats[1],
            self.repeats[2],
            self.skipped
        );
        let mut recent = std::mem::take(&mut self.recent);
        recent.retain(|_, first| first.elapsed() < Duration::from_secs(2));
        *self = Stats::new_empty();
        self.recent = recent;
    }

    fn new_empty() -> Stats {
        Stats {
            since: Instant::now(),
            requests: 0,
            bytes: 0,
            busy: Duration::ZERO,
            worst: Duration::ZERO,
            queued: 0,
            recent: HashMap::new(),
            repeats: [0; 3],
            skipped: 0,
        }
    }
}
