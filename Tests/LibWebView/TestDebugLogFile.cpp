/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibTest/TestCase.h>
#include <LibWebView/DebugLogFile.h>

TEST_CASE(the_newest_log_files_are_kept_along_with_the_one_in_use)
{
    Vector<ByteString> names { "2026-12-20.log", "2026-12-27.log", "2026-11-30.log", "2026-12-26.log" };

    // The file in use is kept whether or not it is the newest, and counts as one of those to keep.
    EXPECT_EQ(WebView::log_files_to_remove(names, "2026-12-27.log"sv, 3), (Vector<ByteString> { "2026-11-30.log" }));
    EXPECT_EQ(WebView::log_files_to_remove(names, "2026-11-30.log"sv, 2), (Vector<ByteString> { "2026-12-20.log", "2026-12-26.log" }));
    EXPECT_EQ(WebView::log_files_to_remove(names, "2026-12-28.log"sv, 1), (Vector<ByteString> { "2026-11-30.log", "2026-12-20.log", "2026-12-26.log", "2026-12-27.log" }));

    EXPECT(WebView::log_files_to_remove(names, "2026-12-27.log"sv, 4).is_empty());
    EXPECT(WebView::log_files_to_remove({}, "2026-12-27.log"sv, 10).is_empty());
}
