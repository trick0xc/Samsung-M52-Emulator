#include "HostVideo.hpp"

// Hardware video decoding goes through VideoToolbox on macOS. Hosts without a decoder report
// none, and the guest's video sessions fail to start instead of producing frames.
bool HostVideo::Available() { return false; }
HostVideo::Decoder* HostVideo::Create(Codec) { return nullptr; }
void HostVideo::Destroy(Decoder*) {}
bool HostVideo::Decode(Decoder*, const Types::U8*, Types::U64, Types::U64) { return false; }
void HostVideo::Flush(Decoder*) {}
bool HostVideo::TakeFrame(Decoder*, Frame&) { return false; }
Types::U32 HostVideo::PendingFrames(Decoder*) { return 0; }
