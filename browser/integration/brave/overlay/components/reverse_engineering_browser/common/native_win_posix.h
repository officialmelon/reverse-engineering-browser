// Copyright 2026 The Reverse Engineering Browser Authors
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this file,
// You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef BRAVE_COMPONENTS_REVERSE_ENGINEERING_BROWSER_COMMON_NATIVE_WIN_POSIX_H_
#define BRAVE_COMPONENTS_REVERSE_ENGINEERING_BROWSER_COMMON_NATIVE_WIN_POSIX_H_

// The few POSIX calls the browser's local IPC clients make, over Winsock
// AF_UNIX stream sockets (docs/development/windows-ipc.md). The names are the
// POSIX ones inside namespace reb, so the socket code is one text on every
// platform. Include it on Windows only. It does not include <windows.h>.
//
// A descriptor is the SOCKET value as an int: Windows handle values fit in 32
// bits, and INVALID_SOCKET becomes -1.

#include <cstddef>
#include <cstdint>

// The values of <winsock2.h>, spelled as it spells them so that a translation
// unit which also includes it sees identical redefinitions.
#ifndef AF_UNIX
#define AF_UNIX 1
#endif
#ifndef SOCK_STREAM
#define SOCK_STREAM 1
#endif
#ifndef MSG_PEEK
#define MSG_PEEK 0x2
#endif
#ifndef POLLIN
#define POLLRDNORM 0x0100
#define POLLRDBAND 0x0200
#define POLLIN (POLLRDNORM | POLLRDBAND)
#define POLLPRI 0x0400
#define POLLWRNORM 0x0010
#define POLLOUT (POLLWRNORM)
#define POLLWRBAND 0x0020
#define POLLERR 0x0001
#define POLLHUP 0x0002
#define POLLNVAL 0x0004
#endif

namespace reb {

using ssize_t = std::ptrdiff_t;
using socklen_t = int;

struct sockaddr;
struct sockaddr_un {
  std::uint16_t sun_family;
  char sun_path[108];
};
struct pollfd {
  int fd;
  short events;
  short revents;
};

// A socket that sends without waiting must already be non-blocking.
inline constexpr int MSG_DONTWAIT = 0;
inline constexpr int F_GETFL = 3;
inline constexpr int F_SETFL = 4;
inline constexpr int O_NONBLOCK = 0x40000000;
inline constexpr int SHUT_RD = 0;
inline constexpr int SHUT_WR = 1;
inline constexpr int SHUT_RDWR = 2;
inline constexpr int PROT_READ = 1;
inline constexpr int PROT_WRITE = 2;
inline constexpr int MAP_PRIVATE = 2;
inline constexpr int MAP_ANONYMOUS = 0x20;
inline void* const MAP_FAILED = nullptr;
#ifndef STDERR_FILENO
inline constexpr int STDERR_FILENO = 2;
#endif

int socket(int family, int type, int protocol);
int bind(int descriptor, const sockaddr* address, socklen_t length);
int listen(int descriptor, int backlog);
int accept(int descriptor, sockaddr* address, socklen_t* length);
// Waits a bounded time for a connection a non-blocking socket has pending.
int connect(int descriptor, const sockaddr* address, socklen_t length);
ssize_t send(int descriptor, const void* data, std::size_t size, int flags);
ssize_t recv(int descriptor, void* data, std::size_t size, int flags);
// recv() on a socket.
ssize_t read(int descriptor, void* data, std::size_t size);
// Standard error only.
ssize_t write(int descriptor, const void* data, std::size_t size);
int close(int descriptor);
int shutdown(int descriptor, int how);
int poll(pollfd* descriptors, unsigned long count, int timeout_ms);
// F_GETFL answers 0 (blocking) for every socket: Winsock cannot be asked.
int fcntl(int descriptor, int command, int argument = 0);
// Anonymous private pages only.
void* mmap(void* address,
           std::size_t length,
           int protection,
           int flags,
           int descriptor,
           long offset);
int munmap(void* address, std::size_t length);

bool NativeSetSocketTimeouts(int descriptor, int seconds);
// A size of 0 leaves that buffer alone.
void NativeSetSocketBuffers(int descriptor, int send_bytes, int receive_bytes);
// Whether the process at the other end of a connected AF_UNIX socket runs as
// the user this process runs as.
bool NativeSameUser(int descriptor);

// The paths below are UTF-8, as in sockaddr_un.
bool NativeIsUnixSocket(const char* path);
bool NativeIsPlainDirectory(const char* path);
bool NativeRemoveFile(const char* path);
// Renames without replacing.
bool NativePublishFile(const char* from, const char* to);
// Reads at most `size` bytes of a file that is neither a directory nor a
// reparse point. Returns the count read, or -1.
ssize_t NativeReadPlainFile(const wchar_t* path, char* buffer, std::size_t size);

// base::ScopedFD for a socket.
class NativeScopedSocket {
 public:
  NativeScopedSocket() = default;
  explicit NativeScopedSocket(int descriptor);
  NativeScopedSocket(NativeScopedSocket&& other) noexcept;
  NativeScopedSocket& operator=(NativeScopedSocket&& other) noexcept;
  NativeScopedSocket(const NativeScopedSocket&) = delete;
  NativeScopedSocket& operator=(const NativeScopedSocket&) = delete;
  ~NativeScopedSocket();

  int get() const { return descriptor_; }
  bool is_valid() const { return descriptor_ >= 0; }

 private:
  int descriptor_ = -1;
};

}  // namespace reb

#endif  // BRAVE_COMPONENTS_REVERSE_ENGINEERING_BROWSER_COMMON_NATIVE_WIN_POSIX_H_
