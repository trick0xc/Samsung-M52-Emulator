#include "SamsungTa.hpp"

#include "Crypto.hpp"
#include "Log.hpp"

#include <cstring>

static constexpr const char* APP_NAMES[SamsungTa::APP_COUNT] = { "vaultkeeper", "proca" };
static constexpr const char* VK_ID_LABEL = "VaultKeeper VK ID";
static constexpr Types::U32 SHA256_BYTES = 32u;
static constexpr Types::U32 LOG_LIMIT = 32u;

// PaDriverCommand "ping" as the daemon encodes it every 60 s, and the PaDriverCommandResponse with result 0 it gets back.
static constexpr Types::U8 PROCA_PING[] = { 0xA3, 0x03, 0x02, 0x01, 0x00 };
static constexpr Types::U8 PROCA_PING_RESPONSE[] = { 0x0A, 0x01, 0x00 };

static Types::U32 gLogged = 0;

static Types::U32 Load32(const Types::U8* bytes)
{
    return static_cast<Types::U32>(bytes[0]) | (static_cast<Types::U32>(bytes[1]) << 8) | (static_cast<Types::U32>(bytes[2]) << 16) |
           (static_cast<Types::U32>(bytes[3]) << 24);
}

static void Store32(Types::U8* bytes, Types::U32 value)
{
    bytes[0] = static_cast<Types::U8>(value);
    bytes[1] = static_cast<Types::U8>(value >> 8);
    bytes[2] = static_cast<Types::U8>(value >> 16);
    bytes[3] = static_cast<Types::U8>(value >> 24);
}

static bool FieldIs(const Types::U8* field, Types::U32 fieldBytes, const char* text)
{
    const Types::U32 length = static_cast<Types::U32>(std::strlen(text)) + 1u;

    return length <= fieldBytes && std::memcmp(field, text, length) == 0;
}

// vk_prepare_service draws 16 random bytes on the first boot, turns each one into a digit or a letter this way and keeps the
// result in its vault. Here the draw comes from the emulated device's key instead, so every boot finds the same ID.
static bool VaultKeeperId(const Types::U8* deviceKey, Types::U32 deviceKeyBytes, Types::U8* id)
{
    Types::U8 mac[SHA256_BYTES] = {};

    if (!Crypto::Hmac(Crypto::Digest::Sha256, deviceKey, deviceKeyBytes, reinterpret_cast<const Types::U8*>(VK_ID_LABEL),
                      std::strlen(VK_ID_LABEL), mac))
    {
        return false;
    }

    for (Types::U32 index = 0; index < SamsungTa::VK_ID_BYTES; ++index)
    {
        const Types::U32 value = mac[index];

        if (value % 3u == 0) id[index] = static_cast<Types::U8>('0' + value % 10u);
        else if (value % 3u == 1u) id[index] = static_cast<Types::U8>('A' + value % 26u);
        else id[index] = static_cast<Types::U8>('a' + value % 26u);
    }

    return true;
}

// The emulated phone has no RPMB key, a state the application knows: the daemon's own INITIALIZE then falls back from RPMB to
// the level 1 vault and still yields the VK ID, and a command on an RPMB vault answers "RPMB Key not programmed". The model
// stores nothing, so it gives that same answer for the vaults the application keeps in the steady partition (CASS, DRK, SWIFI,
// SSU), where the real one would read an empty vault: no client is told that its data was saved.
static bool ServeVaultKeeper(const Types::U8* request, Types::U32 requestLength, Types::U8* response, Types::U32 capacity,
                             const Types::U8* deviceKey, Types::U32 deviceKeyBytes, Types::U32& used)
{
    if (requestLength != SamsungTa::VK_REQUEST_BYTES || capacity != SamsungTa::VK_RESPONSE_BYTES) return false;

    const Types::U8* client = request + SamsungTa::VK_REQUEST_CLIENT_OFFSET;
    const Types::U8* vault = request + SamsungTa::VK_REQUEST_VAULT_OFFSET;
    const Types::U32 command = Load32(request + SamsungTa::VK_REQUEST_COMMAND_OFFSET);
    Types::I32 status = SamsungTa::VK_STATUS_RPMB_KEY_NOT_PROGRAMMED;

    std::memset(response, 0, SamsungTa::VK_RESPONSE_BYTES);
    std::memcpy(response, request, 4);
    Store32(response + SamsungTa::VK_RESPONSE_COMMAND_OFFSET, command);
    std::memcpy(response + SamsungTa::VK_RESPONSE_CLIENT_OFFSET, client, SamsungTa::VK_CLIENT_BYTES);
    std::memcpy(response + SamsungTa::VK_RESPONSE_VAULT_OFFSET, vault, SamsungTa::VK_VAULT_BYTES);

    if (command == SamsungTa::VK_CMD_INITIALIZE && FieldIs(client, SamsungTa::VK_CLIENT_BYTES, SamsungTa::VK_DAEMON_CLIENT) &&
        FieldIs(vault, SamsungTa::VK_VAULT_BYTES, SamsungTa::VK_DAEMON_VAULT))
    {
        if (VaultKeeperId(deviceKey, deviceKeyBytes, response + SamsungTa::VK_RESPONSE_DATA_OFFSET))
        {
            Store32(response + SamsungTa::VK_RESPONSE_DATA_LENGTH_OFFSET, SamsungTa::VK_ID_BYTES);
            status = SamsungTa::VK_STATUS_OK;
        }
        else
        {
            status = SamsungTa::VK_STATUS_INVALID;
        }
    }

    Store32(response + SamsungTa::VK_RESPONSE_STATUS_OFFSET, static_cast<Types::U32>(status));
    used = SamsungTa::VK_RESPONSE_BYTES;

    if (gLogged < LOG_LIMIT)
    {
        ++gLogged;
        LOG_INFO(Log::Category::Smc, "scm: vaultkeeper command 0x%08x of '%.*s' on vault '%.*s' -> %d", command,
                 static_cast<int>(SamsungTa::VK_CLIENT_BYTES), reinterpret_cast<const char*>(client),
                 static_cast<int>(SamsungTa::VK_VAULT_BYTES), reinterpret_cast<const char*>(vault), status);
    }

    return true;
}

// The daemon only opens a session and pings it. Authentication and certificate commands would be integrity verdicts and are
// refused, not answered.
static bool ServeProca(Types::U8* message, Types::U32 length, Types::U8* response, Types::U32 capacity, Types::U32& used)
{
    if (length < SamsungTa::GP_MESSAGE_BYTES) return false;

    const Types::U32 command = Load32(message);
    const Types::U32 types = Load32(message + SamsungTa::GP_PARAM_TYPES_OFFSET);
    const bool memref = (types & 0xFu) == SamsungTa::GP_PARAM_MEMREF_INOUT;
    Types::U32 result = Load32(message + SamsungTa::GP_RESULT_OFFSET);

    if (command == SamsungTa::GP_CMD_OPEN_SESSION)
    {
        result = memref ? SamsungTa::GP_SUCCESS : SamsungTa::GP_ERROR_BAD_PARAMETERS;
    }
    else if (command != SamsungTa::GP_CMD_CLOSE_SESSION)
    {
        Types::U8* data = message + SamsungTa::GP_PARAM0_DATA_OFFSET;
        const Types::U32 size = Load32(message + SamsungTa::GP_PARAM0_SIZE_OFFSET);

        if (!memref || ((types >> 4) & 0xFu) != SamsungTa::GP_PARAM_VALUE_OUTPUT)
        {
            result = SamsungTa::GP_ERROR_BAD_PARAMETERS;
        }
        else if (size == sizeof(PROCA_PING) && std::memcmp(data, PROCA_PING, sizeof(PROCA_PING)) == 0)
        {
            std::memcpy(data, PROCA_PING_RESPONSE, sizeof(PROCA_PING_RESPONSE));
            Store32(message + SamsungTa::GP_PARAM0_SIZE_OFFSET, sizeof(PROCA_PING_RESPONSE));
            Store32(message + SamsungTa::GP_PARAM1_VALUE_OFFSET, 0);
            result = SamsungTa::GP_SUCCESS;
        }
        else
        {
            result = SamsungTa::GP_ERROR_NOT_SUPPORTED;
            LOG_WARN(Log::Category::Smc, "scm: proca command of %u bytes (first 0x%02x) refused, only the ping is modelled", size, data[0]);
        }
    }

    Store32(message + SamsungTa::GP_RESULT_OFFSET, result);
    Store32(message + SamsungTa::GP_ORIGIN_OFFSET, SamsungTa::GP_ORIGIN_TRUSTED_APP);
    used = capacity < length ? capacity : length;
    std::memcpy(response, message, used);

    if (gLogged < LOG_LIMIT)
    {
        ++gLogged;
        LOG_INFO(Log::Category::Smc, "scm: proca command 0x%x param types 0x%x -> 0x%x", command, types, result);
    }

    return true;
}

const char* SamsungTa::Name(SamsungTa::App app)
{
    return app < SamsungTa::App::Count ? APP_NAMES[static_cast<Types::U32>(app)] : nullptr;
}

bool SamsungTa::AnswersInPlace(SamsungTa::App app)
{
    return app == SamsungTa::App::Proca;
}

bool SamsungTa::Serve(SamsungTa::App app, Types::U8* request, Types::U32 requestLength, Types::U8* response, Types::U32 capacity,
                      const Types::U8* deviceKey, Types::U32 deviceKeyBytes, Types::U32& used)
{
    used = 0;

    if (app == SamsungTa::App::VaultKeeper)
    {
        return ServeVaultKeeper(request, requestLength, response, capacity, deviceKey, deviceKeyBytes, used);
    }

    if (app == SamsungTa::App::Proca) return ServeProca(request, requestLength, response, capacity, used);

    return false;
}
