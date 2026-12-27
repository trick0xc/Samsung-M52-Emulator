#pragma once

#include "Types.hpp"

// Samsung trusted applications that the vendor daemons load through legacy QSEECOM and that speak a protocol of their own.
// Layouts and codes come from the M52's binaries (M526BXXS7CYD2): vaultkeeper.mbn 4.4.1 with libvkservice.so, and proca.mbn
// with vendor.samsung.hardware.security.proca@2.0-service (PA_Daemon 2.5.12).
namespace SamsungTa
{
    enum class App : Types::U32
    {
        VaultKeeper = 0,
        Proca,
        Count
    };

    static constexpr Types::U32 APP_COUNT = static_cast<Types::U32>(App::Count);

    // Request and response of libvkservice send_command.
    static constexpr Types::U32 VK_REQUEST_BYTES = 0xADF8u;
    static constexpr Types::U32 VK_RESPONSE_BYTES = 0xAE00u;
    static constexpr Types::U32 VK_REQUEST_COMMAND_OFFSET = 0x4u;
    static constexpr Types::U32 VK_REQUEST_CLIENT_OFFSET = 0x8u;
    static constexpr Types::U32 VK_REQUEST_VAULT_OFFSET = 0x88u;
    static constexpr Types::U32 VK_RESPONSE_STATUS_OFFSET = 0x4u;
    static constexpr Types::U32 VK_RESPONSE_COMMAND_OFFSET = 0x8u;
    static constexpr Types::U32 VK_RESPONSE_CLIENT_OFFSET = 0xCu;
    static constexpr Types::U32 VK_RESPONSE_VAULT_OFFSET = 0x8Cu;
    static constexpr Types::U32 VK_RESPONSE_DATA_LENGTH_OFFSET = 0xACu;
    static constexpr Types::U32 VK_RESPONSE_DATA_OFFSET = 0xB0u;
    static constexpr Types::U32 VK_CLIENT_BYTES = 0x80u;
    static constexpr Types::U32 VK_VAULT_BYTES = 0x20u;
    static constexpr Types::U32 VK_ID_BYTES = 16u;
    static constexpr Types::U32 VK_CMD_INITIALIZE = 0x0C000C03u;
    static constexpr Types::I32 VK_STATUS_OK = 0;
    static constexpr Types::I32 VK_STATUS_INVALID = -10002;
    static constexpr Types::I32 VK_STATUS_RPMB_KEY_NOT_PROGRAMMED = -10027;
    static constexpr const char* VK_DAEMON_CLIENT = "/vendor/bin/vaultkeeperd";
    static constexpr const char* VK_DAEMON_VAULT = "VK";

    // Shared buffer of the GlobalPlatform client in the proca daemon: the application answers in place.
    static constexpr Types::U32 GP_MESSAGE_BYTES = 0x5040u;
    static constexpr Types::U32 GP_PARAM_TYPES_OFFSET = 0x8u;
    static constexpr Types::U32 GP_PARAM0_SIZE_OFFSET = 0x10u;
    static constexpr Types::U32 GP_PARAM1_VALUE_OFFSET = 0x14u;
    static constexpr Types::U32 GP_PARAM0_DATA_OFFSET = 0x2Cu;
    static constexpr Types::U32 GP_RESULT_OFFSET = 0x502Cu;
    static constexpr Types::U32 GP_ORIGIN_OFFSET = 0x5030u;
    static constexpr Types::U32 GP_CMD_CLOSE_SESSION = 0xFF01u;
    static constexpr Types::U32 GP_CMD_OPEN_SESSION = 0xFF02u;
    static constexpr Types::U32 GP_PARAM_VALUE_OUTPUT = 2u;
    static constexpr Types::U32 GP_PARAM_MEMREF_INOUT = 7u;
    static constexpr Types::U32 GP_ORIGIN_TRUSTED_APP = 4u;
    static constexpr Types::U32 GP_SUCCESS = 0u;
    static constexpr Types::U32 GP_ERROR_BAD_PARAMETERS = 0xFFFF0006u;
    static constexpr Types::U32 GP_ERROR_NOT_SUPPORTED = 0xFFFF000Au;

    const char* Name(App app);

    // Answers one QSEECOM send command. The request is rewritten in place where the application does so; used is the number of
    // bytes of response to copy back.
    bool Serve(App app, Types::U8* request, Types::U32 requestLength, Types::U8* response, Types::U32 capacity,
               const Types::U8* deviceKey, Types::U32 deviceKeyBytes, Types::U32& used);
    bool AnswersInPlace(App app);
}
