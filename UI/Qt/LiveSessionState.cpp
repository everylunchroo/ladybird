/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/LexicalPath.h>
#include <AK/NumericLimits.h>
#include <AK/RefCounted.h>
#include <AK/StringBuilder.h>
#include <AK/TypeCasts.h>
#include <LibURL/Parser.h>
#include <UI/Qt/BrowserWindow.h>
#include <UI/Qt/LiveSessionState.h>
#include <UI/Qt/StringUtils.h>
#include <UI/Qt/Tab.h>
#include <UI/Qt/WebContentView.h>

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QSaveFile>
#include <QTimer>

namespace Ladybird {

static constexpr size_t MAX_SIDECAR_BYTES = 16 * MiB;
static constexpr size_t MAX_TAB_DOM_STATE_BYTES = 512 * KiB;

ByteString LiveSessionState::sidecar_path(ByteString const& data_directory)
{
    return LexicalPath::join(data_directory, "LiveSessionState.v1.json"sv).string();
}

static bool contains_sensitive_token(StringView value)
{
    if (value.is_empty())
        return false;

    auto is_alnum = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    };

    StringBuilder lower_builder;
    for (char c : value) {
        if (c >= 'A' && c <= 'Z')
            lower_builder.append(static_cast<char>(c - 'A' + 'a'));
        else
            lower_builder.append(c);
    }
    auto lower = lower_builder.string_view();

    auto matches_bounded = [&](StringView needle) {
        size_t pos = 0;
        while (pos <= lower.length()) {
            auto found = lower.find(needle, pos);
            if (!found.has_value())
                return false;
            auto start = *found;
            auto end = start + needle.length();
            bool left_ok = start == 0 || !is_alnum(lower[start - 1]);
            bool right_ok = end == lower.length() || !is_alnum(lower[end]);
            if (left_ok && right_ok)
                return true;
            pos = start + 1;
        }
        return false;
    };

    static constexpr StringView sensitive_tokens[] = {
        "otp"sv,
        "cvv"sv,
        "cvc"sv,
        "csc"sv,
        "one-time-code"sv,
        "one_time_code"sv,
        "onetimecode"sv,
        "passcode"sv,
        "password"sv,
        "passwd"sv,
        "card-number"sv,
        "card_number"sv,
        "cardnumber"sv,
        "credit-card"sv,
        "credit_card"sv,
        "creditcard"sv,
        "security-code"sv,
        "security_code"sv,
        "cc-number"sv,
        "cc-num"sv,
        "cc-exp"sv,
        "cc-csc"sv,
        "cc-cvv"sv,
        "cc-cvc"sv,
        "cc-name"sv,
        "ssn"sv,
    };

    for (auto token : sensitive_tokens) {
        if (matches_bounded(token))
            return true;
    }
    return false;
}

bool LiveSessionState::is_sensitive_field_metadata(StringView input_type, StringView autocomplete, StringView name, StringView id, StringView aria_label, StringView placeholder, StringView test_id)
{
    if (input_type.equals_ignoring_ascii_case("password"sv)
        || input_type.equals_ignoring_ascii_case("hidden"sv)
        || input_type.equals_ignoring_ascii_case("file"sv)) {
        return true;
    }

    if (!autocomplete.is_empty()) {
        for (auto token : autocomplete.split_view(' ')) {
            if (token.equals_ignoring_ascii_case("current-password"sv)
                || token.equals_ignoring_ascii_case("new-password"sv)
                || token.equals_ignoring_ascii_case("one-time-code"sv)
                || token.starts_with("cc-"sv, CaseSensitivity::CaseInsensitive)) {
                return true;
            }
        }
    }

    return contains_sensitive_token(name)
        || contains_sensitive_token(id)
        || contains_sensitive_token(aria_label)
        || contains_sensitive_token(placeholder)
        || contains_sensitive_token(test_id);
}

static bool sanitize_dom_document_object(JsonObject& doc_object, bool include_sensitive_fields)
{
    auto filter_fields = [&](StringView key) {
        auto maybe_array = doc_object.get_array(key);
        if (!maybe_array.has_value())
            return;
        JsonArray kept;
        for (auto const& value : maybe_array->values()) {
            if (!value.is_object())
                continue;
            auto const& field = value.as_object();
            auto type = field.get_string("type"sv).value_or(String {});
            if (type.bytes_as_string_view().is_one_of("hidden"sv, "file"sv, "submit"sv, "reset"sv, "button"sv, "image"sv))
                continue;
            if (!include_sensitive_fields) {
                auto loc = field.get_object("loc"sv);
                auto loc_type = loc.has_value() ? loc->get_string("type"sv).value_or(type) : type;
                auto name = loc.has_value() ? loc->get_string("name"sv).value_or(String {}) : String {};
                auto id = loc.has_value() ? loc->get_string("id"sv).value_or(String {}) : String {};
                auto aria = loc.has_value() ? loc->get_string("aria"sv).value_or(String {}) : String {};
                auto ph = loc.has_value() ? loc->get_string("ph"sv).value_or(String {}) : String {};
                auto testid = loc.has_value() ? loc->get_string("testid"sv).value_or(String {}) : String {};
                auto ac = field.get_string("ac"sv).value_or(String {});
                if (LiveSessionState::is_sensitive_field_metadata(loc_type, ac, name, id, aria, ph, testid))
                    continue;
            }
            kept.must_append(value);
        }
        if (kept.is_empty())
            doc_object.remove(key);
        else
            doc_object.set(key, move(kept));
    };

    filter_fields("fields"sv);
    if (!include_sensitive_fields) {
        if (auto active = doc_object.get_object("active"sv); active.has_value()) {
            auto loc_type = active->get_string("type"sv).value_or(String {});
            auto name = active->get_string("name"sv).value_or(String {});
            auto id = active->get_string("id"sv).value_or(String {});
            auto aria = active->get_string("aria"sv).value_or(String {});
            auto ph = active->get_string("ph"sv).value_or(String {});
            auto testid = active->get_string("testid"sv).value_or(String {});
            if (LiveSessionState::is_sensitive_field_metadata(loc_type, ""sv, name, id, aria, ph, testid))
                doc_object.remove("active"sv);
        }
    }

    if (auto iframes = doc_object.get_array("iframes"sv); iframes.has_value()) {
        JsonArray kept_iframes;
        for (auto const& value : iframes->values()) {
            if (!value.is_object())
                continue;
            JsonObject iframe_copy = value.as_object();
            if (auto child_state = iframe_copy.get_object("state"sv); child_state.has_value()) {
                JsonObject child_copy = *child_state;
                if (sanitize_dom_document_object(child_copy, include_sensitive_fields)) {
                    iframe_copy.set("state"sv, move(child_copy));
                    kept_iframes.must_append(move(iframe_copy));
                }
            }
        }
        if (kept_iframes.is_empty())
            doc_object.remove("iframes"sv);
        else
            doc_object.set("iframes"sv, move(kept_iframes));
    }

    return doc_object.has("scroll"sv)
        || doc_object.has("fields"sv)
        || doc_object.has("selects"sv)
        || doc_object.has("editables"sv)
        || doc_object.has("media"sv)
        || doc_object.has("scrollers"sv)
        || doc_object.has("iframes"sv)
        || doc_object.has("active"sv);
}

Optional<String> LiveSessionState::sanitize_dom_state_json(StringView state_json, bool include_sensitive_fields)
{
    if (state_json.is_empty() || state_json.length() > MAX_TAB_DOM_STATE_BYTES)
        return {};
    auto parsed = JsonValue::from_string(state_json);
    if (parsed.is_error() || !parsed.value().is_object())
        return {};

    JsonObject root = parsed.value().as_object();
    if (!sanitize_dom_document_object(root, include_sensitive_fields))
        return {};

    auto serialized = root.serialized();
    if (serialized.bytes().size() > MAX_TAB_DOM_STATE_BYTES)
        return {};
    return serialized;
}

bool LiveSessionState::add_window_if_persistable(LiveSessionSnapshot& snapshot, WebView::IsPrivate is_private, Optional<SessionWindowId> window_id, LiveWindowState state)
{
    if (is_private == WebView::IsPrivate::Yes || !window_id.has_value())
        return false;

    state.window_id = *window_id;
    for (auto const& tab : state.tabs)
        snapshot.tabs.set(tab.tab_id, tab);
    snapshot.windows.set(*window_id, move(state));
    return true;
}

static JsonObject serialize_origin(URL::Origin const& origin)
{
    JsonObject obj;
    if (origin.scheme().has_value())
        obj.set("scheme"sv, *origin.scheme());
    obj.set("host"sv, origin.host().serialize());
    if (origin.port().has_value())
        obj.set("port"sv, static_cast<u64>(*origin.port()));
    return obj;
}

static Optional<URL::Origin> deserialize_origin(JsonObject const& obj)
{
    auto scheme = obj.get_string("scheme"sv);
    auto host_string = obj.get_string("host"sv);
    if (!scheme.has_value() || !host_string.has_value())
        return {};
    if (!scheme->bytes_as_string_view().is_one_of("http"sv, "https"sv, "file"sv))
        return {};

    Optional<URL::Host> host;
    if (host_string->is_empty()) {
        if (*scheme != "file"sv)
            return {};
        host = URL::Host { String {} };
    } else {
        host = URL::Parser::parse_host(*host_string);
    }
    if (!host.has_value())
        return {};

    Optional<u16> port;
    if (auto raw_port = obj.get_integer<u64>("port"sv); raw_port.has_value()) {
        if (*raw_port > NumericLimits<u16>::max())
            return {};
        port = static_cast<u16>(*raw_port);
    }

    return URL::Origin { scheme.copy(), *host, port };
}

static JsonObject serialize_location_edit(LiveLocationEditState const& state)
{
    JsonObject obj;
    obj.set("text"sv, state.text);
    obj.set("has_user_edited_text"sv, state.has_user_edited_text);
    obj.set("focused"sv, state.focused);
    obj.set("parked"sv, state.parked);
    obj.set("url_is_hidden"sv, state.url_is_hidden);
    obj.set("cursor_position"sv, static_cast<i64>(state.cursor_position));
    obj.set("selection_start"sv, static_cast<i64>(state.selection_start));
    obj.set("selection_length"sv, static_cast<i64>(state.selection_length));
    return obj;
}

static Optional<LiveLocationEditState> deserialize_location_edit(JsonObject const& obj)
{
    auto text = obj.get_string("text"sv);
    if (!text.has_value())
        return {};
    LiveLocationEditState state;
    state.text = *text;
    state.has_user_edited_text = obj.get_bool("has_user_edited_text"sv).value_or(false);
    state.focused = obj.get_bool("focused"sv).value_or(false);
    state.parked = obj.get_bool("parked"sv).value_or(false);
    state.url_is_hidden = obj.get_bool("url_is_hidden"sv).value_or(false);
    state.cursor_position = static_cast<int>(obj.get_integer<i64>("cursor_position"sv).value_or(0));
    state.selection_start = static_cast<int>(obj.get_integer<i64>("selection_start"sv).value_or(-1));
    state.selection_length = static_cast<int>(obj.get_integer<i64>("selection_length"sv).value_or(0));
    return state;
}

static JsonObject serialize_find_in_page(LiveFindInPageState const& state)
{
    JsonObject obj;
    obj.set("open"sv, state.open);
    obj.set("query"sv, state.query);
    obj.set("match_case"sv, state.match_case);
    obj.set("focused"sv, state.focused);
    obj.set("cursor_position"sv, static_cast<i64>(state.cursor_position));
    obj.set("selection_start"sv, static_cast<i64>(state.selection_start));
    obj.set("selection_length"sv, static_cast<i64>(state.selection_length));
    return obj;
}

static Optional<LiveFindInPageState> deserialize_find_in_page(JsonObject const& obj)
{
    auto query = obj.get_string("query"sv);
    if (!query.has_value())
        return {};
    LiveFindInPageState state;
    state.open = obj.get_bool("open"sv).value_or(false);
    state.query = *query;
    state.match_case = obj.get_bool("match_case"sv).value_or(false);
    state.focused = obj.get_bool("focused"sv).value_or(false);
    state.cursor_position = static_cast<int>(obj.get_integer<i64>("cursor_position"sv).value_or(0));
    state.selection_start = static_cast<int>(obj.get_integer<i64>("selection_start"sv).value_or(-1));
    state.selection_length = static_cast<int>(obj.get_integer<i64>("selection_length"sv).value_or(0));
    return state;
}

ByteBuffer LiveSessionState::serialize_json(LiveSessionSnapshot const& snapshot, bool include_sensitive_fields)
{
    JsonObject root;
    root.set("version"sv, static_cast<u64>(snapshot.version));
    root.set("captured_at_unix_ms"sv, snapshot.captured_at_unix_ms);
    root.set("is_restart"sv, snapshot.is_restart);

    JsonArray windows_array;
    for (auto const& [window_id, window_state] : snapshot.windows) {
        JsonObject win_obj;
        win_obj.set("window_id"sv, window_id);
        win_obj.set("minimized"sv, window_state.minimized);
        win_obj.set("user_fullscreen"sv, window_state.user_fullscreen);
        win_obj.set("always_on_top"sv, window_state.always_on_top);
        win_obj.set("sidebar_expanded"sv, window_state.sidebar_expanded);
        if (window_state.active_extension_side_panel_id.has_value())
            win_obj.set("active_extension_side_panel_id"sv, *window_state.active_extension_side_panel_id);

        JsonArray tabs_array;
        for (auto const& tab : window_state.tabs) {
            JsonObject tab_obj;
            tab_obj.set("tab_id"sv, tab.tab_id);
            tab_obj.set("zoom_level"sv, tab.zoom_level);
            tab_obj.set("zoom_is_per_tab"sv, tab.zoom_is_per_tab);
            tab_obj.set("muted"sv, tab.muted);
            if (tab.last_mute_extension_id.has_value())
                tab_obj.set("last_mute_extension_id"sv, *tab.last_mute_extension_id);
            if (tab.location_edit.has_value())
                tab_obj.set("location_edit"sv, serialize_location_edit(*tab.location_edit));
            if (tab.find_in_page.has_value())
                tab_obj.set("find_in_page"sv, serialize_find_in_page(*tab.find_in_page));
            if (tab.dom_state.has_value() && !tab.dom_state->origin.is_opaque()) {
                if (auto sanitized = sanitize_dom_state_json(tab.dom_state->state_json, include_sensitive_fields); sanitized.has_value()) {
                    JsonObject dom_obj;
                    dom_obj.set("origin"sv, serialize_origin(tab.dom_state->origin));
                    dom_obj.set("url"sv, tab.dom_state->url.serialize());
                    dom_obj.set("state_json"sv, *sanitized);
                    tab_obj.set("dom_state"sv, move(dom_obj));
                }
            }
            tabs_array.must_append(move(tab_obj));
        }
        win_obj.set("tabs"sv, move(tabs_array));
        windows_array.must_append(move(win_obj));
    }

    root.set("windows"sv, move(windows_array));
    auto serialized = root.serialized();
    return MUST(ByteBuffer::copy(serialized.bytes()));
}

Optional<LiveSessionSnapshot> LiveSessionState::deserialize_json(ReadonlyBytes json_bytes)
{
    if (json_bytes.is_empty() || json_bytes.size() > MAX_SIDECAR_BYTES)
        return {};
    auto parsed = JsonValue::from_string(StringView { json_bytes });
    if (parsed.is_error() || !parsed.value().is_object())
        return {};

    auto const& root = parsed.value().as_object();
    auto version = root.get_integer<u64>("version"sv);
    if (!version.has_value() || *version != LiveSessionSnapshot::CURRENT_VERSION)
        return {};

    LiveSessionSnapshot snapshot;
    snapshot.version = static_cast<u32>(*version);
    snapshot.captured_at_unix_ms = root.get_integer<i64>("captured_at_unix_ms"sv).value_or(0);
    snapshot.is_restart = root.get_bool("is_restart"sv).value_or(false);

    auto windows_array = root.get_array("windows"sv);
    if (!windows_array.has_value())
        return snapshot;

    for (auto const& win_value : windows_array->values()) {
        if (!win_value.is_object())
            continue;
        auto const& win_obj = win_value.as_object();
        auto window_id = win_obj.get_integer<SessionWindowId>("window_id"sv);
        if (!window_id.has_value())
            continue;

        LiveWindowState window_state;
        window_state.window_id = *window_id;
        window_state.minimized = win_obj.get_bool("minimized"sv).value_or(false);
        window_state.user_fullscreen = win_obj.get_bool("user_fullscreen"sv).value_or(false);
        window_state.always_on_top = win_obj.get_bool("always_on_top"sv).value_or(false);
        window_state.sidebar_expanded = win_obj.get_bool("sidebar_expanded"sv).value_or(true);
        if (auto panel_id = win_obj.get_string("active_extension_side_panel_id"sv); panel_id.has_value() && !panel_id->is_empty())
            window_state.active_extension_side_panel_id = *panel_id;

        if (auto tabs_array = win_obj.get_array("tabs"sv); tabs_array.has_value()) {
            for (auto const& tab_value : tabs_array->values()) {
                if (!tab_value.is_object())
                    continue;
                auto const& tab_obj = tab_value.as_object();
                auto tab_id = tab_obj.get_integer<SessionTabId>("tab_id"sv);
                if (!tab_id.has_value())
                    continue;

                LiveTabState tab_state;
                tab_state.tab_id = *tab_id;
                tab_state.zoom_level = tab_obj.get_double_with_precision_loss("zoom_level"sv).value_or(1.0);
                tab_state.zoom_is_per_tab = tab_obj.get_bool("zoom_is_per_tab"sv).value_or(false);
                tab_state.muted = tab_obj.get_bool("muted"sv).value_or(false);
                if (auto mute_ext = tab_obj.get_string("last_mute_extension_id"sv); mute_ext.has_value())
                    tab_state.last_mute_extension_id = *mute_ext;
                if (auto loc_obj = tab_obj.get_object("location_edit"sv); loc_obj.has_value())
                    tab_state.location_edit = deserialize_location_edit(*loc_obj);
                if (auto find_obj = tab_obj.get_object("find_in_page"sv); find_obj.has_value())
                    tab_state.find_in_page = deserialize_find_in_page(*find_obj);
                if (auto dom_obj = tab_obj.get_object("dom_state"sv); dom_obj.has_value()) {
                    auto origin_obj = dom_obj->get_object("origin"sv);
                    auto url_str = dom_obj->get_string("url"sv);
                    auto state_json = dom_obj->get_string("state_json"sv);
                    if (origin_obj.has_value() && url_str.has_value() && state_json.has_value() && !state_json->is_empty() && state_json->bytes().size() <= MAX_TAB_DOM_STATE_BYTES) {
                        auto origin = deserialize_origin(*origin_obj);
                        auto parsed_url = URL::Parser::basic_parse(*url_str);
                        if (origin.has_value() && !origin->is_opaque() && parsed_url.has_value() && parsed_url->scheme().is_one_of("http"sv, "https"sv, "file"sv)) {
                            tab_state.dom_state = LivePageDOMState {
                                .origin = origin.release_value(),
                                .url = parsed_url.release_value(),
                                .state_json = *state_json,
                            };
                        }
                    }
                }
                snapshot.tabs.set(*tab_id, tab_state);
                window_state.tabs.append(move(tab_state));
            }
        }
        snapshot.windows.set(*window_id, move(window_state));
    }

    return snapshot;
}

ErrorOr<void> LiveSessionState::save(ByteString const& data_directory, LiveSessionSnapshot const& snapshot, bool include_sensitive_fields)
{
    if (data_directory.is_empty())
        return {};

    auto path = qstring_from_ak_string(sidecar_path(data_directory));
    QDir().mkpath(QFileInfo(path).absolutePath());
    auto json_bytes = serialize_json(snapshot, include_sensitive_fields);

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return Error::from_string_literal("Unable to open LiveSessionState sidecar for writing");
    file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    auto written = file.write(reinterpret_cast<char const*>(json_bytes.data()), static_cast<qint64>(json_bytes.size()));
    if (written != static_cast<qint64>(json_bytes.size())) {
        file.cancelWriting();
        return Error::from_string_literal("Unable to write LiveSessionState sidecar");
    }
    if (!file.commit())
        return Error::from_string_literal("Unable to commit LiveSessionState sidecar");
    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return {};
}

Optional<LiveSessionSnapshot> LiveSessionState::load_and_consume(ByteString const& data_directory, bool follows_restart, bool restore_previous_session, Optional<UnixDateTime> now)
{
    if (data_directory.is_empty())
        return {};

    auto path = qstring_from_ak_string(sidecar_path(data_directory));
    QFile file(path);
    if (!file.exists())
        return {};

    QByteArray contents;
    if (file.open(QIODevice::ReadOnly)) {
        if (file.size() <= static_cast<qint64>(MAX_SIDECAR_BYTES))
            contents = file.readAll();
        file.close();
    }
    // Always delete the sidecar once consumed so stale state cannot replay on a later launch.
    QFile::remove(path);

    if (!follows_restart && !restore_previous_session)
        return {};
    if (contents.isEmpty())
        return {};

    auto snapshot = deserialize_json({ reinterpret_cast<u8 const*>(contents.constData()), static_cast<size_t>(contents.size()) });
    if (!snapshot.has_value())
        return {};

    auto now_ms = now.value_or(UnixDateTime::now()).milliseconds_since_epoch();
    auto age_ms = now_ms - snapshot->captured_at_unix_ms;
    if (age_ms > LiveSessionSnapshot::MAX_AGE_MILLISECONDS || age_ms < -LiveSessionSnapshot::MAX_FUTURE_SKEW_MILLISECONDS)
        return {};

    return snapshot;
}

static LiveTabState capture_tab_chrome_sync(Tab& tab, SessionTabId session_tab_id)
{
    if (!tab.is_loaded()) {
        if (auto const& carried = tab.pending_live_state(); carried.has_value()) {
            LiveTabState state = *carried;
            state.tab_id = session_tab_id;
            return state;
        }
        LiveTabState state;
        state.tab_id = session_tab_id;
        return state;
    }

    LiveTabState state;
    state.tab_id = session_tab_id;
    state.zoom_level = tab.view().zoom_level();
    state.zoom_is_per_tab = tab.view().zoom_is_per_tab();
    state.muted = tab.view().page_mute_state() == Web::HTML::MuteState::Muted;
    state.last_mute_extension_id = tab.view().last_mute_extension_id();
    state.location_edit = tab.location_edit().capture_editing_state();
    state.find_in_page = tab.capture_find_in_page_state();
    return state;
}

static LiveWindowState capture_window_chrome_sync(BrowserWindow& window, SessionWindowId window_id)
{
    LiveWindowState state;
    state.window_id = window_id;
    state.minimized = window.isMinimized();
    state.user_fullscreen = window.is_user_fullscreen();
    state.always_on_top = window.is_always_on_top();
    state.sidebar_expanded = window.is_sidebar_expanded();
    state.active_extension_side_panel_id = window.active_extension_side_panel_id();

    for (int i = 0; i < window.tab_count(); ++i) {
        auto* tab = window.tab_at(i);
        if (!tab || !tab->session_tab_id().has_value())
            continue;
        state.tabs.append(capture_tab_chrome_sync(*tab, *tab->session_tab_id()));
    }
    return state;
}

LiveSessionSnapshot LiveSessionState::capture_all_windows_sync(bool is_restart)
{
    LiveSessionSnapshot snapshot;
    snapshot.version = LiveSessionSnapshot::CURRENT_VERSION;
    snapshot.captured_at_unix_ms = UnixDateTime::now().milliseconds_since_epoch();
    snapshot.is_restart = is_restart;

    for (auto* widget : QApplication::topLevelWidgets()) {
        auto* window = as_if<BrowserWindow>(widget);
        if (!window || !window->isVisible())
            continue;
        auto window_id = window->session_window_id();
        if (window->is_private() == WebView::IsPrivate::Yes || !window_id.has_value())
            continue;
        add_window_if_persistable(snapshot, window->is_private(), window_id, capture_window_chrome_sync(*window, *window_id));
    }
    return snapshot;
}

void LiveSessionState::capture_all_windows_async(ByteString data_directory, bool is_restart, bool include_sensitive_fields, Function<void()> on_complete)
{
    struct CaptureTarget {
        SessionWindowId window_id { 0 };
        size_t tab_index { 0 };
        SessionTabId tab_id { 0 };
        QPointer<Tab> tab;
    };

    struct CaptureContext final : public RefCounted<CaptureContext> {
        ByteString data_directory;
        LiveSessionSnapshot snapshot;
        bool include_sensitive_fields { false };
        size_t pending_captures { 0 };
        bool finished { false };
        QPointer<QTimer> deadline_timer;
        Function<void()> on_complete;
    };

    auto context = adopt_ref(*new CaptureContext);
    context->data_directory = move(data_directory);
    context->include_sensitive_fields = include_sensitive_fields;
    context->on_complete = move(on_complete);
    context->snapshot.version = LiveSessionSnapshot::CURRENT_VERSION;
    context->snapshot.captured_at_unix_ms = UnixDateTime::now().milliseconds_since_epoch();
    context->snapshot.is_restart = is_restart;

    Vector<CaptureTarget> targets;
    for (auto* widget : QApplication::topLevelWidgets()) {
        auto* window = as_if<BrowserWindow>(widget);
        if (!window || !window->isVisible())
            continue;
        auto window_id = window->session_window_id();
        if (window->is_private() == WebView::IsPrivate::Yes || !window_id.has_value())
            continue;

        auto window_state = capture_window_chrome_sync(*window, *window_id);
        size_t state_tab_index = 0;
        for (int i = 0; i < window->tab_count(); ++i) {
            auto* tab = window->tab_at(i);
            if (!tab || !tab->session_tab_id().has_value())
                continue;
            if (tab->is_loaded() && tab->view().view_id() != 0 && !tab->view().crash_overlay_active() && tab->url().scheme().is_one_of("http"sv, "https"sv, "file"sv)) {
                targets.append(CaptureTarget {
                    .window_id = *window_id,
                    .tab_index = state_tab_index,
                    .tab_id = *tab->session_tab_id(),
                    .tab = tab,
                });
            }
            ++state_tab_index;
        }
        add_window_if_persistable(context->snapshot, window->is_private(), window_id, move(window_state));
    }

    auto finish = [context]() {
        if (context->finished)
            return;
        context->finished = true;
        if (context->deadline_timer) {
            context->deadline_timer->stop();
            context->deadline_timer->deleteLater();
        }
        if (auto result = LiveSessionState::save(context->data_directory, context->snapshot, context->include_sensitive_fields); result.is_error())
            dbgln("Unable to save LiveSessionState sidecar: {}", result.error());
        if (auto callback = move(context->on_complete))
            callback();
    };

    if (targets.is_empty()) {
        finish();
        return;
    }

    context->pending_captures = targets.size();
    auto* deadline_timer = new QTimer();
    deadline_timer->setSingleShot(true);
    context->deadline_timer = deadline_timer;
    QObject::connect(deadline_timer, &QTimer::timeout, deadline_timer, [finish]() { finish(); });
    deadline_timer->start(CAPTURE_DEADLINE_MS);

    for (auto const& target : targets) {
        if (!target.tab || !target.tab->is_loaded()) {
            if (--context->pending_captures == 0)
                finish();
            continue;
        }
        target.tab->view().capture_live_page_state(include_sensitive_fields, [context, window_id = target.window_id, tab_index = target.tab_index, tab_id = target.tab_id, finish](Optional<URL::Origin> origin, Optional<URL::URL> url, Optional<String> state_json) {
            if (context->finished)
                return;
            if (origin.has_value() && !origin->is_opaque() && url.has_value() && state_json.has_value() && !state_json->is_empty()) {
                LivePageDOMState dom_state {
                    .origin = origin.release_value(),
                    .url = url.release_value(),
                    .state_json = state_json.release_value(),
                };
                if (auto window_it = context->snapshot.windows.find(window_id); window_it != context->snapshot.windows.end() && tab_index < window_it->value.tabs.size() && window_it->value.tabs[tab_index].tab_id == tab_id) {
                    window_it->value.tabs[tab_index].dom_state = dom_state;
                }
                if (auto tab_it = context->snapshot.tabs.find(tab_id); tab_it != context->snapshot.tabs.end()) {
                    tab_it->value.dom_state = move(dom_state);
                }
            }
            if (--context->pending_captures == 0)
                finish();
        });
    }
}

}
