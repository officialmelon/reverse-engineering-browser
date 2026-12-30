// The Winsock half of the shim. winsock2.h declares socket(), bind() and the
// rest with its own types, so this file does not see reb_posix.hpp.
#include <winsock2.h>
#include <ws2tcpip.h>

#include <afunix.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>

#include "sockets.hpp"

#ifndef SIO_AF_UNIX_GETPEERPID
#define SIO_AF_UNIX_GETPEERPID _WSAIOR(IOC_VENDOR, 256)
#endif

namespace reb::win::sockets {
namespace {

void Startup() {
  static const bool started = [] {
    WSADATA data{};
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  static_cast<void>(started);
}

int Fail() {
  switch (WSAGetLastError()) {
    case WSAEINTR:
      errno = EINTR;
      break;
    case WSAEWOULDBLOCK:
    case WSAETIMEDOUT:
      errno = EAGAIN;
      break;
    case WSAECONNRESET:
      errno = ECONNRESET;
      break;
    case WSAECONNABORTED:
      errno = ECONNABORTED;
      break;
    case WSAECONNREFUSED:
      errno = ECONNREFUSED;
      break;
    case WSAESHUTDOWN:
      errno = EPIPE;
      break;
    case WSAEADDRINUSE:
      errno = EADDRINUSE;
      break;
    case WSAENOTCONN:
      errno = ENOTCONN;
      break;
    case WSAEINVAL:
      errno = EINVAL;
      break;
    case WSAENOTSOCK:
      errno = ENOTSOCK;
      break;
    case WSAEACCES:
      errno = EACCES;
      break;
    case WSAENETDOWN:
      errno = ENETDOWN;
      break;
    case WSAENOBUFS:
      errno = ENOBUFS;
      break;
    default:
      errno = EIO;
      break;
  }
  return -1;
}

}  // namespace

std::uintptr_t Open() {
  Startup();
  const SOCKET s = WSASocketW(AF_UNIX, SOCK_STREAM, 0, nullptr, 0,
                              WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
  if (s == INVALID_SOCKET) {
    Fail();
    return kInvalid;
  }
  return s;
}

void Close(const std::uintptr_t s) {
  closesocket(s);
}

int Bind(const std::uintptr_t s, const void* address, const int length) {
  return bind(s, static_cast<const sockaddr*>(address), length) == 0 ? 0 : Fail();
}

int Connect(const std::uintptr_t s, const void* address, const int length) {
  return connect(s, static_cast<const sockaddr*>(address), length) == 0 ? 0 : Fail();
}

int Listen(const std::uintptr_t s, const int backlog) {
  return listen(s, backlog) == 0 ? 0 : Fail();
}

std::uintptr_t Accept(const std::uintptr_t s) {
  const SOCKET accepted = accept(s, nullptr, nullptr);
  if (accepted == INVALID_SOCKET) {
    Fail();
    return kInvalid;
  }
  SetHandleInformation(reinterpret_cast<HANDLE>(accepted), HANDLE_FLAG_INHERIT, 0);
  return accepted;
}

long long Send(const std::uintptr_t s, const void* data, const std::size_t size) {
  const int chunk = size > 0x40000000U ? 0x40000000 : static_cast<int>(size);
  const int sent = send(s, static_cast<const char*>(data), chunk, 0);
  return sent >= 0 ? sent : Fail();
}

long long Receive(const std::uintptr_t s, void* data, const std::size_t size) {
  const int chunk = size > 0x40000000U ? 0x40000000 : static_cast<int>(size);
  const int got = recv(s, static_cast<char*>(data), chunk, 0);
  return got >= 0 ? got : Fail();
}

int Shutdown(const std::uintptr_t s, const int how) {
  return shutdown(s, how) == 0 ? 0 : Fail();
}

int SetOption(const std::uintptr_t s, const int level, const int option, const void* value,
              const int size) {
  return setsockopt(s, level, option, static_cast<const char*>(value), size) == 0 ? 0 : Fail();
}

int GetOption(const std::uintptr_t s, const int level, const int option, void* value, int* size) {
  return getsockopt(s, level, option, static_cast<char*>(value), size) == 0 ? 0 : Fail();
}

int SetNonBlocking(const std::uintptr_t s, const bool on) {
  u_long mode = on ? 1 : 0;
  return ioctlsocket(s, FIONBIO, &mode) == 0 ? 0 : Fail();
}

int Poll(PollEntry* entries, const std::size_t count, const int timeout_ms) {
  constexpr std::size_t kMost = 64;
  if (count > kMost) {
    errno = EINVAL;
    return -1;
  }
  WSAPOLLFD set[kMost]{};
  for (std::size_t i = 0; i < count; ++i) {
    set[i].fd = entries[i].socket;
    set[i].events = static_cast<SHORT>((entries[i].read ? POLLRDNORM : 0) |
                                       (entries[i].write ? POLLWRNORM : 0));
  }
  const int ready = WSAPoll(set, static_cast<ULONG>(count), timeout_ms);
  if (ready < 0) {
    return Fail();
  }
  for (std::size_t i = 0; i < count; ++i) {
    entries[i].readable = (set[i].revents & POLLRDNORM) != 0;
    entries[i].writable = (set[i].revents & POLLWRNORM) != 0;
    entries[i].error = (set[i].revents & POLLERR) != 0;
    entries[i].hangup = (set[i].revents & POLLHUP) != 0;
  }
  return ready;
}

unsigned long PeerProcess(const std::uintptr_t s) {
  DWORD pid = 0;
  DWORD returned = 0;
  if (WSAIoctl(s, SIO_AF_UNIX_GETPEERPID, nullptr, 0, &pid, sizeof(pid), &returned, nullptr,
               nullptr) != 0) {
    Fail();
    return 0;
  }
  return pid;
}

}  // namespace reb::win::sockets
