// Copyright 2026 The Reverse Engineering Browser Authors
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this file,
// You can obtain one at https://mozilla.org/MPL/2.0/.

#ifdef UNSAFE_BUFFERS_BUILD
// Winsock and Win32 take pointers and sizes.
#pragma allow_unsafe_buffers
#endif

#include <winsock2.h>

#include <ws2tcpip.h>

#include <afunix.h>
#include <windows.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <string>

#include "brave/components/reverse_engineering_browser/common/native_win_posix.h"

#ifndef SIO_AF_UNIX_GETPEERPID
#define SIO_AF_UNIX_GETPEERPID _WSAIOR(IOC_VENDOR, 256)
#endif

namespace reb {
namespace {

// How long connect() waits for a listener that has not answered yet.
constexpr int kConnectWaitMs = 1000;
constexpr DWORD kUnixSocketTag = 0x80000023;  // IO_REPARSE_TAG_AF_UNIX

bool StartWinsock() {
  static const bool started = [] {
    WSADATA data = {};
    return ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  return started;
}

SOCKET ToSocket(const int descriptor) {
  return descriptor < 0 ? INVALID_SOCKET
                        : static_cast<SOCKET>(static_cast<unsigned int>(descriptor));
}

void SetErrnoFromWinsock() {
  switch (::WSAGetLastError()) {
    case WSAEWOULDBLOCK:
      errno = EWOULDBLOCK;
      break;
    case WSAEINTR:
      errno = EINTR;
      break;
    default:
      errno = EIO;
      break;
  }
}

int Result(const int result) {
  if (result == SOCKET_ERROR) {
    SetErrnoFromWinsock();
    return -1;
  }
  return result;
}

int ClampSize(const std::size_t size) {
  return static_cast<int>(std::min<std::size_t>(size, INT_MAX));
}

std::wstring Wide(const char* utf8) {
  const int size = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, nullptr, 0);
  if (size <= 1) {
    return std::wstring();
  }
  std::wstring wide(static_cast<std::size_t>(size), L'\0');
  ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, wide.data(), size);
  wide.resize(static_cast<std::size_t>(size - 1));
  return wide;
}

// The SID of the user a process runs as, in `buffer`. Null on any failure.
PSID ProcessUser(const HANDLE process, BYTE (&buffer)[256]) {
  HANDLE token = nullptr;
  if (!::OpenProcessToken(process, TOKEN_QUERY, &token)) {
    return nullptr;
  }
  DWORD size = 0;
  const BOOL read = ::GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &size);
  ::CloseHandle(token);
  return read ? reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid : nullptr;
}

}  // namespace

int socket(const int family, const int type, const int protocol) {
  if (!StartWinsock()) {
    errno = EIO;
    return -1;
  }
  const SOCKET created =
      ::WSASocketW(family, type, protocol, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
  if (created == INVALID_SOCKET) {
    SetErrnoFromWinsock();
    return -1;
  }
  return static_cast<int>(created);
}

int bind(const int descriptor, const sockaddr* address, const socklen_t length) {
  return Result(
      ::bind(ToSocket(descriptor), reinterpret_cast<const ::sockaddr*>(address), length));
}

int listen(const int descriptor, const int backlog) {
  return Result(::listen(ToSocket(descriptor), backlog));
}

int accept(const int descriptor, sockaddr* address, socklen_t* length) {
  const SOCKET accepted =
      ::accept(ToSocket(descriptor), reinterpret_cast<::sockaddr*>(address), length);
  if (accepted == INVALID_SOCKET) {
    SetErrnoFromWinsock();
    return -1;
  }
  ::SetHandleInformation(reinterpret_cast<HANDLE>(accepted), HANDLE_FLAG_INHERIT, 0);
  return static_cast<int>(accepted);
}

int connect(const int descriptor, const sockaddr* address, const socklen_t length) {
  const SOCKET connecting = ToSocket(descriptor);
  if (::connect(connecting, reinterpret_cast<const ::sockaddr*>(address), length) == 0) {
    return 0;
  }
  if (::WSAGetLastError() != WSAEWOULDBLOCK) {
    SetErrnoFromWinsock();
    return -1;
  }
  WSAPOLLFD pending = {connecting, POLLWRNORM, 0};
  if (::WSAPoll(&pending, 1, kConnectWaitMs) != 1 || (pending.revents & (POLLERR | POLLHUP))) {
    errno = EIO;
    return -1;
  }
  return 0;
}

ssize_t send(const int descriptor, const void* data, const std::size_t size, const int flags) {
  return Result(
      ::send(ToSocket(descriptor), static_cast<const char*>(data), ClampSize(size), flags));
}

ssize_t recv(const int descriptor, void* data, const std::size_t size, const int flags) {
  return Result(::recv(ToSocket(descriptor), static_cast<char*>(data), ClampSize(size), flags));
}

ssize_t read(const int descriptor, void* data, const std::size_t size) {
  return recv(descriptor, data, size, 0);
}

ssize_t write(const int descriptor, const void* data, const std::size_t size) {
  DWORD written = 0;
  if (descriptor != STDERR_FILENO ||
      !::WriteFile(::GetStdHandle(STD_ERROR_HANDLE), data, static_cast<DWORD>(ClampSize(size)),
                   &written, nullptr)) {
    errno = EIO;
    return -1;
  }
  return static_cast<ssize_t>(written);
}

int close(const int descriptor) {
  return Result(::closesocket(ToSocket(descriptor)));
}

int shutdown(const int descriptor, const int how) {
  return Result(::shutdown(ToSocket(descriptor), how));
}

int poll(pollfd* descriptors, const unsigned long count, const int timeout_ms) {
  constexpr unsigned long kMost = 4;
  WSAPOLLFD waiting[kMost] = {};
  if (count == 0 || count > kMost) {
    errno = EINVAL;
    return -1;
  }
  for (unsigned long index = 0; index < count; ++index) {
    waiting[index] = {ToSocket(descriptors[index].fd), descriptors[index].events, 0};
  }
  const int ready = ::WSAPoll(waiting, count, timeout_ms);
  if (ready == SOCKET_ERROR) {
    SetErrnoFromWinsock();
    return -1;
  }
  for (unsigned long index = 0; index < count; ++index) {
    short events = waiting[index].revents;
    // A closed peer may be reported without readability; recv() then tells the
    // last bytes from the end of the stream.
    if (events & POLLHUP) {
      events = static_cast<short>(events | (descriptors[index].events & POLLIN));
    }
    descriptors[index].revents = events;
  }
  return ready;
}

int fcntl(const int descriptor, const int command, const int argument) {
  if (command == F_GETFL) {
    return 0;
  }
  if (command != F_SETFL) {
    errno = EINVAL;
    return -1;
  }
  u_long non_blocking = (argument & O_NONBLOCK) ? 1 : 0;
  return Result(::ioctlsocket(ToSocket(descriptor), FIONBIO, &non_blocking));
}

void* mmap(void* address,
           const std::size_t length,
           int /*protection*/,
           int /*flags*/,
           int /*descriptor*/,
           long /*offset*/) {
  return ::VirtualAlloc(address, length, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

int munmap(void* address, std::size_t /*length*/) {
  return ::VirtualFree(address, 0, MEM_RELEASE) ? 0 : -1;
}

bool NativeSetSocketTimeouts(const int descriptor, const int seconds) {
  const DWORD milliseconds = static_cast<DWORD>(seconds) * 1000;
  const char* value = reinterpret_cast<const char*>(&milliseconds);
  return ::setsockopt(ToSocket(descriptor), SOL_SOCKET, SO_SNDTIMEO, value,
                      sizeof(milliseconds)) == 0 &&
         ::setsockopt(ToSocket(descriptor), SOL_SOCKET, SO_RCVTIMEO, value,
                      sizeof(milliseconds)) == 0;
}

void NativeSetSocketBuffers(const int descriptor, const int send_bytes, const int receive_bytes) {
  // Only throughput depends on these, so a refusal keeps the default.
  if (send_bytes > 0) {
    ::setsockopt(ToSocket(descriptor), SOL_SOCKET, SO_SNDBUF,
                 reinterpret_cast<const char*>(&send_bytes), sizeof(send_bytes));
  }
  if (receive_bytes > 0) {
    ::setsockopt(ToSocket(descriptor), SOL_SOCKET, SO_RCVBUF,
                 reinterpret_cast<const char*>(&receive_bytes), sizeof(receive_bytes));
  }
}

bool NativeSameUser(const int descriptor) {
  ULONG peer = 0;
  DWORD returned = 0;
  if (::WSAIoctl(ToSocket(descriptor), SIO_AF_UNIX_GETPEERPID, nullptr, 0, &peer, sizeof(peer),
                 &returned, nullptr, nullptr) != 0) {
    return false;
  }
  const HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, peer);
  if (!process) {
    return false;
  }
  BYTE theirs[256];
  BYTE ours[256];
  const PSID their_user = ProcessUser(process, theirs);
  const PSID our_user = ProcessUser(::GetCurrentProcess(), ours);
  ::CloseHandle(process);
  return their_user && our_user && ::EqualSid(their_user, our_user);
}

bool NativeIsUnixSocket(const char* path) {
  const std::wstring wide = Wide(path);
  if (wide.empty() || wide.find_first_of(L"*?") != std::wstring::npos) {
    return false;
  }
  WIN32_FIND_DATAW found = {};
  const HANDLE search = ::FindFirstFileW(wide.c_str(), &found);
  if (search == INVALID_HANDLE_VALUE) {
    return false;
  }
  ::FindClose(search);
  return (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
         found.dwReserved0 == kUnixSocketTag;
}

bool NativeIsPlainDirectory(const char* path) {
  const std::wstring wide = Wide(path);
  const DWORD attributes = wide.empty() ? INVALID_FILE_ATTRIBUTES
                                        : ::GetFileAttributesW(wide.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) &&
         !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
}

bool NativeRemoveFile(const char* path) {
  const std::wstring wide = Wide(path);
  return !wide.empty() && ::DeleteFileW(wide.c_str());
}

bool NativePublishFile(const char* from, const char* to) {
  const std::wstring source = Wide(from);
  const std::wstring target = Wide(to);
  return !source.empty() && !target.empty() && ::MoveFileExW(source.c_str(), target.c_str(), 0);
}

ssize_t NativeReadPlainFile(const wchar_t* path, char* buffer, const std::size_t size) {
  const HANDLE file = ::CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    return -1;
  }
  BY_HANDLE_FILE_INFORMATION information = {};
  std::size_t total = 0;
  bool failed = !::GetFileInformationByHandle(file, &information) ||
                (information.dwFileAttributes &
                 (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0;
  while (!failed && total < size) {
    DWORD count = 0;
    if (!::ReadFile(file, buffer + total, static_cast<DWORD>(ClampSize(size - total)), &count,
                    nullptr)) {
      failed = true;
    } else if (count == 0) {
      break;
    } else {
      total += count;
    }
  }
  ::CloseHandle(file);
  return failed ? -1 : static_cast<ssize_t>(total);
}

NativeScopedSocket::NativeScopedSocket(const int descriptor) : descriptor_(descriptor) {}

NativeScopedSocket::NativeScopedSocket(NativeScopedSocket&& other) noexcept
    : descriptor_(other.descriptor_) {
  other.descriptor_ = -1;
}

NativeScopedSocket& NativeScopedSocket::operator=(NativeScopedSocket&& other) noexcept {
  if (this != &other) {
    if (descriptor_ >= 0) {
      close(descriptor_);
    }
    descriptor_ = other.descriptor_;
    other.descriptor_ = -1;
  }
  return *this;
}

NativeScopedSocket::~NativeScopedSocket() {
  if (descriptor_ >= 0) {
    close(descriptor_);
  }
}

}  // namespace reb
