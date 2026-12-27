#include "GpuMetal.hpp"
#include "HostGpu.hpp"

// Metal is the macOS GPU backend. Without it Enabled() and Available() are false, so the GPU
// model renders every draw with the software rasteriser and scales on the CPU.
static const GpuMetal::Counters EMPTY_COUNTERS = {};

bool HostGpu::Available() { return false; }
bool HostGpu::ScaleRgba(const Types::U8*, Types::U8*, const Scale&) { return false; }

bool GpuMetal::Enabled() { return false; }
void GpuMetal::SetActive(bool) {}
Types::U8* GpuMetal::GmemStorage(Types::U64) { return nullptr; }
bool GpuMetal::Draw(const GpuMemory::Space&, const DrawRequest&) { return false; }
bool GpuMetal::Dispatch(const GpuMemory::Space&, const DispatchRequest&) { return false; }
bool GpuMetal::GeometrySupported() { return false; }
bool GpuMetal::BuildGeometry(const GpuMemory::Space&, const GeometryRequest&) { return false; }
bool GpuMetal::HasGeometry(Types::U64) { return false; }
Types::U64 GpuMetal::GeometryBytes() { return 0; }
void GpuMetal::ReleaseGuestResources() {}
Types::U64 GpuMetal::NativeTextureBytes() { return 0; }
Types::U64 GpuMetal::DecodedTextureBytes() { return 0; }
void GpuMetal::ReleaseGeometry(Types::U64) {}
void GpuMetal::ReleaseAllGeometry() {}

bool GpuMetal::Fill(const GpuMemory::Space&, Surface::View&, Types::U32, Types::U32, Types::U32, Types::U32, const Types::U8*, Types::U32)
{
    return false;
}

bool GpuMetal::Copy(const GpuMemory::Space&, Surface::View&, Types::U32, Types::U32, Surface::View&, Types::U32, Types::U32, Types::U32,
                    Types::U32, Types::U32, Types::U32, Types::U32)
{
    return false;
}

void GpuMetal::BeginSubmission(const GpuMemory::Space&, Types::U64) {}
void GpuMetal::EndSubmission() {}
void GpuMetal::RunOnDevice(void (*work)(void*), void* opaque) { work(opaque); }
bool GpuMetal::Pending() { return false; }
bool GpuMetal::PendingWrites(Types::U64, Types::U64) { return false; }
void GpuMetal::Flush() {}
// Sem GPU do host não há escrita pendente: a leitura vai direto à memória do guest.
bool GpuMetal::Read(const GpuMemory::Space& space, Types::U64 iova, void* data, Types::U64 bytes)
{
    return GpuMemory::Read(space, iova, data, bytes);
}
void GpuMetal::SetCompletionNotifier(void (*)()) {}
Types::U64 GpuMetal::Submit() { return 0; }
void GpuMetal::Kick() {}
bool GpuMetal::Completed(Types::U64) { return true; }
bool GpuMetal::Timing(Types::U64, TicketTiming&) { return false; }
void GpuMetal::WaitForTicket(Types::U64) {}
bool GpuMetal::DeferWrite(const GpuMemory::Space&, Types::U64, const void*, Types::U64) { return false; }
const GpuMetal::Counters& GpuMetal::Totals() { return EMPTY_COUNTERS; }
void GpuMetal::ResetTotals() {}
void GpuMetal::ReportRefusals() {}
