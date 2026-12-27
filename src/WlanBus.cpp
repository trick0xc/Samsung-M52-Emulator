#include "WlanBus.hpp"

#include "Log.hpp"
#include "Memory.hpp"
#include "Smmu.hpp"

namespace
{
    constexpr Types::U32 MAX_REPORTS = 16;

    Types::U32 gReports = 0;

    bool Translate(Types::U64 address, bool write, Types::GuestPhys& physical)
    {
        const Smmu::Mapping mapping = Smmu::TranslateStream(WlanBus::STREAM_ID, address, physical);

        if (mapping == Smmu::Mapping::Translated) return true;

        // Without a stream mapping the SMMU lets the access through as it is.
        if (mapping == Smmu::Mapping::NotAttached)
        {
            physical = address;
            return true;
        }

        if (gReports++ < MAX_REPORTS)
        {
            LOG_WARN(Log::Category::Device, "wlan: dma %s at 0x%llx has no translation", write ? "write" : "read",
                     static_cast<unsigned long long>(address));
        }

        return false;
    }

    template <typename Access>
    bool ByPage(Types::U64 address, Types::U64 length, bool write, Access access)
    {
        Types::U64 done = 0;

        while (done < length)
        {
            const Types::U64 offset = (address + done) & (Smmu::PAGE_BYTES - 1);
            const Types::U64 step = length - done < Smmu::PAGE_BYTES - offset ? length - done : Smmu::PAGE_BYTES - offset;
            Types::GuestPhys physical = 0;

            if (!Translate(address + done, write, physical) || !Types::IsOk(access(physical, done, step))) return false;

            done += step;
        }

        return true;
    }
}

bool WlanBus::Read(Types::U64 address, void* destination, Types::U64 length)
{
    if (!TRANSLATED) return Types::IsOk(Memory::ReadBlock(address, destination, length));

    Types::U8* bytes = static_cast<Types::U8*>(destination);

    return ByPage(address, length, false,
                  [bytes](Types::GuestPhys physical, Types::U64 done, Types::U64 step) { return Memory::ReadBlock(physical, bytes + done, step); });
}

bool WlanBus::Write(Types::U64 address, const void* source, Types::U64 length)
{
    if (!TRANSLATED) return Types::IsOk(Memory::WriteBlock(address, source, length));

    const Types::U8* bytes = static_cast<const Types::U8*>(source);

    return ByPage(address, length, true,
                  [bytes](Types::GuestPhys physical, Types::U64 done, Types::U64 step) { return Memory::WriteBlock(physical, bytes + done, step); });
}
