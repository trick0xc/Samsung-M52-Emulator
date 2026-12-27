#include "HostAudio.hpp"

// Hosts without an audio output: the guest's sound still runs in time, and nobody hears it.
bool HostAudio::PlatformStart() { return false; }
void HostAudio::PlatformWake() {}
void HostAudio::PlatformStop() {}
