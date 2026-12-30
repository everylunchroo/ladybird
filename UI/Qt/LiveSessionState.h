/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/Error.h>
#include <AK/Function.h>
#include <AK/HashMap.h>
#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <LibURL/Origin.h>
#include <LibURL/URL.h>
#include <LibWebView/BrowsingSession.h>
#include <UI/Qt/SessionStore.h>

namespace Ladybird {

class BrowserWindow;

struct LiveLocationEditState {
    String text;
    bool has_user_edited_text { false };
    bool focused { false };
    bool parked { false };
    bool url_is_hidden { false };
    int cursor_position { 0 };
    int selection_start { -1 };
    int selection_length { 0 };

    bool operator==(LiveLocationEditState const&) const = default;
};

struct LiveFindInPageState {
    bool open { false };
    String query;
    bool match_case { false };
    bool focused { false };
    int cursor_position { 0 };
    int selection_start { -1 };
    int selection_length { 0 };

    bool operator==(LiveFindInPageState const&) const = default;
};

struct LivePageDOMState {
    URL::Origin origin { URL::Origin::create_opaque() };
    URL::URL url;
    String state_json;

    bool operator==(LivePageDOMState const& other) const
    {
        return origin.is_same_origin(other.origin) && url == other.url && state_json == other.state_json;
    }
};

struct LiveTabState {
    SessionTabId tab_id { 0 };
    double zoom_level { 1.0 };
    bool zoom_is_per_tab { false };
    bool muted { false };
    Optional<String> last_mute_extension_id;
    Optional<LiveLocationEditState> location_edit;
    Optional<LiveFindInPageState> find_in_page;
    Optional<LivePageDOMState> dom_state;

    bool operator==(LiveTabState const&) const = default;
};

struct LiveWindowState {
    SessionWindowId window_id { 0 };
    bool minimized { false };
    bool user_fullscreen { false };
    bool always_on_top { false };
    bool sidebar_expanded { true };
    Optional<String> active_extension_side_panel_id;
    Vector<LiveTabState> tabs;

    bool operator==(LiveWindowState const&) const = default;
};

struct LiveSessionSnapshot {
    static constexpr u32 CURRENT_VERSION = 1;
    static constexpr i64 MAX_AGE_MILLISECONDS = 24LL * 60 * 60 * 1000;
    static constexpr i64 MAX_FUTURE_SKEW_MILLISECONDS = 60LL * 60 * 1000;

    u32 version { CURRENT_VERSION };
    i64 captured_at_unix_ms { 0 };
    bool is_restart { false };
    HashMap<SessionWindowId, LiveWindowState> windows;
    HashMap<SessionTabId, LiveTabState> tabs;
};

class LiveSessionState {
public:
    static constexpr int CAPTURE_DEADLINE_MS = 250;

    static ByteString sidecar_path(ByteString const& data_directory);

    static bool is_sensitive_field_metadata(StringView input_type, StringView autocomplete, StringView name, StringView id, StringView aria_label, StringView placeholder, StringView test_id);
    static Optional<String> sanitize_dom_state_json(StringView state_json, bool include_sensitive_fields);

    static bool add_window_if_persistable(LiveSessionSnapshot&, WebView::IsPrivate, Optional<SessionWindowId>, LiveWindowState);

    static ByteBuffer serialize_json(LiveSessionSnapshot const&, bool include_sensitive_fields = false);
    static Optional<LiveSessionSnapshot> deserialize_json(ReadonlyBytes json_bytes);

    static ErrorOr<void> save(ByteString const& data_directory, LiveSessionSnapshot const&, bool include_sensitive_fields = false);
    static Optional<LiveSessionSnapshot> load_and_consume(ByteString const& data_directory, bool follows_restart, bool restore_previous_session, Optional<UnixDateTime> now = {});

    static LiveSessionSnapshot capture_all_windows_sync(bool is_restart);
    static void capture_all_windows_async(ByteString data_directory, bool is_restart, bool include_sensitive_fields, Function<void()> on_complete);
};

}
