#pragma once

#include "Types.hpp"

#include <cstddef>
#include <sys/types.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
// Legacy 16-bit pointer qualifiers from windef.h; they would erase members named near and far.
#undef near
#undef far
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#endif

// BSD sockets on macOS and Winsock on Windows behind one set of calls. Sockets stay plain int
// handles everywhere: Windows SOCKET values are kernel handles, which fit in 32 bits.
namespace HostNet
{
#if defined(_WIN32)
    using PollEntry = WSAPOLLFD;
    static constexpr int SHUTDOWN_WRITE = SD_SEND;
    // WSAPoll on Windows 10 before version 2004 never reports a failed non-blocking connect.
    static constexpr bool POLL_REPORTS_FAILED_CONNECT = false;
#else
    using PollEntry = pollfd;
    static constexpr int SHUTDOWN_WRITE = SHUT_WR;
    static constexpr bool POLL_REPORTS_FAILED_CONNECT = true;
#endif

    PollEntry Watch(int socket, short events);
    // Sockets only: Windows cannot poll pipes, files or FIFOs. On Windows an entry that asks for
    // no events is left out and comes back empty; WSAPoll would report its hang-up on every call.
    int Poll(PollEntry* entries, std::size_t count, int timeoutMilliseconds);

    void Close(int socket);
    bool SetNonBlocking(int socket);
    bool SetOption(int socket, int level, int name, int value);
    // Lets a listener rebind a port in TIME_WAIT. Windows allows that already, and its
    // SO_REUSEADDR would let a second emulator steal the port, so it is left off there.
    void AllowAddressReuse(int socket);
    // Keeps a write to a closed peer from raising SIGPIPE (Windows never raises it).
    void SuppressSigpipe(int socket);
    void CloseOnExec(int socket);
    // The pending error of a non-blocking connect, 0 once connected.
    int PendingError(int socket);

    ssize_t Send(int socket, const void* data, std::size_t bytes, int flags = 0);
    ssize_t Receive(int socket, void* data, std::size_t bytes, int flags = 0);
    ssize_t SendTo(int socket, const void* data, std::size_t bytes, const sockaddr* address, int addressBytes);

    // The last socket call failed only because the socket is non-blocking.
    bool WouldBlock();
    // A non-blocking connect returned before the connection was made.
    bool ConnectPending();

    // Wakes a Poll loop from another thread: a pipe on macOS, a loopback UDP socket on Windows.
    // Both ends are non-blocking and the read end can be passed to Watch.
    bool OpenWake(int& readEnd, int& writeEnd);
    void Wake(int writeEnd);
    void DrainWake(int readEnd);
    void CloseWake(int& readEnd, int& writeEnd);
}
