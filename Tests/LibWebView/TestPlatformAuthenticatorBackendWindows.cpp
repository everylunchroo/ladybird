/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ScopeGuard.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Timer.h>
#include <LibTest/TestCase.h>
#include <LibWebView/PlatformAuthenticatorBackendWindows.h>

#include <AK/Windows.h>

// NB: These credentials are real ones of the Credential Manager, under a name that no passkey of the user has.
static String test_prefix(StringView name)
{
    return MUST(String::formatted("LadybirdPasskeyTest-{}-{}:", GetCurrentProcessId(), name));
}

static WebView::PublicKeyCredentialSource credential_with_id(u8 id)
{
    return {
        .id = MUST(ByteBuffer::copy(Array<u8, 4> { 0xfb, 0xff, 0x00, id })),
        .private_key = MUST(ByteBuffer::copy("not really a private key"sv.bytes())),
        .rp_id = "example.com"_string,
        .user_handle = MUST(ByteBuffer::copy(Array<u8, 3> { 1, 2, 3 })),
        .is_resident_credential = true,
        .sign_count = 5,
        .user_name = Utf16String::from_utf8("käthe@example.com"sv),
        .user_display_name = Utf16String::from_utf8("Käthe"sv),
        .creation_time = UnixDateTime::from_milliseconds_since_epoch(1'700'000'000'000),
    };
}

TEST_CASE(credentials_are_kept_without_their_private_keys_in_what_is_loaded)
{
    auto backend = WebView::create_windows_platform_authenticator_backend(test_prefix("kept"sv));
    auto credential = credential_with_id(1);
    ScopeGuard remove = [&] { backend->remove_credential(credential.id); };

    auto none = backend->load_credentials();
    VERIFY(none.has_value());
    EXPECT(none->is_empty());

    EXPECT(backend->store_credential(credential));
    auto loaded = backend->load_credentials();
    VERIFY(loaded.has_value());
    VERIFY(loaded->size() == 1);
    auto& kept = loaded->first();
    EXPECT(kept.id == credential.id);
    EXPECT_EQ(kept.rp_id, credential.rp_id);
    EXPECT(kept.user_handle == credential.user_handle);
    EXPECT(kept.is_resident_credential);
    EXPECT_EQ(kept.sign_count, credential.sign_count);
    EXPECT(kept.user_name == credential.user_name);
    EXPECT(kept.user_display_name == credential.user_display_name);
    EXPECT(kept.creation_time == credential.creation_time);
    EXPECT(kept.private_key.is_empty());

    EXPECT(backend->unprotect_private_key(kept));
    EXPECT(kept.private_key == credential.private_key);
}

TEST_CASE(an_update_keeps_the_private_key)
{
    auto backend = WebView::create_windows_platform_authenticator_backend(test_prefix("update"sv));
    auto credential = credential_with_id(2);
    ScopeGuard remove = [&] { backend->remove_credential(credential.id); };
    VERIFY(backend->store_credential(credential));

    auto changed = backend->load_credentials()->first();
    changed.sign_count = 6;
    changed.last_used_time = UnixDateTime::from_milliseconds_since_epoch(1'700'000'001'000);
    backend->update_credential(changed);

    auto loaded = backend->load_credentials();
    VERIFY(loaded.has_value() && loaded->size() == 1);
    EXPECT_EQ(loaded->first().sign_count, Optional<u32> { 6 });
    EXPECT(loaded->first().last_used_time == changed.last_used_time);
    EXPECT(backend->unprotect_private_key(loaded->first()));
    EXPECT(loaded->first().private_key == credential.private_key);
}

TEST_CASE(a_removed_credential_is_gone_and_removing_it_again_is_fine)
{
    auto backend = WebView::create_windows_platform_authenticator_backend(test_prefix("remove"sv));
    auto first = credential_with_id(3);
    auto second = credential_with_id(4);
    ScopeGuard remove = [&] {
        backend->remove_credential(first.id);
        backend->remove_credential(second.id);
    };
    VERIFY(backend->store_credential(first));
    VERIFY(backend->store_credential(second));
    EXPECT_EQ(backend->load_credentials()->size(), 2u);

    EXPECT(backend->remove_credential(first.id));
    auto loaded = backend->load_credentials();
    VERIFY(loaded.has_value() && loaded->size() == 1);
    EXPECT(loaded->first().id == second.id);
    EXPECT(!backend->unprotect_private_key(first));
    EXPECT(backend->remove_credential(first.id));
}

TEST_CASE(another_prefix_has_credentials_of_its_own)
{
    auto backend = WebView::create_windows_platform_authenticator_backend(test_prefix("one"sv));
    auto other_backend = WebView::create_windows_platform_authenticator_backend(test_prefix("other"sv));
    auto credential = credential_with_id(5);
    ScopeGuard remove = [&] { backend->remove_credential(credential.id); };
    VERIFY(backend->store_credential(credential));

    auto loaded = other_backend->load_credentials();
    VERIFY(loaded.has_value());
    EXPECT(loaded->is_empty());
    EXPECT(!other_backend->unprotect_private_key(credential));
}

TEST_CASE(a_credential_that_cannot_sign_or_does_not_fit_is_not_stored)
{
    auto backend = WebView::create_windows_platform_authenticator_backend(test_prefix("refused"sv));
    auto without_key = credential_with_id(6);
    without_key.private_key.clear();
    auto too_long = credential_with_id(7);
    too_long.user_display_name = Utf16String::from_utf8(MUST(String::repeated('x', 4096)));
    ScopeGuard remove = [&] {
        backend->remove_credential(without_key.id);
        backend->remove_credential(too_long.id);
    };

    EXPECT(!backend->store_credential(without_key));
    EXPECT(!backend->store_credential(too_long));
    EXPECT(backend->load_credentials()->is_empty());
}

// NB: This shows the prompt of Windows Hello for a moment, so it runs only for somebody who asks for it.
TEST_CASE(a_user_verification_that_is_taken_back_answers_that_the_user_is_not_verified)
{
    if (!getenv("LADYBIRD_TEST_WINDOWS_HELLO_PROMPT"))
        return;
    IGNORE_USE_IN_ESCAPING_LAMBDA Core::EventLoop event_loop;
    auto backend = WebView::create_windows_platform_authenticator_backend(test_prefix("prompt"sv));
    if (!backend->can_verify_user())
        return;

    IGNORE_USE_IN_ESCAPING_LAMBDA Optional<bool> answer;
    IGNORE_USE_IN_ESCAPING_LAMBDA Optional<bool> answer_while_open;
    auto user_verification_id = backend->verify_user("run a test"_string, {}, [&](bool is_verified) { answer = is_verified; });
    EXPECT(user_verification_id != 0);
    EXPECT_EQ(backend->verify_user("run a test"_string, {}, [&](bool is_verified) { answer_while_open = is_verified; }), 0u);

    // NB: A prompt that is open waits for the user, so nothing answers until it is taken back.
    IGNORE_USE_IN_ESCAPING_LAMBDA bool did_wait = false;
    auto wait = Core::Timer::create_single_shot(AK::Duration::from_seconds(2), [&] { did_wait = true; });
    wait->start();
    event_loop.spin_until([&] { return did_wait || answer.has_value(); });
    EXPECT(!answer.has_value());
    backend->cancel_user_verification(user_verification_id);

    auto give_up = Core::Timer::create_single_shot(AK::Duration::from_seconds(30), [&] { answer = true; });
    give_up->start();
    event_loop.spin_until([&] { return answer.has_value(); });
    EXPECT_EQ(answer, Optional<bool> { false });
    EXPECT_EQ(answer_while_open, Optional<bool> { false });
}

TEST_CASE(the_user_is_verified_by_windows_and_not_with_a_pin_of_the_browser)
{
    auto backend = WebView::create_windows_platform_authenticator_backend(test_prefix("verify"sv));
    EXPECT(!backend->verifies_user_with_pin());
    // NB: Whether Windows Hello is set up differs between computers. Asking must answer, and must not show a prompt.
    (void)backend->can_verify_user();
}
