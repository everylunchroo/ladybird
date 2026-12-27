/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/Error.h>
#include <AK/Platform.h>
#include <AK/Vector.h>
#include <LibWebView/Export.h>

#if !defined(AK_OS_WINDOWS)
#    error "Only on Windows is a browser that the shell starts left without a standard error"
#endif

namespace WebView {

// A browser that the shell starts has no console, so what its processes report goes nowhere, and a fault that leaves
// no crash behind leaves nothing at all. If this process has no standard error, it gets one that appends to the file
// of the day in `directory`, and so do the processes it starts from then on, which inherit it. Files of earlier days
// are removed, except the newest ones.
//
// shortcut: a day's file has no size limit; rotate within the day if one ever grows too large.
WEBVIEW_API ErrorOr<void> write_standard_error_to_log_file_if_it_is_closed(StringView directory);

// The names among `names` to remove, so that `file_to_keep` and the newest of the others, `files_to_keep` in all,
// stay. The names start with their date, so the newest sort last.
WEBVIEW_API Vector<ByteString> log_files_to_remove(Vector<ByteString> names, StringView file_to_keep, size_t files_to_keep);

}
