/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

use crate::decoder_error::DecoderErrorOr;
use crate::demuxer::ScanStateChangeHandler;
use crate::demuxer_scan_state::DemuxerScanState;
use crate::media_stream::{Availability, MediaStream};
use crate::time_ranges::TimeRanges;
use libcore_rust::event_loop_handle::EventLoopHandle;
use std::collections::VecDeque;
use std::sync::{Arc, Condvar, Mutex};
use std::thread::ThreadId;

pub type ScanFunction = Box<dyn FnMut(&Availability) -> DemuxerScanState + Send>;

const SCAN_POOL_MAX_THREADS: usize = 4;

struct ScanPool {
    queue: VecDeque<Arc<DemuxerScanThread>>,
    threads_started: usize,
}

static SCAN_POOL: Mutex<ScanPool> = Mutex::new(ScanPool {
    queue: VecDeque::new(),
    threads_started: 0,
});
static SCAN_POOL_CONDITION: Condvar = Condvar::new();

fn scan_pool_worker() {
    loop {
        let job = {
            let mut pool = SCAN_POOL.lock().unwrap();
            loop {
                if let Some(job) = pool.queue.pop_front() {
                    break job;
                }
                pool = SCAN_POOL_CONDITION.wait(pool).unwrap();
            }
        };
        job.run_pending_scans();
    }
}

fn ensure_scan_pool_worker() -> std::io::Result<()> {
    let mut pool = SCAN_POOL.lock().unwrap();
    while pool.threads_started < SCAN_POOL_MAX_THREADS {
        let thread = std::thread::Builder::new()
            .name(format!("Buffered Scan/{}", pool.threads_started))
            .spawn(scan_pool_worker);
        match thread {
            Ok(_) => {
                pool.threads_started += 1;
                // Spawn one worker on demand until the pool is saturated.
                if pool.queue.len() < pool.threads_started {
                    break;
                }
            }
            Err(error) if pool.threads_started == 0 => return Err(error),
            Err(_) => break,
        }
    }
    Ok(())
}

fn enqueue_scan_job(job: Arc<DemuxerScanThread>) {
    let mut pool = SCAN_POOL.lock().unwrap();
    if pool.threads_started < SCAN_POOL_MAX_THREADS && pool.queue.len() >= pool.threads_started {
        if std::thread::Builder::new()
            .name(format!("Buffered Scan/{}", pool.threads_started))
            .spawn(scan_pool_worker)
            .is_ok()
        {
            pool.threads_started += 1;
        }
    }
    pool.queue.push_back(job);
    SCAN_POOL_CONDITION.notify_one();
}

struct State {
    rescan_requested: bool,
    scheduled: bool,
    exit_requested: bool,
    handler_event_loop: Option<EventLoopHandle>,
}

struct RunnerState {
    scan: Option<ScanFunction>,
    last_dispatched_state: DemuxerScanState,
}

struct HandlerThreadState {
    handler_thread_id: Option<ThreadId>,
    main_thread_state: Arc<DemuxerScanState>,
    on_change: Option<Arc<ScanStateChangeHandler>>,
}

// Runs a demuxer's buffered scan on a shared bounded worker pool, rescanning whenever the stream's available data changes.
pub struct DemuxerScanThread {
    stream: Arc<dyn MediaStream>,

    mutex: Mutex<State>,
    runner: Mutex<RunnerState>,

    handler_thread_state: Mutex<HandlerThreadState>,
}

impl DemuxerScanThread {
    pub fn start(
        stream: Arc<dyn MediaStream>,
        initial_state: DemuxerScanState,
        scan: ScanFunction,
    ) -> DecoderErrorOr<Arc<Self>> {
        crate::decoder_try_alloc!(ensure_scan_pool_worker());

        let scan_thread = Arc::new(Self {
            stream,
            mutex: Mutex::new(State {
                rescan_requested: true,
                scheduled: false,
                exit_requested: false,
                handler_event_loop: None,
            }),
            runner: Mutex::new(RunnerState {
                scan: Some(scan),
                last_dispatched_state: DemuxerScanState::default(),
            }),
            handler_thread_state: Mutex::new(HandlerThreadState {
                handler_thread_id: None,
                main_thread_state: Arc::new(initial_state),
                on_change: None,
            }),
        });

        let observed_scan_thread = scan_thread.clone();
        scan_thread
            .stream
            .set_available_ranges_change_observer(Some(Box::new(move || {
                observed_scan_thread.request_rescan();
            })));

        scan_thread.schedule();
        Ok(scan_thread)
    }

    fn request_rescan(self: &Arc<Self>) {
        let should_enqueue = {
            let mut state = self.mutex.lock().unwrap();
            if state.exit_requested {
                return;
            }
            state.rescan_requested = true;
            if state.scheduled {
                false
            } else {
                state.scheduled = true;
                true
            }
        };
        if should_enqueue {
            enqueue_scan_job(self.clone());
        }
    }

    fn schedule(self: &Arc<Self>) {
        let should_enqueue = {
            let mut state = self.mutex.lock().unwrap();
            if state.exit_requested || !state.rescan_requested || state.scheduled {
                false
            } else {
                state.scheduled = true;
                true
            }
        };
        if should_enqueue {
            enqueue_scan_job(self.clone());
        }
    }

    pub fn shutdown(&self) {
        self.stream.set_available_ranges_change_observer(None);
        let is_scheduled = {
            let mut state = self.mutex.lock().unwrap();
            state.exit_requested = true;
            state.rescan_requested = false;
            state.scheduled
        };
        if !is_scheduled {
            self.runner.lock().unwrap().scan = None;
        }
    }

    pub fn main_thread_state(&self) -> Arc<DemuxerScanState> {
        let handler_thread_state = self.handler_thread_state.lock().unwrap();
        if let Some(handler_thread_id) = handler_thread_state.handler_thread_id {
            assert!(handler_thread_id == std::thread::current().id());
        }
        handler_thread_state.main_thread_state.clone()
    }

    pub fn set_change_handler(self: &Arc<Self>, event_loop: EventLoopHandle, handler: Option<ScanStateChangeHandler>) {
        {
            let mut handler_thread_state = self.handler_thread_state.lock().unwrap();
            if let Some(handler_thread_id) = handler_thread_state.handler_thread_id {
                assert!(handler_thread_id == std::thread::current().id());
            }
            handler_thread_state.handler_thread_id = Some(std::thread::current().id());
            handler_thread_state.on_change = handler.map(Arc::new);
        }

        {
            let mut state = self.mutex.lock().unwrap();
            state.handler_event_loop = Some(event_loop);
            // Deliver any state that was scanned before a home event loop existed.
            state.rescan_requested = true;
        }
        self.schedule();
    }

    fn run_pending_scans(self: Arc<Self>) {
        loop {
            let handler_event_loop = {
                let mut state = self.mutex.lock().unwrap();
                if state.exit_requested {
                    state.scheduled = false;
                    drop(state);
                    self.runner.lock().unwrap().scan = None;
                    return;
                }
                if !state.rescan_requested {
                    state.scheduled = false;
                    return;
                }
                state.rescan_requested = false;
                state.handler_event_loop.clone()
            };

            let mut runner = self.runner.lock().unwrap();
            let Some(scan) = runner.scan.as_mut() else {
                continue;
            };

            // Derive completeness from the same snapshot the scan uses, never from later stream state.
            // Changes during the scan request another pass through the availability observer.
            let availability = self.stream.availability();
            let mut new_state = scan(&availability);
            new_state.resource_is_complete = availability.is_closed && availability.all_bytes_are_available();

            if new_state == runner.last_dispatched_state {
                continue;
            }

            let Some(handler_event_loop) = handler_event_loop else {
                continue;
            };

            let scan_thread = self.clone();
            let dispatched_state = new_state.clone();
            let posted = handler_event_loop.deferred_invoke(move || {
                let on_change = {
                    let mut handler_thread_state = scan_thread.handler_thread_state.lock().unwrap();
                    handler_thread_state.main_thread_state = Arc::new(dispatched_state);
                    handler_thread_state.on_change.clone()
                };
                if let Some(on_change) = on_change {
                    // A scan only reports what is available. No data that was delivered is replaced by it.
                    on_change(&TimeRanges::default());
                }
            });
            if posted {
                runner.last_dispatched_state = new_state;
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::media_stream::{AvailableRangesChangeObserver, ByteRange, MediaStreamCursor};
    use ak::time::Duration;
    use libcore_rust::event_loop_handle::{EventLoop, EventLoopTask};
    use libcore_rust::test_support::{ManuallyPumpedEventLoop, TEST_TIME_LIMIT, TimeLimit};
    use std::sync::atomic::{AtomicUsize, Ordering};

    #[derive(Default)]
    struct ObservedStream {
        availability: Mutex<Availability>,
        observer: Mutex<Option<AvailableRangesChangeObserver>>,
    }

    impl ObservedStream {
        fn set_availability(&self, end: usize, is_closed: bool) {
            *self.availability.lock().unwrap() = Availability {
                byte_ranges: vec![ByteRange { start: 0, end }],
                expected_size: Some(100),
                is_closed,
            };
            if let Some(observer) = self.observer.lock().unwrap().as_ref() {
                observer();
            }
        }
    }

    impl MediaStream for ObservedStream {
        fn create_cursor(&self) -> Box<dyn MediaStreamCursor> {
            unreachable!()
        }

        fn availability(&self) -> Availability {
            self.availability.lock().unwrap().clone()
        }

        fn expected_size(&self) -> Option<u64> {
            self.availability.lock().unwrap().expected_size
        }

        fn is_closed(&self) -> bool {
            self.availability.lock().unwrap().is_closed
        }

        fn set_available_ranges_change_observer(&self, observer: Option<AvailableRangesChangeObserver>) {
            *self.observer.lock().unwrap() = observer;
        }
    }

    #[test]
    fn scans_are_delivered_to_the_handler_on_its_event_loop() {
        let event_loop = ManuallyPumpedEventLoop::create();
        let stream = Arc::new(ObservedStream::default());
        stream.set_availability(10, false);

        let scan_count = Arc::new(AtomicUsize::new(0));
        let counted_scans = scan_count.clone();
        let scan_thread = DemuxerScanThread::start(
            stream.clone(),
            DemuxerScanState::default(),
            Box::new(move |availability| {
                counted_scans.fetch_add(1, Ordering::SeqCst);
                DemuxerScanState {
                    duration: Duration::from_seconds(availability.byte_ranges[0].end as i64),
                    ..Default::default()
                }
            }),
        )
        .unwrap();
        assert_eq!(scan_thread.main_thread_state().duration, Duration::zero());

        // Nothing is delivered until there is an event loop to deliver it on.
        assert!(event_loop.pump_until(|| scan_count.load(Ordering::SeqCst) >= 1, TEST_TIME_LIMIT));
        assert_eq!(event_loop.pump(), 0);

        let change_count = Arc::new(AtomicUsize::new(0));
        let counted_changes = change_count.clone();
        scan_thread.set_change_handler(
            event_loop.handle(),
            Some(Box::new(move |_| {
                counted_changes.fetch_add(1, Ordering::SeqCst);
            })),
        );
        assert!(event_loop.pump_until(|| change_count.load(Ordering::SeqCst) == 1, TEST_TIME_LIMIT));
        let state = scan_thread.main_thread_state();
        assert_eq!(state.duration, Duration::from_seconds(10));
        assert!(!state.resource_is_complete);

        stream.set_availability(100, true);
        assert!(event_loop.pump_until(|| change_count.load(Ordering::SeqCst) == 2, TEST_TIME_LIMIT));
        let state = scan_thread.main_thread_state();
        assert_eq!(state.duration, Duration::from_seconds(100));
        assert!(state.resource_is_complete);

        // A scan that finds nothing new is not delivered.
        let scans_before = scan_count.load(Ordering::SeqCst);
        stream.set_availability(100, true);
        assert!(event_loop.pump_until(|| scan_count.load(Ordering::SeqCst) > scans_before, TEST_TIME_LIMIT));
        event_loop.pump_waiting_for_tasks(Duration::from_milliseconds(20));
        assert_eq!(change_count.load(Ordering::SeqCst), 2);

        scan_thread.shutdown();
        assert!(stream.observer.lock().unwrap().is_none());
    }

    // A loop that has gone away, which takes no task.
    struct GoneEventLoop {
        refused_post_count: AtomicUsize,
    }

    impl EventLoop for GoneEventLoop {
        fn post(&self, _: EventLoopTask) -> bool {
            self.refused_post_count.fetch_add(1, Ordering::SeqCst);
            false
        }

        fn post_after(&self, _: Duration, _: EventLoopTask) {}

        fn thread(&self) -> ThreadId {
            std::thread::current().id()
        }
    }

    #[test]
    fn a_scan_that_a_gone_event_loop_refused_is_delivered_to_the_next_one() {
        let stream = Arc::new(ObservedStream::default());
        stream.set_availability(10, false);
        let scan_thread = DemuxerScanThread::start(
            stream,
            DemuxerScanState::default(),
            Box::new(|availability| DemuxerScanState {
                duration: Duration::from_seconds(availability.byte_ranges[0].end as i64),
                ..Default::default()
            }),
        )
        .unwrap();

        let gone_event_loop = Arc::new(GoneEventLoop {
            refused_post_count: AtomicUsize::new(0),
        });
        scan_thread.set_change_handler(EventLoopHandle::new(gone_event_loop.clone()), Some(Box::new(|_| {})));
        let time_limit = TimeLimit::start();
        while gone_event_loop.refused_post_count.load(Ordering::SeqCst) == 0 {
            assert!(!time_limit.has_passed());
            std::thread::yield_now();
        }

        let event_loop = ManuallyPumpedEventLoop::create();
        let change_count = Arc::new(AtomicUsize::new(0));
        let counted_changes = change_count.clone();
        scan_thread.set_change_handler(
            event_loop.handle(),
            Some(Box::new(move |_| {
                counted_changes.fetch_add(1, Ordering::SeqCst);
            })),
        );
        assert!(event_loop.pump_until(|| change_count.load(Ordering::SeqCst) == 1, TEST_TIME_LIMIT));
        assert_eq!(scan_thread.main_thread_state().duration, Duration::from_seconds(10));

        scan_thread.shutdown();
    }
}
