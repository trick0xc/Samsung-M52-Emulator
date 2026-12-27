#include "HostOs.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#if defined(_WIN32)
#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#include <direct.h>
#include <io.h>
#include <malloc.h>
#include <timeapi.h>
#include <winioctl.h>
#else
#include <pthread.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(__APPLE__)
#include <sys/clonefile.h>
#elif defined(__linux__)
#include <linux/falloc.h>
#endif

#if defined(_WIN32)

static constexpr DWORD MAX_TRANSFER_BYTES = 1u << 30;
static constexpr UINT TIMER_RESOLUTION_MS = 1;

static HANDLE OsHandle(int descriptor)
{
    return reinterpret_cast<HANDLE>(_get_osfhandle(descriptor));
}

bool HostOs::Initialise()
{
    // Disk images, snapshots and keys are binary: never translate line endings. (The _fmode
    // global works with both msvcrt.dll and the UCRT; msvcrt.dll has no _set_fmode.)
    _fmode = _O_BINARY;
    WSADATA data = {};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
    {
        std::fprintf(stderr, "dm2q-emu: Winsock could not be started\n");
        return false;
    }
    // The scheduler paces guest time with short sleeps; the default 15.6 ms tick is too coarse.
    timeBeginPeriod(TIMER_RESOLUTION_MS);
    return true;
}

void HostOs::ConfigureThread(const char* name, ThreadClass threadClass)
{
    using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    static const SetDescription setDescription = reinterpret_cast<SetDescription>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription")));
    if (setDescription && name)
    {
        wchar_t wide[64] = {};
        MultiByteToWideChar(CP_UTF8, 0, name, -1, wide, static_cast<int>(sizeof(wide) / sizeof(wide[0])) - 1);
        setDescription(GetCurrentThread(), wide);
    }
    int priority = THREAD_PRIORITY_NORMAL;
    if (threadClass == ThreadClass::UserInteractive) priority = THREAD_PRIORITY_ABOVE_NORMAL;
    if (threadClass == ThreadClass::Utility) priority = THREAD_PRIORITY_BELOW_NORMAL;
    SetThreadPriority(GetCurrentThread(), priority);
}

static Types::U64 PerformanceNanos()
{
    static const Types::U64 frequency = []() {
        LARGE_INTEGER value = {};
        QueryPerformanceFrequency(&value);
        return static_cast<Types::U64>(value.QuadPart);
    }();
    LARGE_INTEGER counter = {};
    QueryPerformanceCounter(&counter);
    const Types::U64 ticks = static_cast<Types::U64>(counter.QuadPart);
    return ticks / frequency * 1000000000ull + ticks % frequency * 1000000000ull / frequency;
}

Types::U64 HostOs::MonotonicNanos() { return PerformanceNanos(); }
Types::U64 HostOs::UptimeNanos() { return PerformanceNanos(); }

bool HostOs::RandomBytes(void* output, std::size_t bytes)
{
    auto* cursor = static_cast<UCHAR*>(output);
    while (bytes != 0)
    {
        const ULONG chunk = bytes > MAX_TRANSFER_BYTES ? MAX_TRANSFER_BYTES : static_cast<ULONG>(bytes);
        if (BCryptGenRandom(nullptr, cursor, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return false;
        cursor += chunk;
        bytes -= chunk;
    }
    return true;
}

bool HostOs::MakeDirectory(const char* path)
{
    return _mkdir(path) == 0 || errno == EEXIST;
}

void* HostOs::AlignedAlloc(std::size_t alignment, std::size_t bytes) { return _aligned_malloc(bytes, alignment); }
void HostOs::AlignedFree(void* pointer) { _aligned_free(pointer); }

const void* HostOs::FindBytes(const void* haystack, std::size_t haystackBytes, const void* needle, std::size_t needleBytes)
{
    if (needleBytes == 0) return haystack;
    if (haystackBytes < needleBytes) return nullptr;
    const auto* bytes = static_cast<const unsigned char*>(haystack);
    const auto* pattern = static_cast<const unsigned char*>(needle);
    const std::size_t last = haystackBytes - needleBytes;
    for (std::size_t index = 0; index <= last; ++index)
    {
        const void* first = std::memchr(bytes + index, pattern[0], last - index + 1);
        if (!first) return nullptr;
        index = static_cast<std::size_t>(static_cast<const unsigned char*>(first) - bytes);
        if (std::memcmp(bytes + index, pattern, needleBytes) == 0) return bytes + index;
    }
    return nullptr;
}

ssize_t HostOs::ReadAt(int descriptor, void* buffer, std::size_t bytes, Types::U64 offset)
{
    const HANDLE handle = OsHandle(descriptor);
    if (handle == INVALID_HANDLE_VALUE)
    {
        errno = EBADF;
        return -1;
    }
    OVERLAPPED position = {};
    position.Offset = static_cast<DWORD>(offset);
    position.OffsetHigh = static_cast<DWORD>(offset >> 32);
    const DWORD request = bytes > MAX_TRANSFER_BYTES ? MAX_TRANSFER_BYTES : static_cast<DWORD>(bytes);
    DWORD transferred = 0;
    if (!ReadFile(handle, buffer, request, &transferred, &position))
    {
        if (GetLastError() == ERROR_HANDLE_EOF) return 0;
        errno = EIO;
        return -1;
    }
    return static_cast<ssize_t>(transferred);
}

ssize_t HostOs::WriteAt(int descriptor, const void* buffer, std::size_t bytes, Types::U64 offset)
{
    const HANDLE handle = OsHandle(descriptor);
    if (handle == INVALID_HANDLE_VALUE)
    {
        errno = EBADF;
        return -1;
    }
    OVERLAPPED position = {};
    position.Offset = static_cast<DWORD>(offset);
    position.OffsetHigh = static_cast<DWORD>(offset >> 32);
    const DWORD request = bytes > MAX_TRANSFER_BYTES ? MAX_TRANSFER_BYTES : static_cast<DWORD>(bytes);
    DWORD transferred = 0;
    if (!WriteFile(handle, buffer, request, &transferred, &position))
    {
        errno = GetLastError() == ERROR_DISK_FULL ? ENOSPC : EIO;
        return -1;
    }
    return static_cast<ssize_t>(transferred);
}

bool HostOs::SyncFile(int descriptor) { return _commit(descriptor) == 0; }

bool HostOs::RestrictToOwner(int)
{
    // New files inherit the user profile's access control list, which already keeps other users out.
    return true;
}

bool HostOs::PunchHole(int descriptor, Types::U64 offset, Types::U64 length)
{
    const HANDLE handle = OsHandle(descriptor);
    if (handle == INVALID_HANDLE_VALUE) return false;
    // FSCTL_SET_ZERO_DATA only frees the range on a sparse file and writes zeros otherwise, so mark
    // the file sparse first. That is idempotent and leaves its contents alone.
    DWORD returned = 0;
    DeviceIoControl(handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr);
    FILE_ZERO_DATA_INFORMATION range = {};
    range.FileOffset.QuadPart = static_cast<LONGLONG>(offset);
    range.BeyondFinalZero.QuadPart = static_cast<LONGLONG>(offset + length);
    return DeviceIoControl(handle, FSCTL_SET_ZERO_DATA, &range, sizeof(range), nullptr, 0, &returned, nullptr) != 0;
}

bool HostOs::RenameOver(const char* fromPath, const char* toPath)
{
    return MoveFileExA(fromPath, toPath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

bool HostOs::CloneFile(const char* sourcePath, const char* destinationPath)
{
    return CopyFileA(sourcePath, destinationPath, FALSE) != 0;
}

const char* HostOs::CloneFileFailureHint() { return "the copy failed (is there enough free disk space?)"; }

void* HostOs::ReserveZeroed(Types::U64 bytes)
{
    // Committed pages are charged against RAM plus the page file but only backed once touched.
    // Write watching lets snapshots skip pages the guest never wrote, as mincore does on macOS.
    void* memory = VirtualAlloc(nullptr, static_cast<SIZE_T>(bytes), MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    if (!memory)
        std::fprintf(stderr, "dm2q-emu: Windows could not commit %llu MiB of memory; enlarge the page file or lower --ram\n",
                     static_cast<unsigned long long>(bytes >> 20));
    return memory;
}

bool HostOs::ResetZeroed(void* base, Types::U64 bytes)
{
    if (!VirtualFree(base, static_cast<SIZE_T>(bytes), MEM_DECOMMIT)) return false;
    if (VirtualAlloc(base, static_cast<SIZE_T>(bytes), MEM_COMMIT, PAGE_READWRITE) != base) return false;
    ResetWriteWatch(base, static_cast<SIZE_T>(bytes));
    return true;
}

void HostOs::ReleaseZeroed(void* base, Types::U64)
{
    if (base) VirtualFree(base, 0, MEM_RELEASE);
}

Types::U64 HostOs::PageBytes()
{
    static const Types::U64 bytes = []() {
        SYSTEM_INFO information = {};
        GetSystemInfo(&information);
        return static_cast<Types::U64>(information.dwPageSize);
    }();
    return bytes;
}

bool HostOs::TouchedPages(void* base, Types::U64 bytes, std::vector<char>& touched)
{
    const Types::U64 pageBytes = PageBytes();
    const std::size_t count = static_cast<std::size_t>((bytes + pageBytes - 1) / pageBytes);
    thread_local std::vector<void*> written;
    written.resize(count);
    touched.assign(count, 0);
    ULONG_PTR found = count;
    DWORD granularity = 0;
    if (GetWriteWatch(0, base, static_cast<SIZE_T>(bytes), written.data(), &found, &granularity) != 0) return false;
    for (ULONG_PTR index = 0; index < found; ++index)
    {
        const std::size_t page = static_cast<std::size_t>(
            static_cast<Types::U64>(static_cast<char*>(written[index]) - static_cast<char*>(base)) / pageBytes);
        if (page < count) touched[page] = 1;
    }
    return true;
}

const void* HostOs::MapReadOnly(int descriptor, Types::U64 bytes)
{
    const HANDLE handle = OsHandle(descriptor);
    if (handle == INVALID_HANDLE_VALUE || bytes == 0) return nullptr;
    const HANDLE mapping = CreateFileMappingW(handle, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mapping) return nullptr;
    const void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(bytes));
    CloseHandle(mapping);
    return view;
}

void HostOs::UnmapReadOnly(const void* base, Types::U64)
{
    if (base) UnmapViewOfFile(base);
}

static bool IdentifyHandle(HANDLE handle, HostOs::FileIdentity& identity)
{
    // FILETIME counts 100 ns intervals since 1601.
    static constexpr Types::U64 FILETIME_NANOS = 100ull;
    BY_HANDLE_FILE_INFORMATION information = {};
    if (handle == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(handle, &information)) return false;
    identity.sizeBytes = (static_cast<Types::U64>(information.nFileSizeHigh) << 32) | information.nFileSizeLow;
    identity.deviceId = information.dwVolumeSerialNumber;
    identity.inode = (static_cast<Types::U64>(information.nFileIndexHigh) << 32) | information.nFileIndexLow;
    const Types::U64 written =
        (static_cast<Types::U64>(information.ftLastWriteTime.dwHighDateTime) << 32) | information.ftLastWriteTime.dwLowDateTime;
    identity.modifiedNanos = written * FILETIME_NANOS;
    return true;
}

bool HostOs::IdentifyFile(int descriptor, FileIdentity& identity)
{
    return IdentifyHandle(OsHandle(descriptor), identity);
}

bool HostOs::IdentifyPath(const char* path, FileIdentity& identity)
{
    const HANDLE handle = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                      FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    const bool identified = IdentifyHandle(handle, identity);
    CloseHandle(handle);
    return identified;
}

#else

bool HostOs::Initialise() { return true; }

void HostOs::ConfigureThread(const char* name, ThreadClass threadClass)
{
#if defined(__APPLE__)
    qos_class_t qos = QOS_CLASS_USER_INITIATED;
    if (threadClass == ThreadClass::UserInteractive) qos = QOS_CLASS_USER_INTERACTIVE;
    if (threadClass == ThreadClass::Utility) qos = QOS_CLASS_UTILITY;
    pthread_set_qos_class_self_np(qos, 0);
    if (name) pthread_setname_np(name);
#else
    (void)threadClass;
    if (name)
    {
        char shortName[16] = {};
        std::snprintf(shortName, sizeof(shortName), "%s", name);
        pthread_setname_np(pthread_self(), shortName);
    }
#endif
}

#if defined(__APPLE__)
Types::U64 HostOs::MonotonicNanos() { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }
Types::U64 HostOs::UptimeNanos() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
#else
static Types::U64 ClockNanos(clockid_t clock)
{
    timespec now = {};
    clock_gettime(clock, &now);
    return static_cast<Types::U64>(now.tv_sec) * 1000000000ull + static_cast<Types::U64>(now.tv_nsec);
}
Types::U64 HostOs::MonotonicNanos() { return ClockNanos(CLOCK_MONOTONIC_RAW); }
Types::U64 HostOs::UptimeNanos() { return ClockNanos(CLOCK_MONOTONIC); }
#endif

bool HostOs::RandomBytes(void* output, std::size_t bytes)
{
    static constexpr std::size_t ENTROPY_CHUNK_BYTES = 256;
    auto* cursor = static_cast<unsigned char*>(output);
    while (bytes != 0)
    {
        const std::size_t chunk = bytes > ENTROPY_CHUNK_BYTES ? ENTROPY_CHUNK_BYTES : bytes;
        if (getentropy(cursor, chunk) != 0) return false;
        cursor += chunk;
        bytes -= chunk;
    }
    return true;
}

bool HostOs::MakeDirectory(const char* path)
{
    return ::mkdir(path, 0755) == 0 || errno == EEXIST;
}

void* HostOs::AlignedAlloc(std::size_t alignment, std::size_t bytes) { return std::aligned_alloc(alignment, bytes); }
void HostOs::AlignedFree(void* pointer) { std::free(pointer); }

const void* HostOs::FindBytes(const void* haystack, std::size_t haystackBytes, const void* needle, std::size_t needleBytes)
{
    return memmem(haystack, haystackBytes, needle, needleBytes);
}

ssize_t HostOs::ReadAt(int descriptor, void* buffer, std::size_t bytes, Types::U64 offset)
{
    return pread(descriptor, buffer, bytes, static_cast<off_t>(offset));
}

ssize_t HostOs::WriteAt(int descriptor, const void* buffer, std::size_t bytes, Types::U64 offset)
{
    return pwrite(descriptor, buffer, bytes, static_cast<off_t>(offset));
}

bool HostOs::SyncFile(int descriptor) { return fsync(descriptor) == 0; }
bool HostOs::RenameOver(const char* fromPath, const char* toPath) { return std::rename(fromPath, toPath) == 0; }
bool HostOs::RestrictToOwner(int descriptor) { return fchmod(descriptor, 0600) == 0; }

bool HostOs::PunchHole(int descriptor, Types::U64 offset, Types::U64 length)
{
#if defined(__APPLE__)
    fpunchhole_t hole = {};
    hole.fp_offset = static_cast<off_t>(offset);
    hole.fp_length = static_cast<off_t>(length);
    return ::fcntl(descriptor, F_PUNCHHOLE, &hole) == 0;
#elif defined(__linux__)
    return fallocate(descriptor, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(offset), static_cast<off_t>(length)) == 0;
#else
    (void)descriptor;
    (void)offset;
    (void)length;
    return false;
#endif
}

#if defined(__APPLE__)
bool HostOs::CloneFile(const char* sourcePath, const char* destinationPath)
{
    return clonefile(sourcePath, destinationPath, 0) == 0;
}

const char* HostOs::CloneFileFailureHint() { return "both must be on the same APFS volume"; }
#else
bool HostOs::CloneFile(const char* sourcePath, const char* destinationPath)
{
    static constexpr std::size_t COPY_CHUNK_BYTES = 1u << 20;
    std::FILE* source = std::fopen(sourcePath, "rb");
    if (!source) return false;
    std::FILE* destination = std::fopen(destinationPath, "wb");
    if (!destination)
    {
        std::fclose(source);
        return false;
    }
    char* chunk = static_cast<char*>(std::malloc(COPY_CHUNK_BYTES));
    bool ok = chunk != nullptr;
    while (ok)
    {
        const std::size_t got = std::fread(chunk, 1, COPY_CHUNK_BYTES, source);
        if (got == 0)
        {
            ok = !std::ferror(source);
            break;
        }
        ok = std::fwrite(chunk, 1, got, destination) == got;
    }
    std::free(chunk);
    std::fclose(source);
    if (std::fclose(destination) != 0) ok = false;
    return ok;
}

const char* HostOs::CloneFileFailureHint() { return "the copy failed (is there enough free disk space?)"; }
#endif

void* HostOs::ReserveZeroed(Types::U64 bytes)
{
    void* mapped = mmap(nullptr, static_cast<size_t>(bytes), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return mapped == MAP_FAILED ? nullptr : mapped;
}

bool HostOs::ResetZeroed(void* base, Types::U64 bytes)
{
    void* mapped = mmap(base, static_cast<size_t>(bytes), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    return mapped == base;
}

void HostOs::ReleaseZeroed(void* base, Types::U64 bytes)
{
    if (base) munmap(base, static_cast<size_t>(bytes));
}

Types::U64 HostOs::PageBytes()
{
    static const Types::U64 bytes = static_cast<Types::U64>(getpagesize());
    return bytes;
}

bool HostOs::TouchedPages(void* base, Types::U64 bytes, std::vector<char>& touched)
{
    touched.resize(static_cast<size_t>((bytes + PageBytes() - 1) / PageBytes()));
#if defined(__APPLE__)
    return mincore(reinterpret_cast<caddr_t>(base), static_cast<size_t>(bytes), touched.data()) == 0;
#else
    return mincore(base, static_cast<size_t>(bytes), reinterpret_cast<unsigned char*>(touched.data())) == 0;
#endif
}

const void* HostOs::MapReadOnly(int descriptor, Types::U64 bytes)
{
    void* mapping = mmap(nullptr, static_cast<size_t>(bytes), PROT_READ, MAP_PRIVATE, descriptor, 0);
    return mapping == MAP_FAILED ? nullptr : mapping;
}

void HostOs::UnmapReadOnly(const void* base, Types::U64 bytes)
{
    if (base) munmap(const_cast<void*>(base), static_cast<size_t>(bytes));
}

static void IdentifyStat(const struct stat& information, HostOs::FileIdentity& identity)
{
#if defined(__APPLE__)
    const timespec& modified = information.st_mtimespec;
#else
    const timespec& modified = information.st_mtim;
#endif
    identity.sizeBytes = static_cast<Types::U64>(information.st_size);
    identity.deviceId = static_cast<Types::U64>(information.st_dev);
    identity.inode = static_cast<Types::U64>(information.st_ino);
    identity.modifiedNanos = static_cast<Types::U64>(modified.tv_sec) * 1000000000ULL + static_cast<Types::U64>(modified.tv_nsec);
}

bool HostOs::IdentifyFile(int descriptor, FileIdentity& identity)
{
    struct stat information;
    if (fstat(descriptor, &information) != 0) return false;
    IdentifyStat(information, identity);
    return true;
}

bool HostOs::IdentifyPath(const char* path, FileIdentity& identity)
{
    struct stat information;
    if (stat(path, &information) != 0) return false;
    IdentifyStat(information, identity);
    return true;
}

#endif
