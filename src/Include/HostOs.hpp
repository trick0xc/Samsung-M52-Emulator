#pragma once

#include "Types.hpp"

#include <cstddef>
#include <vector>
#include <fcntl.h>
#include <sys/types.h>

// Host operating system services that differ between macOS and Windows. The macOS
// implementations are the calls the emulator used before the Windows port.
namespace HostOs
{
    enum class ThreadClass
    {
        Utility,
        UserInitiated,
        UserInteractive
    };

    // Run first in main: on Windows this sets binary file mode, starts Winsock and
    // raises the timer resolution. Returns false when the host cannot run the emulator.
    bool Initialise();

    void ConfigureThread(const char* name, ThreadClass threadClass);

    // Monotonic time that keeps counting while the host sleeps.
    Types::U64 MonotonicNanos();
    // Monotonic time that stops while the host sleeps.
    Types::U64 UptimeNanos();

    bool RandomBytes(void* output, std::size_t bytes);

    // True when the directory was created or already exists.
    bool MakeDirectory(const char* path);

    void* AlignedAlloc(std::size_t alignment, std::size_t bytes);
    void AlignedFree(void* pointer);

    const void* FindBytes(const void* haystack, std::size_t haystackBytes, const void* needle, std::size_t needleBytes);

    // Positioned reads and writes, as pread and pwrite. On Windows they move the descriptor's file
    // position, so do not mix them with read, write or lseek on the same descriptor.
    ssize_t ReadAt(int descriptor, void* buffer, std::size_t bytes, Types::U64 offset);
    ssize_t WriteAt(int descriptor, const void* buffer, std::size_t bytes, Types::U64 offset);

    bool SyncFile(int descriptor);
    bool RestrictToOwner(int descriptor);
    bool PunchHole(int descriptor, Types::U64 offset, Types::U64 length);
    // Renames over an existing file, as POSIX rename does. Windows' C runtime refuses that.
    bool RenameOver(const char* fromPath, const char* toPath);
    // A copy-on-write clone on macOS (APFS); a full copy elsewhere.
    bool CloneFile(const char* sourcePath, const char* destinationPath);
    const char* CloneFileFailureHint();

    // Zero-filled anonymous memory whose pages are only backed once touched.
    void* ReserveZeroed(Types::U64 bytes);
    bool ResetZeroed(void* base, Types::U64 bytes);
    void ReleaseZeroed(void* base, Types::U64 bytes);

    Types::U64 PageBytes();
    // One entry per host page of memory from ReserveZeroed, nonzero where the page may hold data:
    // resident or swapped out on macOS, written since allocation or reset on Windows.
    bool TouchedPages(void* base, Types::U64 bytes, std::vector<char>& touched);

    const void* MapReadOnly(int descriptor, Types::U64 bytes);
    void UnmapReadOnly(const void* base, Types::U64 bytes);

    // Identifies a file across renames: the inode on macOS, the volume serial and file index on Windows.
    struct FileIdentity
    {
        Types::U64 sizeBytes;
        Types::U64 deviceId;
        Types::U64 inode;
        Types::U64 modifiedNanos;
    };

    bool IdentifyFile(int descriptor, FileIdentity& identity);
    bool IdentifyPath(const char* path, FileIdentity& identity);
}

#if defined(_WIN32) && !defined(O_CLOEXEC)
#define O_CLOEXEC _O_NOINHERIT
#endif
