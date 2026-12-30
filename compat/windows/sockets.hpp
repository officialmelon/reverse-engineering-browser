#pragma once

#include <cstddef>
#include <cstdint>

namespace reb::win::sockets {

inline constexpr std::uintptr_t kInvalid = ~std::uintptr_t{0};

struct PollEntry {
  std::uintptr_t socket = kInvalid;
  bool read = false;
  bool write = false;
  bool readable = false;
  bool writable = false;
  bool error = false;
  bool hangup = false;
};

std::uintptr_t Open();
void Close(std::uintptr_t s);
int Bind(std::uintptr_t s, const void* address, int length);
int Connect(std::uintptr_t s, const void* address, int length);
int Listen(std::uintptr_t s, int backlog);
std::uintptr_t Accept(std::uintptr_t s);
long long Send(std::uintptr_t s, const void* data, std::size_t size);
long long Receive(std::uintptr_t s, void* data, std::size_t size);
int Shutdown(std::uintptr_t s, int how);
int SetOption(std::uintptr_t s, int level, int option, const void* value, int size);
int GetOption(std::uintptr_t s, int level, int option, void* value, int* size);
int SetNonBlocking(std::uintptr_t s, bool on);
int Poll(PollEntry* entries, std::size_t count, int timeout_ms);
unsigned long PeerProcess(std::uintptr_t s);

}  // namespace reb::win::sockets
