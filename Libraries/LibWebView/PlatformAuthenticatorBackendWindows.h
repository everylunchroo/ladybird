/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/NonnullOwnPtr.h>
#include <AK/StringView.h>
#include <LibWebView/PlatformAuthenticatorBackend.h>

namespace WebView {

// The backend that keeps each credential in the Credential Manager of the user, under a name that starts with the
// prefix, and that verifies the user with Windows Hello. A test gives a prefix of its own, so that it never reaches
// the passkeys of the user.
WEBVIEW_API NonnullOwnPtr<PlatformAuthenticatorBackend> create_windows_platform_authenticator_backend(StringView target_name_prefix);

}
