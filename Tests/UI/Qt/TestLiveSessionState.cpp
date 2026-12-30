/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/Time.h>
#include <LibTest/TestCase.h>
#include <LibURL/Parser.h>
#include <LibWebView/Settings.h>
#include <UI/Qt/LiveSessionState.h>
#include <UI/Qt/LocationEdit.h>
#include <UI/Qt/StringUtils.h>
#include <UI/Qt/Tab.h>

#include <QCoreApplication>
#include <QFile>
#include <QTemporaryDir>
#include <QWidget>

using namespace Ladybird;

namespace {

URL::URL parse_url(StringView raw_url)
{
    auto parsed = URL::Parser::basic_parse(raw_url);
    VERIFY(parsed.has_value());
    return parsed.release_value();
}

class NoOpSuggestionProvider final : public WebView::OmniboxSuggestionProvider {
public:
    AK_ALLOC_WITH_KMALLOC;

    virtual void query(WebView::AutocompleteQueryID, String, size_t) override { }
    virtual void cancel() override { }
};

LiveTabState make_rich_tab_state(SessionTabId tab_id, StringView url_str, StringView state_json)
{
    auto url = parse_url(url_str);
    LiveTabState tab;
    tab.tab_id = tab_id;
    tab.zoom_level = 1.25;
    tab.zoom_is_per_tab = true;
    tab.muted = true;
    tab.last_mute_extension_id = "ext-mute-1"_string;
    tab.location_edit = LiveLocationEditState {
        .text = "ladybird live restore"_string,
        .has_user_edited_text = true,
        .focused = true,
        .parked = false,
        .url_is_hidden = false,
        .cursor_position = 13,
        .selection_start = 9,
        .selection_length = 4,
    };
    tab.find_in_page = LiveFindInPageState {
        .open = true,
        .query = "session"_string,
        .match_case = true,
        .focused = false,
        .cursor_position = 7,
        .selection_start = 2,
        .selection_length = 3,
    };
    tab.dom_state = LivePageDOMState {
        .origin = url.origin(),
        .url = url,
        .state_json = MUST(String::from_utf8(state_json)),
    };
    return tab;
}

}

TEST_CASE(round_trip_json_serialization_and_sidecar_lifecycle)
{
    LiveSessionSnapshot snapshot;
    snapshot.version = LiveSessionSnapshot::CURRENT_VERSION;
    snapshot.captured_at_unix_ms = 1'780'000'000'000LL;
    snapshot.is_restart = true;

    LiveWindowState window;
    window.window_id = 42;
    window.minimized = false;
    window.user_fullscreen = true;
    window.always_on_top = true;
    window.sidebar_expanded = false;
    window.active_extension_side_panel_id = "sidebar-ext@example"_string;

    auto https_tab = make_rich_tab_state(
        101,
        "https://example.com:8443/article/1?draft=1"sv,
        R"({"v":1,"scroll":{"x":0,"y":640},"fields":[{"loc":{"tag":"textarea","id":"comment"},"type":"textarea","v":"hello world","ss":5,"se":5,"sd":"none"}]})"sv);
    auto file_tab = make_rich_tab_state(
        102,
        "file:///tmp/notes.html"sv,
        R"({"v":1,"scroll":{"x":12,"y":340}})"sv);
    file_tab.dom_state->origin = URL::Origin { "file"_string, URL::Host { String {} }, {} };
    file_tab.zoom_is_per_tab = false;
    file_tab.muted = false;
    file_tab.last_mute_extension_id.clear();

    auto opaque_tab = make_rich_tab_state(
        103,
        "https://sandboxed.example/frame"sv,
        R"({"v":1,"scroll":{"x":0,"y":10}})"sv);
    opaque_tab.dom_state->origin = URL::Origin::create_opaque();

    window.tabs.append(https_tab);
    window.tabs.append(file_tab);
    window.tabs.append(opaque_tab);
    EXPECT(LiveSessionState::add_window_if_persistable(snapshot, WebView::IsPrivate::No, 42, window));

    auto encoded = LiveSessionState::serialize_json(snapshot);
    auto decoded = LiveSessionState::deserialize_json(encoded.bytes());
    EXPECT(decoded.has_value());
    EXPECT_EQ(decoded->version, LiveSessionSnapshot::CURRENT_VERSION);
    EXPECT_EQ(decoded->captured_at_unix_ms, snapshot.captured_at_unix_ms);
    EXPECT_EQ(decoded->is_restart, true);
    EXPECT_EQ(decoded->windows.size(), 1u);
    EXPECT_EQ(decoded->tabs.size(), 3u);

    auto restored_window = decoded->windows.get(42);
    EXPECT(restored_window.has_value());
    EXPECT_EQ(restored_window->minimized, false);
    EXPECT_EQ(restored_window->user_fullscreen, true);
    EXPECT_EQ(restored_window->always_on_top, true);
    EXPECT_EQ(restored_window->sidebar_expanded, false);
    EXPECT_EQ(restored_window->active_extension_side_panel_id, Optional<String> { "sidebar-ext@example"_string });
    EXPECT_EQ(restored_window->tabs.size(), 3u);

    auto restored_https = decoded->tabs.get(101);
    EXPECT(restored_https.has_value());
    EXPECT_EQ(*restored_https, https_tab);

    auto restored_file = decoded->tabs.get(102);
    EXPECT(restored_file.has_value());
    EXPECT_EQ(*restored_file, file_tab);

    // Opaque origins must never persist DOM state.
    auto restored_opaque = decoded->tabs.get(103);
    EXPECT(restored_opaque.has_value());
    EXPECT(!restored_opaque->dom_state.has_value());

    QTemporaryDir temp_dir;
    EXPECT(temp_dir.isValid());
    auto data_dir = ak_byte_string_from_qstring(temp_dir.path());
    auto sidecar_qpath = qstring_from_ak_string(LiveSessionState::sidecar_path(data_dir));

    // Save + load_and_consume on restart deletes sidecar immediately.
    TRY_OR_FAIL(LiveSessionState::save(data_dir, snapshot));
    EXPECT(QFile::exists(sidecar_qpath));
    auto fresh_now = UnixDateTime::from_milliseconds_since_epoch(snapshot.captured_at_unix_ms + 5'000);
    auto loaded = LiveSessionState::load_and_consume(data_dir, /* follows_restart */ true, /* restore_previous_session */ false, fresh_now);
    EXPECT(loaded.has_value());
    EXPECT_EQ(loaded->tabs.size(), 3u);
    EXPECT(!QFile::exists(sidecar_qpath));
    EXPECT(!LiveSessionState::load_and_consume(data_dir, true, true, fresh_now).has_value());

    // Snapshots older than 24h are discarded and deleted.
    TRY_OR_FAIL(LiveSessionState::save(data_dir, snapshot));
    auto expired_now = UnixDateTime::from_milliseconds_since_epoch(snapshot.captured_at_unix_ms + LiveSessionSnapshot::MAX_AGE_MILLISECONDS + 1'000);
    EXPECT(!LiveSessionState::load_and_consume(data_dir, false, true, expired_now).has_value());
    EXPECT(!QFile::exists(sidecar_qpath));

    // When neither restart nor session restore is active, the sidecar is deleted without loading.
    TRY_OR_FAIL(LiveSessionState::save(data_dir, snapshot));
    EXPECT(!LiveSessionState::load_and_consume(data_dir, false, false, fresh_now).has_value());
    EXPECT(!QFile::exists(sidecar_qpath));
}

TEST_CASE(sensitive_field_filtering_blocks_secrets_and_nested_iframe_fields)
{
    EXPECT(LiveSessionState::is_sensitive_field_metadata("password"sv, ""sv, ""sv, ""sv, ""sv, ""sv, ""sv));
    EXPECT(LiveSessionState::is_sensitive_field_metadata("hidden"sv, ""sv, ""sv, ""sv, ""sv, ""sv, ""sv));
    EXPECT(LiveSessionState::is_sensitive_field_metadata("file"sv, ""sv, ""sv, ""sv, ""sv, ""sv, ""sv));
    EXPECT(LiveSessionState::is_sensitive_field_metadata("text"sv, "cc-number"sv, ""sv, ""sv, ""sv, ""sv, ""sv));
    EXPECT(LiveSessionState::is_sensitive_field_metadata("text"sv, "shipping one-time-code"sv, ""sv, ""sv, ""sv, ""sv, ""sv));
    EXPECT(LiveSessionState::is_sensitive_field_metadata("text"sv, ""sv, "card_cvv"sv, ""sv, ""sv, ""sv, ""sv));
    EXPECT(LiveSessionState::is_sensitive_field_metadata("text"sv, ""sv, ""sv, "otp-input"sv, ""sv, ""sv, ""sv));
    EXPECT(LiveSessionState::is_sensitive_field_metadata("text"sv, ""sv, ""sv, ""sv, "Security CVC"sv, ""sv, ""sv));
    EXPECT(!LiveSessionState::is_sensitive_field_metadata("text"sv, "email"sv, "user_email"sv, "email"sv, "Email"sv, "you@example.com"sv, "email-field"sv));
    EXPECT(!LiveSessionState::is_sensitive_field_metadata("search"sv, ""sv, "q"sv, "search"sv, "Search"sv, "Search docs"sv, ""sv));

    constexpr auto raw_dom_json = R"({
        "v": 1,
        "scroll": { "x": 0, "y": 120 },
        "fields": [
            { "loc": { "tag": "input", "type": "text", "name": "username" }, "type": "text", "v": "alice" },
            { "loc": { "tag": "input", "type": "password", "name": "pass" }, "type": "password", "v": "s3cr3t" },
            { "loc": { "tag": "input", "type": "hidden", "name": "csrf" }, "type": "hidden", "v": "tok" },
            { "loc": { "tag": "input", "type": "file", "name": "upload" }, "type": "file", "v": "a.txt" },
            { "loc": { "tag": "input", "type": "text", "name": "card" }, "type": "text", "ac": "cc-number", "v": "4111" },
            { "loc": { "tag": "input", "type": "text", "id": "otp_code" }, "type": "text", "v": "123456" },
            { "loc": { "tag": "input", "type": "text", "name": "cvc" }, "type": "text", "v": "999" }
        ],
        "active": { "tag": "input", "type": "password", "name": "pass" },
        "iframes": [
            {
                "loc": { "tag": "iframe", "id": "checkout" },
                "state": {
                    "fields": [
                        { "loc": { "tag": "input", "type": "text", "name": "note" }, "type": "text", "v": "leave at door" },
                        { "loc": { "tag": "input", "type": "text", "name": "cvv" }, "type": "text", "v": "321" }
                    ]
                }
            }
        ]
    })"sv;

    auto sanitized = LiveSessionState::sanitize_dom_state_json(raw_dom_json, /* include_sensitive_fields */ false);
    EXPECT(sanitized.has_value());
    auto parsed = TRY_OR_FAIL(JsonValue::from_string(*sanitized));
    auto const& root = parsed.as_object();
    EXPECT(!root.has("active"sv));

    auto fields = root.get_array("fields"sv);
    EXPECT(fields.has_value());
    EXPECT_EQ(fields->size(), 1u);
    EXPECT_EQ(fields->at(0).as_object().get_string("v"sv), Optional<String> { "alice"_string });

    auto iframes = root.get_array("iframes"sv);
    EXPECT(iframes.has_value());
    EXPECT_EQ(iframes->size(), 1u);
    auto iframe_fields = iframes->at(0).as_object().get_object("state"sv)->get_array("fields"sv);
    EXPECT(iframe_fields.has_value());
    EXPECT_EQ(iframe_fields->size(), 1u);
    EXPECT_EQ(iframe_fields->at(0).as_object().get_string("v"sv), Optional<String> { "leave at door"_string });

    // Even when include_sensitive_fields is true, hidden and file inputs are still excluded.
    auto with_sensitive = LiveSessionState::sanitize_dom_state_json(raw_dom_json, /* include_sensitive_fields */ true);
    EXPECT(with_sensitive.has_value());
    auto parsed_sensitive = TRY_OR_FAIL(JsonValue::from_string(*with_sensitive));
    EXPECT_EQ(parsed_sensitive.as_object().get_array("fields"sv)->size(), 5u);
    EXPECT(parsed_sensitive.as_object().has("active"sv));
}

TEST_CASE(private_windows_are_never_persisted)
{
    LiveSessionSnapshot snapshot;
    LiveWindowState private_window;
    private_window.window_id = 7;
    private_window.always_on_top = true;
    private_window.tabs.append(make_rich_tab_state(700, "https://private.example/secret"sv, R"({"v":1,"scroll":{"x":0,"y":50}})"sv));

    EXPECT(!LiveSessionState::add_window_if_persistable(snapshot, WebView::IsPrivate::Yes, 7, private_window));
    EXPECT(snapshot.windows.is_empty());
    EXPECT(snapshot.tabs.is_empty());

    // Windows without a SessionWindowId are also excluded.
    EXPECT(!LiveSessionState::add_window_if_persistable(snapshot, WebView::IsPrivate::No, {}, private_window));
    EXPECT(snapshot.windows.is_empty());
    EXPECT(snapshot.tabs.is_empty());

    // Regular persisted window is accepted.
    LiveWindowState regular_window;
    regular_window.window_id = 8;
    regular_window.tabs.append(make_rich_tab_state(800, "https://public.example/page"sv, R"({"v":1,"scroll":{"x":0,"y":90}})"sv));
    EXPECT(LiveSessionState::add_window_if_persistable(snapshot, WebView::IsPrivate::No, 8, regular_window));
    EXPECT_EQ(snapshot.windows.size(), 1u);
    EXPECT_EQ(snapshot.tabs.size(), 1u);
    EXPECT(!snapshot.windows.contains(7));
    EXPECT(snapshot.windows.contains(8));
}

TEST_CASE(deferred_tab_live_state_carries_over_across_consecutive_restarts)
{
    auto original_tab = make_rich_tab_state(
        501,
        "https://docs.example.org/guide"sv,
        R"({"v":1,"scroll":{"x":0,"y":980},"fields":[{"loc":{"tag":"input","id":"filter"},"type":"search","v":"ipc"}]})"sv);

    // Restart 1: persist live state of a tab that will be restored as a DeferredTab.
    LiveSessionSnapshot first_snapshot;
    first_snapshot.captured_at_unix_ms = 1'780'000'100'000LL;
    first_snapshot.is_restart = true;
    LiveWindowState first_window;
    first_window.window_id = 10;
    first_window.tabs.append(original_tab);
    EXPECT(LiveSessionState::add_window_if_persistable(first_snapshot, WebView::IsPrivate::No, 10, first_window));

    auto first_bytes = LiveSessionState::serialize_json(first_snapshot);
    auto restored_after_first = LiveSessionState::deserialize_json(first_bytes.bytes());
    EXPECT(restored_after_first.has_value());

    DeferredTab deferred_tab;
    deferred_tab.session_tab_id = 501;
    deferred_tab.url = parse_url("https://docs.example.org/guide"sv);
    deferred_tab.pending_live_state = restored_after_first->tabs.get(501).copy();
    EXPECT(deferred_tab.pending_live_state.has_value());

    // Restart 2 while the tab is STILL unloaded/deferred: carry pending_live_state forward into a new snapshot.
    LiveSessionSnapshot second_snapshot;
    second_snapshot.captured_at_unix_ms = 1'780'000'200'000LL;
    second_snapshot.is_restart = true;
    LiveWindowState second_window;
    second_window.window_id = 10;
    second_window.tabs.append(*deferred_tab.pending_live_state);
    EXPECT(LiveSessionState::add_window_if_persistable(second_snapshot, WebView::IsPrivate::No, 10, second_window));

    auto second_bytes = LiveSessionState::serialize_json(second_snapshot);
    auto restored_after_second = LiveSessionState::deserialize_json(second_bytes.bytes());
    EXPECT(restored_after_second.has_value());
    auto carried_tab = restored_after_second->tabs.get(501);
    EXPECT(carried_tab.has_value());
    EXPECT_EQ(*carried_tab, original_tab);
}

TEST_CASE(location_edit_capture_and_restore_preserves_caret_without_select_all)
{
    auto settings = WebView::Settings::create_from_json(R"({"searchEngine":{"engine":null}})"sv);
    QWidget window;
    LocationEdit field(&window, settings, make<NoOpSuggestionProvider>());
    field.set_url(parse_url("https://example.com/start"sv));

    LiveLocationEditState expected {
        .text = "typing mid query"_string,
        .has_user_edited_text = true,
        .focused = true,
        .parked = false,
        .url_is_hidden = false,
        .cursor_position = 10,
        .selection_start = 7,
        .selection_length = 3,
    };

    field.restore_editing_state(expected);
    window.show();
    window.activateWindow();
    QCoreApplication::processEvents();

    EXPECT_EQ(ak_string_from_qstring(field.text()), expected.text);
    EXPECT_EQ(field.selectionStart(), expected.selection_start);
    EXPECT_EQ(static_cast<int>(field.selectedText().length()), expected.selection_length);
    EXPECT_EQ(field.cursorPosition(), expected.cursor_position);

    auto captured = field.capture_editing_state();
    EXPECT(captured.has_value());
    EXPECT_EQ(captured->text, expected.text);
    EXPECT_EQ(captured->has_user_edited_text, true);
    EXPECT_EQ(captured->cursor_position, expected.cursor_position);
    EXPECT_EQ(captured->selection_start, expected.selection_start);
    EXPECT_EQ(captured->selection_length, expected.selection_length);
}
