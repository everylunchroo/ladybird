/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/LexicalPath.h>
#include <AK/QuickSort.h>
#include <LibCore/Directory.h>
#include <LibFileSystem/FileSystem.h>
#include <LibWebView/DebugLogFile.h>

#include <AK/Windows.h>
#include <fcntl.h>
#include <io.h>

namespace WebView {

static constexpr size_t log_files_to_keep = 10;
static constexpr u64 maximum_daily_log_bytes = 64 * MiB;
static constexpr auto log_file_extension = ".log"sv;

Vector<ByteString> log_files_to_remove(Vector<ByteString> names, StringView file_to_keep, size_t files_to_keep)
{
    names.remove_all_matching([&](auto const& name) { return name == file_to_keep; });
    quick_sort(names);
    auto others_to_keep = files_to_keep == 0 ? 0 : files_to_keep - 1;
    if (names.size() <= others_to_keep)
        return {};
    names.shrink(names.size() - others_to_keep);
    return names;
}

static ErrorOr<void> remove_old_log_files(ByteString const& directory, StringView file_to_keep)
{
    Vector<ByteString> names;
    TRY(Core::Directory::for_each_entry(directory, Core::DirIterator::SkipDots, [&](auto const& entry, auto const&) -> ErrorOr<IterationDecision> {
        if (entry.name.ends_with(log_file_extension))
            names.append(entry.name);
        return IterationDecision::Continue;
    }));
    for (auto const& name : log_files_to_remove(move(names), file_to_keep, log_files_to_keep)) {
        // A file that another browser still writes to stays; it goes on a later day.
        (void)FileSystem::remove(LexicalPath::join(directory, name).string(), FileSystem::RecursionMode::Disallowed);
    }
    return {};
}

static ErrorOr<void> append_standard_error_to(ByteString const& path)
{
    // NB: A handle that may only append has each write go to the end of the file as one step, so the processes that
    //     share the file don't write over each other.
    auto wide_path = TRY(to_wide_string(path));
    WIN32_FILE_ATTRIBUTE_DATA attributes {};
    if (GetFileAttributesExW(wide_path.data(), GetFileExInfoStandard, &attributes)) {
        u64 size = (static_cast<u64>(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow;
        if (size >= maximum_daily_log_bytes)
            return {};
    }
    auto* file = CreateFileW(wide_path.data(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return Error::from_windows_error();

    auto descriptor = _open_osfhandle(reinterpret_cast<intptr_t>(file), _O_APPEND | _O_WRONLY);
    if (descriptor < 0) {
        CloseHandle(file);
        return Error::from_errno(errno);
    }
    // NB: A stream of a process without a console has no descriptor to replace, so it is given one first.
    if (!freopen("NUL", "w", stderr) || _dup2(descriptor, _fileno(stderr)) != 0) {
        _close(descriptor);
        return Error::from_errno(errno);
    }
    _close(descriptor);
    setvbuf(stderr, nullptr, _IONBF, 0);
    SetStdHandle(STD_ERROR_HANDLE, reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stderr))));
    return {};
}

ErrorOr<void> write_standard_error_to_log_file_if_it_is_closed(StringView directory)
{
    auto* standard_error = GetStdHandle(STD_ERROR_HANDLE);
    if (standard_error && standard_error != INVALID_HANDLE_VALUE && GetFileType(standard_error) != FILE_TYPE_UNKNOWN)
        return {};

    (void)TRY(Core::Directory::create(directory, Core::Directory::CreateDirectories::Yes));

    SYSTEMTIME now;
    GetLocalTime(&now);
    auto name = ByteString::formatted("{:04}-{:02}-{:02}{}", now.wYear, now.wMonth, now.wDay, log_file_extension);
    TRY(remove_old_log_files(directory, name));
    TRY(append_standard_error_to(LexicalPath::join(directory, name).string()));

    // NB: The lines that follow start with the seconds of a clock that tells no time of day; this one ties them to it.
    dbgln("==== Ladybird process {} started on {:04}-{:02}-{:02} at {:02}:{:02}:{:02}.", GetCurrentProcessId(), now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    return {};
}

}
