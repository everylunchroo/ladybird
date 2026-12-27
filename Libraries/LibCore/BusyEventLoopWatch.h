/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/Platform.h>
#include <AK/Time.h>
#include <LibCore/Export.h>

#if defined(AK_OS_WINDOWS)

// A process whose main thread works without going back to its event loop answers nothing: a page stays as it was last
// drawn, a window stops reacting. Nothing fails then, so nothing is reported. This watch reports it, from a thread of
// its own, while it lasts: after the threshold, and again each time it has lasted four times as long.
//
// shortcut: only the Windows event loop tells the watch when it waits; add the calls to another event loop to watch
//           its platform as well.
namespace Core::BusyEventLoopWatch {

// Watches the event loop of the process's main thread, from its next turn on. Without this call the watch starts by
// itself when that event loop first waits, with a threshold of five seconds and a line of debug output as the report.
// A later call replaces the threshold and the report of an earlier one.
CORE_API void start(AK::Duration threshold, Function<void(AK::Duration busy_for)> report);

// For an event loop: it is about to wait for events, or has stopped waiting.
void event_loop_will_wait();
void event_loop_did_wait();

}

#endif
