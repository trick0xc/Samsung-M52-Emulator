#include "HostNet.hpp"

#include <cerrno>
#include <cstring>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

static constexpr std::size_t DRAIN_BYTES = 256;

HostNet::PollEntry HostNet::Watch(int socket, short events)
{
    PollEntry entry = {};
#if defined(_WIN32)
    entry.fd = static_cast<SOCKET>(socket);
#else
    entry.fd = socket;
#endif
    entry.events = events;
    entry.revents = 0;
    return entry;
}

#if defined(_WIN32)

static SOCKET Handle(int socket)
{
    return static_cast<SOCKET>(socket);
}

int HostNet::Poll(PollEntry* entries, std::size_t count, int timeoutMilliseconds)
{
    // WSAPoll reports POLLHUP whether or not it was asked for, so a half-closed socket the caller
    // has stopped watching would wake every call. Only pass it the entries that want something.
    thread_local std::vector<PollEntry> watched;
    thread_local std::vector<std::size_t> origins;
    watched.clear();
    origins.clear();
    for (std::size_t index = 0; index < count; ++index)
    {
        entries[index].revents = 0;
        if (entries[index].events == 0) continue;
        watched.push_back(entries[index]);
        origins.push_back(index);
    }
    if (watched.empty())
    {
        Sleep(static_cast<DWORD>(timeoutMilliseconds < 0 ? 0 : timeoutMilliseconds));
        return 0;
    }
    const int ready = WSAPoll(watched.data(), static_cast<ULONG>(watched.size()), timeoutMilliseconds);
    for (std::size_t index = 0; index < watched.size(); ++index) entries[origins[index]].revents = watched[index].revents;
    return ready;
}

void HostNet::Close(int socket)
{
    if (socket >= 0) closesocket(Handle(socket));
}

bool HostNet::SetNonBlocking(int socket)
{
    u_long enabled = 1;
    return ioctlsocket(Handle(socket), FIONBIO, &enabled) == 0;
}

bool HostNet::SetOption(int socket, int level, int name, int value)
{
    return setsockopt(Handle(socket), level, name, reinterpret_cast<const char*>(&value), sizeof(value)) == 0;
}

void HostNet::AllowAddressReuse(int) {}
void HostNet::SuppressSigpipe(int) {}

void HostNet::CloseOnExec(int socket)
{
    SetHandleInformation(reinterpret_cast<HANDLE>(Handle(socket)), HANDLE_FLAG_INHERIT, 0);
}

int HostNet::PendingError(int socket)
{
    int error = 0;
    int bytes = sizeof(error);
    if (getsockopt(Handle(socket), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &bytes) != 0) return WSAGetLastError();
    return error;
}

ssize_t HostNet::Send(int socket, const void* data, std::size_t bytes, int flags)
{
    const int request = bytes > INT32_MAX ? INT32_MAX : static_cast<int>(bytes);
    return send(Handle(socket), static_cast<const char*>(data), request, flags);
}

ssize_t HostNet::Receive(int socket, void* data, std::size_t bytes, int flags)
{
    const int request = bytes > INT32_MAX ? INT32_MAX : static_cast<int>(bytes);
    return recv(Handle(socket), static_cast<char*>(data), request, flags);
}

ssize_t HostNet::SendTo(int socket, const void* data, std::size_t bytes, const sockaddr* address, int addressBytes)
{
    const int request = bytes > INT32_MAX ? INT32_MAX : static_cast<int>(bytes);
    return sendto(Handle(socket), static_cast<const char*>(data), request, 0, address, addressBytes);
}

bool HostNet::WouldBlock()
{
    return WSAGetLastError() == WSAEWOULDBLOCK;
}

bool HostNet::ConnectPending()
{
    // A non-blocking connect on Windows reports WSAEWOULDBLOCK where BSD sockets report EINPROGRESS.
    const int error = WSAGetLastError();
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS;
}

bool HostNet::OpenWake(int& readEnd, int& writeEnd)
{
    readEnd = writeEnd = -1;
    const int reader = static_cast<int>(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    const int writer = static_cast<int>(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int addressBytes = sizeof(address);
    const bool ok = reader >= 0 && writer >= 0 && bind(Handle(reader), reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
                    getsockname(Handle(reader), reinterpret_cast<sockaddr*>(&address), &addressBytes) == 0 &&
                    connect(Handle(writer), reinterpret_cast<sockaddr*>(&address), addressBytes) == 0 && SetNonBlocking(reader) &&
                    SetNonBlocking(writer);
    if (!ok)
    {
        Close(reader);
        Close(writer);
        return false;
    }
    readEnd = reader;
    writeEnd = writer;
    return true;
}

void HostNet::Wake(int writeEnd)
{
    const char token = 1;
    send(Handle(writeEnd), &token, 1, 0);
}

void HostNet::DrainWake(int readEnd)
{
    char drain[DRAIN_BYTES];
    while (recv(Handle(readEnd), drain, sizeof(drain), 0) > 0)
    {
    }
}

#else

int HostNet::Poll(PollEntry* entries, std::size_t count, int timeoutMilliseconds)
{
    return poll(entries, static_cast<nfds_t>(count), timeoutMilliseconds);
}

void HostNet::Close(int socket)
{
    if (socket >= 0) close(socket);
}

bool HostNet::SetNonBlocking(int socket)
{
    const int flags = fcntl(socket, F_GETFL, 0);

    if (flags < 0) return false;

    return fcntl(socket, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool HostNet::SetOption(int socket, int level, int name, int value)
{
    return setsockopt(socket, level, name, &value, sizeof(value)) == 0;
}

void HostNet::AllowAddressReuse(int socket)
{
    SetOption(socket, SOL_SOCKET, SO_REUSEADDR, 1);
}

void HostNet::SuppressSigpipe(int socket)
{
#ifdef SO_NOSIGPIPE
    SetOption(socket, SOL_SOCKET, SO_NOSIGPIPE, 1);
#else
    (void)socket;
#endif
}

void HostNet::CloseOnExec(int socket)
{
    fcntl(socket, F_SETFD, FD_CLOEXEC);
}

int HostNet::PendingError(int socket)
{
    int error = 0;
    socklen_t bytes = sizeof(error);
    if (getsockopt(socket, SOL_SOCKET, SO_ERROR, &error, &bytes) != 0) return errno;
    return error;
}

ssize_t HostNet::Send(int socket, const void* data, std::size_t bytes, int flags)
{
#if defined(__linux__)
    // Linux has no SO_NOSIGPIPE; macOS sockets set it in SuppressSigpipe.
    flags |= MSG_NOSIGNAL;
#endif
    return send(socket, data, bytes, flags);
}

ssize_t HostNet::Receive(int socket, void* data, std::size_t bytes, int flags)
{
    return recv(socket, data, bytes, flags);
}

ssize_t HostNet::SendTo(int socket, const void* data, std::size_t bytes, const sockaddr* address, int addressBytes)
{
    return sendto(socket, data, bytes, 0, address, static_cast<socklen_t>(addressBytes));
}

bool HostNet::WouldBlock()
{
    return errno == EAGAIN || errno == EWOULDBLOCK;
}

bool HostNet::ConnectPending()
{
    return errno == EINPROGRESS;
}

bool HostNet::OpenWake(int& readEnd, int& writeEnd)
{
    int pipes[2];
    readEnd = writeEnd = -1;

    if (pipe(pipes) != 0) return false;

    SetNonBlocking(pipes[0]);
    SetNonBlocking(pipes[1]);
    readEnd = pipes[0];
    writeEnd = pipes[1];
    return true;
}

void HostNet::Wake(int writeEnd)
{
    const Types::U8 token = 1;

    if (write(writeEnd, &token, 1) < 0) return;
}

void HostNet::DrainWake(int readEnd)
{
    Types::U8 drain[DRAIN_BYTES];

    while (read(readEnd, drain, sizeof(drain)) > 0)
    {
    }
}

#endif

void HostNet::CloseWake(int& readEnd, int& writeEnd)
{
#if defined(_WIN32)
    Close(readEnd);
    Close(writeEnd);
#else
    if (readEnd >= 0) close(readEnd);
    if (writeEnd >= 0) close(writeEnd);
#endif
    readEnd = writeEnd = -1;
}
