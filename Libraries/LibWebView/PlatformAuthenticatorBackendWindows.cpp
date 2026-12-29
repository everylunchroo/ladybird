/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Atomic.h>
#include <AK/AtomicRefCounted.h>
#include <AK/Hex.h>
#include <AK/Memory.h>
#include <AK/NonnullRefPtr.h>
#include <AK/ScopeGuard.h>
#include <AK/StringBuilder.h>
#include <LibCore/EventLoop.h>
#include <LibWebView/PlatformAuthenticatorBackendWindows.h>

#include <AK/Windows.h>
#include <roapi.h>
#include <wincred.h>
#include <windows.security.credentials.h>
#include <windows.security.cryptography.h>
#include <wrl/client.h>
#include <wrl/event.h>
#include <wrl/wrappers/corewrappers.h>

namespace WebView {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HStringReference;

namespace Foundation = ABI::Windows::Foundation;
namespace Credentials = ABI::Windows::Security::Credentials;
namespace Cryptography = ABI::Windows::Security::Cryptography;
namespace Streams = ABI::Windows::Storage::Streams;

using KeyOperation = Foundation::IAsyncOperation<Credentials::KeyCredentialRetrievalResult*>;
using SignOperation = Foundation::IAsyncOperation<Credentials::KeyCredentialOperationResult*>;

// The start of the name that the passkeys of the browser have in the Credential Manager of the user. Each passkey is
// a generic credential, whose name ends with the credential id in hexadecimal digits.
// NB: The Credential Manager does not tell upper case from lower case in a name, so the id is not in base64url.
// shortcut: any program of the user can read a generic credential, and with it the private key. Encrypt each private
//           key with what the key of Windows Hello below signs, so that only the user can open it, when that matters.
static constexpr auto s_target_name_prefix = "Ladybird Passkey:"sv;

// The key of Windows Hello that the user signs with to show who they are. Windows asks the user of the device before
// it makes the key, and each time the key signs.
// NB: The other way to ask, UserConsentVerifier, says that it can verify the user and then fails with
//     ERROR_INVALID_STATE without a prompt on some computers, where a key of Windows Hello works.
static constexpr wchar_t s_user_verification_key_name[] = L"Ladybird Passkeys";

// How long Windows gets for an answer that it gives without asking anybody.
static constexpr int s_answer_timeout_in_milliseconds = 5000;

static Vector<wchar_t> wide(StringView string)
{
    return MUST(to_wide_string(string));
}

static Optional<ByteBuffer> credential_id_of(wchar_t const* hex_digits)
{
    StringBuilder builder;
    for (auto const* digit = hex_digits; *digit; ++digit) {
        if (*digit > 0x7f)
            return {};
        builder.append(static_cast<char>(*digit));
    }
    auto credential_id = decode_hex(builder.string_view());
    if (credential_id.is_error())
        return {};
    return credential_id.release_value();
}

static void forget_private_key(PublicKeyCredentialSource& credential)
{
    secure_zero(credential.private_key.data(), credential.private_key.size());
    credential.private_key.clear();
}

static ComPtr<Credentials::IKeyCredentialManagerStatics> key_manager()
{
    ComPtr<Credentials::IKeyCredentialManagerStatics> manager;
    if (FAILED(::Windows::Foundation::GetActivationFactory(HStringReference(RuntimeClass_Windows_Security_Credentials_KeyCredentialManager).Get(), &manager)))
        return nullptr;
    return manager;
}

struct SharedEvent final : public AtomicRefCounted<SharedEvent> {
    explicit SharedEvent(HANDLE event_handle)
        : handle(event_handle)
    {
    }
    ~SharedEvent()
    {
        if (handle)
            CloseHandle(handle);
    }

    HANDLE handle { nullptr };
};

struct AliveFlag final : public AtomicRefCounted<AliveFlag> {
    Atomic<bool> alive { true };
};

// Whether Windows finished what it was asked in time. This is for what Windows answers without asking anybody.
template<typename Result>
static bool did_complete(ComPtr<Foundation::IAsyncOperation<Result>> const& operation)
{
    ComPtr<Foundation::IAsyncInfo> progress;
    if (FAILED(operation.As(&progress)))
        return false;
    auto status = Foundation::AsyncStatus::Started;
    if (SUCCEEDED(progress->get_Status(&status)) && status != Foundation::AsyncStatus::Started)
        return status == Foundation::AsyncStatus::Completed;

    HANDLE raw_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!raw_event)
        return false;
    auto done = make_ref_counted<SharedEvent>(raw_event);
    auto on_done = Callback<Foundation::IAsyncOperationCompletedHandler<Result>>([done](Foundation::IAsyncOperation<Result>*, Foundation::AsyncStatus) -> HRESULT {
        SetEvent(done->handle);
        return S_OK;
    });
    if (FAILED(operation->put_Completed(on_done.Get())))
        return false;
    if (WaitForSingleObject(done->handle, static_cast<DWORD>(s_answer_timeout_in_milliseconds)) != WAIT_OBJECT_0) {
        progress->Cancel();
        return false;
    }
    return SUCCEEDED(progress->get_Status(&status)) && status == Foundation::AsyncStatus::Completed;
}

// What the key of Windows Hello signs.
// NB: Nothing reads the signature. That Windows let the key sign says that the user is who they are.
static ComPtr<Streams::IBuffer> challenge()
{
    static BYTE bytes[] = "Ladybird passkey user verification";
    ComPtr<Cryptography::ICryptographicBufferStatics> buffers;
    ComPtr<Streams::IBuffer> buffer;
    if (FAILED(::Windows::Foundation::GetActivationFactory(HStringReference(RuntimeClass_Windows_Security_Cryptography_CryptographicBuffer).Get(), &buffers))
        || FAILED(buffers->CreateFromByteArray(sizeof(bytes), bytes, &buffer)))
        return nullptr;
    return buffer;
}

class PlatformAuthenticatorBackendWindows final : public PlatformAuthenticatorBackend {
public:
    AK_ALLOC_WITH_KMALLOC;

    explicit PlatformAuthenticatorBackendWindows(StringView target_name_prefix)
        : m_target_name_prefix(MUST(String::from_utf8(target_name_prefix)))
        , m_ro_initialized(SUCCEEDED(RoInitialize(RO_INIT_MULTITHREADED)))
    {
    }

    virtual ~PlatformAuthenticatorBackendWindows() override
    {
        m_alive->alive.store(false);
        if (m_user_verification) {
            m_user_verification->Cancel();
            m_user_verification.Reset();
        }
        if (m_ro_initialized)
            RoUninitialize();
    }

    virtual bool can_verify_user() override
    {
        auto manager = key_manager();
        ComPtr<Foundation::IAsyncOperation<bool>> operation;
        boolean is_supported = false;
        return manager
            && SUCCEEDED(manager->IsSupportedAsync(&operation))
            && did_complete(operation)
            && SUCCEEDED(operation->GetResults(&is_supported))
            && is_supported;
    }

    virtual u64 verify_user(String const&, RequestPin, Function<void(bool)> on_complete) override
    {
        // NB: The user answers one prompt at a time. A page in another tab does not get to take away the prompt that
        //     the user is looking at, so a new user verification fails while one is open.
        // NB: A user verification that fails here leaves the ID of the open one as it is, so that its answer counts.
        auto user_verification_id = m_user_verification_id + 1;
        if (m_user_verification || !request_user_verification(user_verification_id)) {
            Core::EventLoop::current().deferred_invoke([on_complete = move(on_complete)] mutable {
                on_complete(false);
            });
            return 0;
        }
        m_user_verification_id = user_verification_id;
        m_on_user_verified = move(on_complete);
        return user_verification_id;
    }

    virtual void cancel_user_verification(u64 user_verification_id) override
    {
        if (user_verification_id != m_user_verification_id || !m_on_user_verified)
            return;
        // shortcut: Windows leaves its prompt on the screen until the user closes it, as neither this nor a message
        //           to its window takes it away. No new user verification starts before that. Take the prompt away
        //           when Windows has a way to.
        m_user_verification->Cancel();
        Core::EventLoop::current().deferred_invoke([on_complete = move(m_on_user_verified)] mutable {
            on_complete(false);
        });
    }

    virtual Optional<Vector<PublicKeyCredentialSource>> load_credentials() override
    {
        Vector<PublicKeyCredentialSource> credentials;
        auto filter = wide(MUST(String::formatted("{}*", m_target_name_prefix)));
        // NB: The filter ends with the asterisk and the end of the string.
        auto prefix_length = filter.size() - 2;

        DWORD count = 0;
        PCREDENTIALW* stored = nullptr;
        if (!CredEnumerateW(filter.data(), 0, &count, &stored)) {
            if (GetLastError() == ERROR_NOT_FOUND)
                return credentials;
            return {};
        }
        ScopeGuard free_stored = [&] {
            for (DWORD i = 0; i < count; ++i)
                secure_zero(stored[i]->CredentialBlob, stored[i]->CredentialBlobSize);
            CredFree(stored);
        };

        for (DWORD i = 0; i < count; ++i) {
            if (stored[i]->Type != CRED_TYPE_GENERIC || wcslen(stored[i]->TargetName) < prefix_length)
                continue;
            auto credential_id = credential_id_of(stored[i]->TargetName + prefix_length);
            if (!credential_id.has_value())
                continue;
            auto credential = deserialize_credential(credential_id.release_value(), { stored[i]->CredentialBlob, stored[i]->CredentialBlobSize });
            if (!credential.has_value())
                continue;
            // NB: A credential gets its private key when it is about to sign, and not before.
            forget_private_key(*credential);
            credentials.append(credential.release_value());
        }
        return credentials;
    }

    virtual bool store_credential(PublicKeyCredentialSource const& credential) override
    {
        // NB: A credential that was loaded has no private key here, and one without a key could never sign.
        if (credential.private_key.is_empty())
            return false;
        return write_credential(credential);
    }

    virtual void update_credential(PublicKeyCredentialSource const& credential) override
    {
        // NB: Only the description of a credential changes. Its private key stays as the Credential Manager has it.
        auto changed_credential = credential;
        ScopeGuard forget = [&] { forget_private_key(changed_credential); };
        if (!unprotect_private_key(changed_credential) || !write_credential(changed_credential))
            warnln("Could not update a passkey in the Credential Manager");
    }

    // NB: A credential that this loads has no private key. The Credential Manager gives the key here, for the one
    //     credential that is about to sign.
    virtual bool unprotect_private_key(PublicKeyCredentialSource& credential) override
    {
        PCREDENTIALW stored = nullptr;
        if (!CredReadW(target_name(credential.id).data(), CRED_TYPE_GENERIC, 0, &stored))
            return false;
        ScopeGuard free_stored = [&] {
            secure_zero(stored->CredentialBlob, stored->CredentialBlobSize);
            CredFree(stored);
        };
        auto stored_credential = deserialize_credential(credential.id, { stored->CredentialBlob, stored->CredentialBlobSize });
        if (!stored_credential.has_value() || stored_credential->private_key.is_empty())
            return false;
        credential.private_key = move(stored_credential->private_key);
        return true;
    }

    virtual bool remove_credential(ReadonlyBytes credential_id) override
    {
        if (CredDeleteW(target_name(credential_id).data(), CRED_TYPE_GENERIC, 0) || GetLastError() == ERROR_NOT_FOUND)
            return true;
        warnln("Could not remove a passkey from the Credential Manager: {}", GetLastError());
        return false;
    }

private:
    Vector<wchar_t> target_name(ReadonlyBytes credential_id) const
    {
        return wide(MUST(String::formatted("{}{}", m_target_name_prefix, encode_hex(credential_id))));
    }

    bool write_credential(PublicKeyCredentialSource const& credential) const
    {
        auto data = serialize_credential(credential);
        ScopeGuard forget = [&] { secure_zero(data.data(), data.size()); };
        // NB: The Credential Manager takes no more than this, and a passkey that is cut off could never sign.
        if (data.size() > CRED_MAX_CREDENTIAL_BLOB_SIZE)
            return false;
        auto name = target_name(credential.id);

        CREDENTIALW stored {};
        stored.Type = CRED_TYPE_GENERIC;
        stored.TargetName = name.data();
        stored.CredentialBlobSize = static_cast<DWORD>(data.size());
        stored.CredentialBlob = data.data();
        // NB: A passkey of this backend stays on the computer that made it.
        stored.Persist = CRED_PERSIST_LOCAL_MACHINE;
        return CredWriteW(&stored, 0);
    }

    // Shows the prompt of Windows Hello, whose answer goes to did_verify_user, and says whether Windows shows it.
    bool request_user_verification(u64 user_verification_id)
    {
        auto manager = key_manager();
        HStringReference name(s_user_verification_key_name);
        ComPtr<KeyOperation> opening;
        ComPtr<Credentials::IKeyCredentialRetrievalResult> opened;
        auto status = Credentials::KeyCredentialStatus_UnknownError;
        if (!manager
            || FAILED(manager->OpenAsync(name.Get(), &opening))
            || !did_complete(opening)
            || FAILED(opening->GetResults(&opened))
            || FAILED(opened->get_Status(&status)))
            return false;

        // NB: The user makes the key the first time, which verifies them as a signature does.
        if (status == Credentials::KeyCredentialStatus_NotFound) {
            ComPtr<KeyOperation> making;
            return SUCCEEDED(manager->RequestCreateAsync(name.Get(), Credentials::KeyCredentialCreationOption_FailIfExists, &making))
                && watch<Credentials::KeyCredentialRetrievalResult, Credentials::IKeyCredentialRetrievalResult>(making, user_verification_id);
        }
        ComPtr<Credentials::IKeyCredential> key;
        ComPtr<SignOperation> signing;
        return status == Credentials::KeyCredentialStatus_Success
            && SUCCEEDED(opened->get_Credential(&key))
            && SUCCEEDED(key->RequestSignAsync(challenge().Get(), &signing))
            && watch<Credentials::KeyCredentialOperationResult, Credentials::IKeyCredentialOperationResult>(signing, user_verification_id);
    }

    // Has the answer of the prompt go to did_verify_user, on the event loop that asked.
    template<typename Result, typename ResultInterface>
    bool watch(ComPtr<Foundation::IAsyncOperation<Result*>> const& operation, u64 user_verification_id)
    {
        auto on_answer = Callback<Foundation::IAsyncOperationCompletedHandler<Result*>>([this, alive = m_alive, user_verification_id, event_loop = Core::EventLoop::current_weak()](Foundation::IAsyncOperation<Result*>* answered, Foundation::AsyncStatus status) -> HRESULT {
            if (!alive->alive.load())
                return S_OK;
            // NB: The answer comes on a thread of Windows, and the browser's state is touched on its own thread only.
            ComPtr<ResultInterface> result;
            auto key_status = Credentials::KeyCredentialStatus_UnknownError;
            bool is_verified = status == Foundation::AsyncStatus::Completed
                && SUCCEEDED(answered->GetResults(&result))
                && result
                && SUCCEEDED(result->get_Status(&key_status))
                && key_status == Credentials::KeyCredentialStatus_Success;
            event_loop->deferred_invoke([this, alive, user_verification_id, is_verified] {
                if (!alive->alive.load())
                    return;
                did_verify_user(user_verification_id, is_verified);
            });
            return S_OK;
        });
        if (FAILED(operation.As(&m_user_verification)))
            return false;
        if (FAILED(operation->put_Completed(on_answer.Get()))) {
            m_user_verification.Reset();
            return false;
        }
        return true;
    }

    void did_verify_user(u64 user_verification_id, bool is_verified)
    {
        if (user_verification_id != m_user_verification_id || !m_user_verification)
            return;
        m_user_verification.Reset();
        // NB: A user verification that was taken back has its answer already.
        if (auto on_complete = move(m_on_user_verified))
            on_complete(is_verified);
    }

    String m_target_name_prefix;
    bool m_ro_initialized { false };
    NonnullRefPtr<AliveFlag> m_alive { make_ref_counted<AliveFlag>() };
    // The prompt that is open, if any, and who gets its answer.
    ComPtr<Foundation::IAsyncInfo> m_user_verification;
    Function<void(bool)> m_on_user_verified;
    u64 m_user_verification_id { 0 };
};

NonnullOwnPtr<PlatformAuthenticatorBackend> create_windows_platform_authenticator_backend(StringView target_name_prefix)
{
    return make<PlatformAuthenticatorBackendWindows>(target_name_prefix);
}

OwnPtr<PlatformAuthenticatorBackend> PlatformAuthenticatorBackend::create()
{
    return create_windows_platform_authenticator_backend(s_target_name_prefix);
}

}
