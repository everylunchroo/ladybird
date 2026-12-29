/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Atomic.h>
#include <AK/Format.h>
#include <LibCore/BusyEventLoopWatch.h>

#include <AK/Windows.h>

namespace Core::BusyEventLoopWatch {

static constexpr u64 default_threshold_in_milliseconds = 5000;
static constexpr u64 longest_check_interval_in_milliseconds = 2500;
static constexpr u64 report_again_after_this_many_times_as_long = 4;

// NB: The library is loaded by the thread that goes on to run main().
static DWORD const s_main_thread_id = GetCurrentThreadId();

// When the event loop of the main thread last stopped waiting, as a tick count. Zero while it waits.
static Atomic<u64> s_working_since { 0 };
static Atomic<bool> s_started { false };
static Atomic<u64> s_threshold_in_milliseconds { default_threshold_in_milliseconds };
static Atomic<Function<void(AK::Duration)>*> s_report { nullptr };

static DWORD WINAPI watch(void*)
{
    u64 reported_turn = 0;
    u64 report_after = 0;
    for (;;) {
        auto const threshold = s_threshold_in_milliseconds.load();
        auto const step = threshold >= 2000 ? threshold / 2 : threshold / 4;
        Sleep(static_cast<DWORD>(max<u64>(1, min(longest_check_interval_in_milliseconds, step))));
        auto const working_since = s_working_since.load();
        auto const now = GetTickCount64();
        if (reported_turn != 0 && working_since != reported_turn) {
            dbgln("The main thread is back at its event loop, after about {} s of work.", (now - reported_turn) / 1000);
            reported_turn = 0;
        }
        if (working_since == 0)
            continue;
        if (working_since != reported_turn)
            report_after = threshold;
        auto const busy_for = now - working_since;
        if (busy_for < report_after)
            continue;
        reported_turn = working_since;
        report_after = busy_for * report_again_after_this_many_times_as_long;
        (*s_report.load())(AK::Duration::from_milliseconds(static_cast<i64>(busy_for)));
    }
    return 0;
}

void start(AK::Duration threshold, Function<void(AK::Duration)> report)
{
    // NB: The watch lasts as long as the process, and its thread may be in a report that a later call replaces, so
    //     what it calls is never freed.
    s_report.store(new Function<void(AK::Duration)>(move(report)));
    s_threshold_in_milliseconds.store(static_cast<u64>(max<i64>(1, threshold.to_milliseconds())));
    // What the thread did before this call is not held against the new threshold.
    s_working_since.store(0);
    if (s_started.exchange(true))
        return;
    if (auto thread = CreateThread(nullptr, 0, watch, nullptr, 0, nullptr))
        CloseHandle(thread);
    else
        dbgln("Unable to start the watch of the main thread's event loop: {}", Error::from_windows_error(GetLastError()));
}

static void start_with_defaults()
{
    start(AK::Duration::from_milliseconds(default_threshold_in_milliseconds), [](AK::Duration busy_for) {
        SYSTEMTIME now;
        GetLocalTime(&now);
        dbgln("At {:02}:{:02}:{:02} the main thread has worked for {} s without going back to its event loop. What it shows or answers is stuck for as long. Fork\\diagnose.ps1 prints what it is doing.", now.wHour, now.wMinute, now.wSecond, busy_for.to_seconds());
    });
}

void event_loop_will_wait()
{
    static thread_local bool const is_main_thread = GetCurrentThreadId() == s_main_thread_id;
    if (!is_main_thread)
        return;
    if (!s_started.load())
        start_with_defaults();
    s_working_since.store(0);
}

void event_loop_did_wait()
{
    static thread_local bool const is_main_thread = GetCurrentThreadId() == s_main_thread_id;
    if (!is_main_thread)
        return;
    s_working_since.store(max<u64>(1, GetTickCount64()));
}

}
