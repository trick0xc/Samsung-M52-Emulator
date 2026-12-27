#include "Hvf.hpp"

// Hypervisor.framework only exists on Apple silicon Macs. Every other host runs the guest on the
// interpreter, so Available() is false and Machine never calls the rest.
bool Hvf::Available() { return false; }
Types::U64 Hvf::VirtualCounter() { return 0; }
Types::U64 Hvf::RedistributorBase() { return 0; }
bool Hvf::PatchDeviceTree(void*, Types::U64) { return false; }
Types::Status Hvf::Initialise(Types::U32) { return Types::Status::Unsupported; }
void Hvf::Shutdown() {}
void Hvf::RequestStop() {}

Machine::RunResult Hvf::Run(Types::U64, Machine::SliceHook, void*)
{
    Machine::RunResult result = {};
    result.status = Types::Status::Unsupported;
    result.stopReason = LastError();
    return result;
}

void Hvf::RegisterSnapshot() {}
bool Hvf::RequestSnapshot(const char*) { return false; }
const char* Hvf::LastError() { return "this host has no Hypervisor.framework; the interpreter backend runs the guest"; }
void Hvf::StatsLine(std::string&) {}
