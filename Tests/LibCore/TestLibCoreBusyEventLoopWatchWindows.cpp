/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Atomic.h>
#include <LibCore/BusyEventLoopWatch.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Timer.h>
#include <LibTest/TestCase.h>

#include <AK/Windows.h>

TEST_CASE(only_a_turn_of_the_event_loop_that_works_for_too_long_is_reported)
{
    static Atomic<int> s_reports { 0 };
    static Atomic<i64> s_reported_milliseconds { 0 };
    static constexpr int threshold_in_milliseconds = 500;
    Core::BusyEventLoopWatch::start(AK::Duration::from_milliseconds(threshold_in_milliseconds), [](AK::Duration busy_for) {
        s_reported_milliseconds = busy_for.to_milliseconds();
        ++s_reports;
    });

    // An event loop that waits for longer than the threshold is not busy.
    {
        Core::EventLoop event_loop;
        auto timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(threshold_in_milliseconds * 2), [&] { event_loop.quit(0); });
        timer->start();
        event_loop.exec();
    }
    EXPECT_EQ(s_reports.load(), 0);

    // One that works for longer is, and the report says for how long.
    {
        Core::EventLoop event_loop;
        event_loop.deferred_invoke([&] {
            Sleep(threshold_in_milliseconds * 3);
            event_loop.quit(0);
        });
        event_loop.exec();
    }
    EXPECT_EQ(s_reports.load(), 1);
    EXPECT(s_reported_milliseconds.load() >= threshold_in_milliseconds);
}
