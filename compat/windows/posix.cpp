// The POSIX shim over Win32. See include/reb_posix.hpp.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <tlhelp32.h>
#include <winioctl.h>
#include <winternl.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <reb_posix.hpp>

#include "sockets.hpp"

namespace sockets = reb::win::sockets;

extern "C" char** environ = nullptr;

namespace reb::win {
int (*fsync_hook)(int) = nullptr;
int (*fstatvfs_hook)(int, struct statvfs*) = nullptr;
}  // namespace reb::win

namespace {

// ---------------------------------------------------------------------------
// Errors and strings

int Errno(const DWORD code) {
  switch (code) {
    case ERROR_SUCCESS:
      return 0;
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_NAME:
    case ERROR_BAD_PATHNAME:
      return ENOENT;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_PRIVILEGE_NOT_HELD:
      return EACCES;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS:
      return EEXIST;
    case ERROR_DIR_NOT_EMPTY:
      return ENOTEMPTY;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
      return ENOSPC;
    case ERROR_DISK_QUOTA_EXCEEDED:
      return EDQUOT;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
    case ERROR_COMMITMENT_LIMIT:
      return ENOMEM;
    case ERROR_USER_MAPPED_FILE:
      return EBUSY;
    case ERROR_BROKEN_PIPE:
    case ERROR_NO_DATA:
      return EPIPE;
    case ERROR_INVALID_HANDLE:
      return EBADF;
    case ERROR_INVALID_PARAMETER:
      return EINVAL;
    case ERROR_DIRECTORY:
      return ENOTDIR;
    case ERROR_FILENAME_EXCED_RANGE:
      return ENAMETOOLONG;
    case ERROR_NOT_SAME_DEVICE:
      return EXDEV;
    case ERROR_WRITE_PROTECT:
      return EROFS;
    default:
      return EIO;
  }
}

int FailWith(const int error) {
  errno = error;
  return -1;
}
int Fail() {
  return FailWith(Errno(GetLastError()));
}

std::wstring Wide(const char* text) {
  if (text == nullptr || *text == '\0') {
    return {};
  }
  const int size = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
  std::wstring wide(static_cast<std::size_t>(size > 0 ? size - 1 : 0), L'\0');
  if (size > 1) {
    MultiByteToWideChar(CP_UTF8, 0, text, -1, wide.data(), size);
  }
  return wide;
}

std::string Narrow(const std::wstring& wide) {
  if (wide.empty()) {
    return {};
  }
  const int length = static_cast<int>(wide.size());
  const int size =
      WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, nullptr, 0, nullptr, nullptr);
  std::string text(static_cast<std::size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, text.data(), size, nullptr, nullptr);
  return text;
}

// ---------------------------------------------------------------------------
// The descriptor table

enum class Kind { kFile, kDirectory, kPipe, kCharacter, kSocket };

struct Entry {
  Kind kind = Kind::kFile;
  HANDLE handle = INVALID_HANDLE_VALUE;
  std::uintptr_t socket = sockets::kInvalid;
  int flags = 0;  // O_ACCMODE, O_APPEND, O_NONBLOCK
  bool inherit = false;
  bool owned = true;
  Entry() = default;
  Entry(const Entry&) = delete;
  Entry& operator=(const Entry&) = delete;
  ~Entry() {
    if (!owned) {
      return;
    }
    if (kind == Kind::kSocket) {
      sockets::Close(socket);
    } else if (handle != INVALID_HANDLE_VALUE) {
      CloseHandle(handle);
    }
  }
};
using EntryPtr = std::shared_ptr<Entry>;

struct Table {
  std::mutex mutex;
  std::vector<EntryPtr> entries;
  rlim_t soft_limit = 8192;
  rlim_t hard_limit = 65536;
};

Kind KindOfHandle(const HANDLE handle) {
  switch (GetFileType(handle)) {
    case FILE_TYPE_PIPE:
      return Kind::kPipe;
    case FILE_TYPE_CHAR:
      return Kind::kCharacter;
    default:
      return Kind::kFile;
  }
}

Table* MakeTable() {
  auto* table = new Table();
  table->entries.resize(3);
  const DWORD standard[3] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
  for (int i = 0; i < 3; ++i) {
    const HANDLE handle = GetStdHandle(standard[i]);
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
      continue;
    }
    auto entry = std::make_shared<Entry>();
    entry->kind = KindOfHandle(handle);
    entry->handle = handle;
    entry->owned = false;
    entry->flags = i == 0 ? O_RDONLY : O_WRONLY;
    table->entries[static_cast<std::size_t>(i)] = entry;
  }
  // Descriptors a parent passed on, under the numbers it knew them by.
  wchar_t inherited[2048];
  const DWORD length = GetEnvironmentVariableW(L"REB_INHERITED_FDS", inherited, 2048);
  if (length > 0 && length < 2048) {
    const wchar_t* at = inherited;
    while (*at != L'\0') {
      wchar_t* end = nullptr;
      const unsigned long number = wcstoul(at, &end, 10);
      if (*end != L',') {
        break;
      }
      const unsigned long long value = wcstoull(end + 1, &end, 10);
      auto entry = std::make_shared<Entry>();
      entry->handle = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(value));
      entry->kind = KindOfHandle(entry->handle);
      entry->flags = O_RDWR;
      if (number < 4096) {
        if (table->entries.size() <= number) {
          table->entries.resize(number + 1);
        }
        table->entries[number] = entry;
      }
      at = *end == L';' ? end + 1 : end;
    }
    SetEnvironmentVariableW(L"REB_INHERITED_FDS", nullptr);
  }
  return table;
}

// Never destroyed: threads may still use descriptors while the process ends.
Table& Descriptors() {
  static Table* const table = MakeTable();
  return *table;
}

int Add(EntryPtr entry) {
  Table& table = Descriptors();
  const std::lock_guard<std::mutex> lock(table.mutex);
  std::size_t at = 0;
  while (at < table.entries.size() && table.entries[at]) {
    ++at;
  }
  if (at >= table.soft_limit) {
    return FailWith(EMFILE);
  }
  if (at == table.entries.size()) {
    table.entries.push_back(std::move(entry));
  } else {
    table.entries[at] = std::move(entry);
  }
  return static_cast<int>(at);
}

EntryPtr Find(const int descriptor) {
  Table& table = Descriptors();
  const std::lock_guard<std::mutex> lock(table.mutex);
  if (descriptor < 0 || static_cast<std::size_t>(descriptor) >= table.entries.size() ||
      !table.entries[static_cast<std::size_t>(descriptor)]) {
    errno = EBADF;
    return nullptr;
  }
  return table.entries[static_cast<std::size_t>(descriptor)];
}

int AddHandle(const HANDLE handle, const Kind kind, const int flags) {
  auto entry = std::make_shared<Entry>();
  entry->kind = kind;
  entry->handle = handle;
  entry->flags = flags;
  return Add(std::move(entry));
}

int AddSocket(const std::uintptr_t socket) {
  auto entry = std::make_shared<Entry>();
  entry->kind = Kind::kSocket;
  entry->socket = socket;
  entry->flags = O_RDWR;
  return Add(std::move(entry));
}

EntryPtr FindSocket(const int descriptor) {
  EntryPtr entry = Find(descriptor);
  if (entry && entry->kind != Kind::kSocket) {
    errno = ENOTSOCK;
    return nullptr;
  }
  return entry;
}

// ---------------------------------------------------------------------------
// The current user and private DACLs

std::vector<std::uint8_t> TokenUserOf(const HANDLE process) {
  HANDLE token = nullptr;
  if (!OpenProcessToken(process, TOKEN_QUERY, &token)) {
    return {};
  }
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  std::vector<std::uint8_t> bytes(size);
  if (size == 0 || !GetTokenInformation(token, TokenUser, bytes.data(), size, &size)) {
    bytes.clear();
  }
  CloseHandle(token);
  return bytes;
}

PSID CurrentUserSid() {
  static const std::vector<std::uint8_t> user = TokenUserOf(GetCurrentProcess());
  return user.empty() ? nullptr : reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid;
}

// A protected DACL: the current user with what the owner bits of `mode` say, and
// SYSTEM with everything.
class PrivateSecurity {
 public:
  PrivateSecurity(const int mode, const bool directory) {
    LPWSTR sid = nullptr;
    if (CurrentUserSid() == nullptr || !ConvertSidToStringSidW(CurrentUserSid(), &sid)) {
      return;
    }
    DWORD mask = READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES | SYNCHRONIZE | DELETE;
    if (mode & 0400) {
      mask |= FILE_GENERIC_READ;
    }
    if (mode & 0200) {
      mask |= FILE_GENERIC_WRITE | FILE_DELETE_CHILD;
    }
    if (mode & 0100) {
      mask |= FILE_GENERIC_EXECUTE;
    }
    wchar_t text[512];
    const wchar_t* inherit = directory ? L"OICI" : L"";
    swprintf_s(text, L"D:P(A;%ls;0x%lx;;;%ls)(A;%ls;FA;;;SY)", inherit, mask, sid, inherit);
    LocalFree(sid);
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(text, SDDL_REVISION_1, &descriptor_,
                                                             nullptr)) {
      attributes_.nLength = sizeof(attributes_);
      attributes_.lpSecurityDescriptor = descriptor_;
    }
  }
  PrivateSecurity(const PrivateSecurity&) = delete;
  PrivateSecurity& operator=(const PrivateSecurity&) = delete;
  ~PrivateSecurity() {
    if (descriptor_ != nullptr) {
      LocalFree(descriptor_);
    }
  }
  [[nodiscard]] SECURITY_ATTRIBUTES* get() {
    return descriptor_ != nullptr ? &attributes_ : nullptr;
  }
  [[nodiscard]] PACL dacl() const {
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL acl = nullptr;
    if (descriptor_ == nullptr ||
        !GetSecurityDescriptorDacl(descriptor_, &present, &acl, &defaulted) || !present) {
      return nullptr;
    }
    return acl;
  }

 private:
  SECURITY_ATTRIBUTES attributes_{};
  PSECURITY_DESCRIPTOR descriptor_ = nullptr;
};

bool IsPrivateMode(const int mode) {
  return (mode & 0077) == 0;
}

// ---------------------------------------------------------------------------
// Files

constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

// Opens whatever is at `path` itself, a reparse point included.
HANDLE OpenEntry(const std::wstring& path, const DWORD access) {
  return CreateFileW(path.c_str(), access, kShareAll, nullptr, OPEN_EXISTING,
                     FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
}

std::wstring PathOfHandle(const HANDLE handle) {
  std::wstring path(512, L'\0');
  DWORD length = GetFinalPathNameByHandleW(handle, path.data(), static_cast<DWORD>(path.size()), 0);
  if (length > path.size()) {
    path.resize(length);
    length = GetFinalPathNameByHandleW(handle, path.data(), static_cast<DWORD>(path.size()), 0);
  }
  if (length == 0 || length > path.size()) {
    return {};
  }
  path.resize(length);
  return path;
}

// `name` relative to the directory descriptor, wherever that directory is now.
bool Resolve(const int directory, const char* name, std::wstring& path) {
  const std::wstring wide = Wide(name);
  const bool absolute = !wide.empty() && (wide[0] == L'\\' || wide[0] == L'/' ||
                                          (wide.size() > 1 && wide[1] == L':'));
  if (directory == AT_FDCWD || absolute) {
    path = wide;
    return true;
  }
  const EntryPtr entry = Find(directory);
  if (!entry) {
    return false;
  }
  if (entry->kind != Kind::kDirectory) {
    errno = ENOTDIR;
    return false;
  }
  path = PathOfHandle(entry->handle);
  if (path.empty()) {
    errno = ENOENT;
    return false;
  }
  path += L'\\';
  path += wide;
  return true;
}

int OpenPath(const std::wstring& path, const int flags, const int mode) {
  if (path.empty()) {
    return FailWith(ENOENT);
  }
  const int access_mode = flags & O_ACCMODE;
  DWORD access = access_mode == O_RDONLY   ? GENERIC_READ
                 : access_mode == O_WRONLY ? GENERIC_WRITE | FILE_READ_ATTRIBUTES
                                           : GENERIC_READ | GENERIC_WRITE;
  const DWORD disposition = (flags & O_CREAT) == 0 ? OPEN_EXISTING
                            : (flags & O_EXCL)     ? CREATE_NEW
                                                   : OPEN_ALWAYS;
  DWORD attributes = FILE_FLAG_BACKUP_SEMANTICS;
  if (flags & (O_NOFOLLOW | O_EXCL)) {
    attributes |= FILE_FLAG_OPEN_REPARSE_POINT;
  }
  PrivateSecurity security(mode, false);
  SECURITY_ATTRIBUTES* const private_attributes =
      (flags & O_CREAT) && IsPrivateMode(mode) ? security.get() : nullptr;
  HANDLE handle = CreateFileW(path.c_str(), access, kShareAll, private_attributes, disposition,
                              attributes, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    const DWORD error = GetLastError();
    if (error == ERROR_ACCESS_DENIED) {
      const DWORD found = GetFileAttributesW(path.c_str());
      if (found != INVALID_FILE_ATTRIBUTES && (found & FILE_ATTRIBUTE_DIRECTORY) &&
          access_mode != O_RDONLY) {
        return FailWith(EISDIR);
      }
    }
    return FailWith(Errno(error));
  }
  BY_HANDLE_FILE_INFORMATION information{};
  if (!GetFileInformationByHandle(handle, &information)) {
    // Not a disk file: NUL, a console or a pipe.
    return AddHandle(handle, KindOfHandle(handle), flags);
  }
  if ((flags & O_NOFOLLOW) && (information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
    CloseHandle(handle);
    return FailWith(ELOOP);
  }
  const bool directory = (information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  if ((flags & O_DIRECTORY) && !directory) {
    CloseHandle(handle);
    return FailWith(ENOTDIR);
  }
  if (directory) {
    // Write access lets FlushFileBuffers reach the directory where NTFS allows.
    const HANDLE writable = ReOpenFile(handle, GENERIC_READ | GENERIC_WRITE, kShareAll,
                                       FILE_FLAG_BACKUP_SEMANTICS);
    if (writable != INVALID_HANDLE_VALUE) {
      CloseHandle(handle);
      handle = writable;
    }
    const int descriptor = AddHandle(handle, Kind::kDirectory, flags);
    if (descriptor < 0) {
      CloseHandle(handle);
    }
    return descriptor;
  }
  if (flags & O_TRUNC) {
    FILE_END_OF_FILE_INFO end{};
    if (!SetFileInformationByHandle(handle, FileEndOfFileInfo, &end, sizeof(end))) {
      const int error = Errno(GetLastError());
      CloseHandle(handle);
      return FailWith(error);
    }
  }
  // AddHandle's entry owns the handle, also when the table is full.
  return AddHandle(handle, Kind::kFile, flags);
}

bool IsSocketFile(const HANDLE handle) {
  FILE_ATTRIBUTE_TAG_INFO tag{};
  return GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof(tag)) &&
         (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
         tag.ReparseTag == IO_REPARSE_TAG_AF_UNIX;
}

long long UnixSeconds(const FILETIME& time) {
  const unsigned long long ticks =
      (static_cast<unsigned long long>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
  return static_cast<long long>(ticks / 10'000'000ULL) - 11'644'473'600LL;
}

int StatHandle(const HANDLE handle, struct stat* out) {
  *out = {};
  out->st_nlink = 1;
  BY_HANDLE_FILE_INFORMATION information{};
  if (!GetFileInformationByHandle(handle, &information)) {
    const Kind kind = KindOfHandle(handle);
    if (kind == Kind::kPipe) {
      out->st_mode = S_IFIFO | 0600;
      return 0;
    }
    if (kind == Kind::kCharacter) {
      out->st_mode = S_IFCHR | 0600;
      return 0;
    }
    return Fail();
  }
  out->st_dev = information.dwVolumeSerialNumber;
  out->st_ino = (static_cast<unsigned long long>(information.nFileIndexHigh) << 32) |
                information.nFileIndexLow;
  out->st_nlink = information.nNumberOfLinks;
  out->st_size = static_cast<off_t>(
      (static_cast<unsigned long long>(information.nFileSizeHigh) << 32) |
      information.nFileSizeLow);
  out->st_mtime = UnixSeconds(information.ftLastWriteTime);
  FILE_STANDARD_INFO standard{};
  if (GetFileInformationByHandleEx(handle, FileStandardInfo, &standard, sizeof(standard))) {
    out->st_blocks = standard.AllocationSize.QuadPart / 512;
  }
  const bool read_only = (information.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
  if (information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
    out->st_mode = (IsSocketFile(handle) ? S_IFSOCK : S_IFLNK) | 0600;
  } else if (information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
    out->st_mode = S_IFDIR | 0700;
  } else {
    out->st_mode = S_IFREG | (read_only ? 0400 : 0600);
  }
  return 0;
}

int StatPath(const std::wstring& path, struct stat* out, const bool follow) {
  if (path.empty()) {
    return FailWith(ENOENT);
  }
  HANDLE handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, kShareAll, nullptr,
                              OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS |
                                  (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT),
                              nullptr);
  // A socket file cannot be followed: it is its own target.
  if (handle == INVALID_HANDLE_VALUE && follow && GetLastError() == ERROR_CANT_ACCESS_FILE) {
    handle = OpenEntry(path, FILE_READ_ATTRIBUTES);
  }
  if (handle == INVALID_HANDLE_VALUE) {
    return Fail();
  }
  const int result = StatHandle(handle, out);
  CloseHandle(handle);
  return result;
}

// Removes a name as unlink(2) does: at once, whoever still has the file open or
// mapped.
int RemoveName(const std::wstring& path, const bool directory) {
  const HANDLE handle = OpenEntry(path, DELETE | FILE_READ_ATTRIBUTES);
  if (handle == INVALID_HANDLE_VALUE) {
    return Fail();
  }
  BY_HANDLE_FILE_INFORMATION information{};
  if (GetFileInformationByHandle(handle, &information)) {
    const bool is_directory =
        (information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
        (information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
    if (is_directory != directory) {
      CloseHandle(handle);
      return FailWith(directory ? ENOTDIR : EISDIR);
    }
  }
  FILE_DISPOSITION_INFO_EX posix{FILE_DISPOSITION_FLAG_DELETE |
                                 FILE_DISPOSITION_FLAG_POSIX_SEMANTICS |
                                 FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE};
  bool removed =
      SetFileInformationByHandle(handle, FileDispositionInfoEx, &posix, sizeof(posix)) != 0;
  DWORD error = removed ? ERROR_SUCCESS : GetLastError();
  if (!removed && (error == ERROR_INVALID_PARAMETER || error == ERROR_NOT_SUPPORTED)) {
    FILE_DISPOSITION_INFO plain{TRUE};
    removed = SetFileInformationByHandle(handle, FileDispositionInfo, &plain, sizeof(plain)) != 0;
    error = removed ? ERROR_SUCCESS : GetLastError();
  }
  CloseHandle(handle);
  return removed ? 0 : FailWith(Errno(error));
}

int Rename(const std::wstring& from, const std::wstring& to, const bool replace) {
  if (from.empty() || to.empty()) {
    return FailWith(ENOENT);
  }
  std::wstring target(32768, L'\0');
  const DWORD length =
      GetFullPathNameW(to.c_str(), static_cast<DWORD>(target.size()), target.data(), nullptr);
  if (length == 0 || length >= target.size()) {
    return Fail();
  }
  target.resize(length);
  const std::size_t bytes = sizeof(FILE_RENAME_INFO) + target.size() * sizeof(wchar_t);
  std::vector<std::uint8_t> buffer(bytes, 0);
  auto* information = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
  information->Flags = replace ? (FILE_RENAME_FLAG_REPLACE_IF_EXISTS |
                                  FILE_RENAME_FLAG_POSIX_SEMANTICS)
                               : 0;
  information->FileNameLength = static_cast<DWORD>(target.size() * sizeof(wchar_t));
  std::memcpy(information->FileName, target.data(), target.size() * sizeof(wchar_t));
  // A reader that opened the target without FILE_SHARE_DELETE (the CRT's
  // streams do) blocks a replace for as long as it reads, so it is waited out.
  DWORD error = ERROR_SUCCESS;
  for (int attempt = 0; attempt < 200; ++attempt) {
    const HANDLE handle = OpenEntry(from, DELETE | SYNCHRONIZE);
    if (handle == INVALID_HANDLE_VALUE) {
      error = GetLastError();
    } else {
      const bool renamed = SetFileInformationByHandle(handle, FileRenameInfoEx, information,
                                                      static_cast<DWORD>(bytes)) != 0;
      error = renamed ? ERROR_SUCCESS : GetLastError();
      CloseHandle(handle);
    }
    if (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION) {
      break;
    }
    Sleep(5);
  }
  return error == ERROR_SUCCESS ? 0 : FailWith(Errno(error));
}

void ApplyMode(const std::wstring& path, const int mode) {
  struct stat information {};
  if (StatPath(path, &information, false) != 0 || S_ISSOCK(information.st_mode)) {
    return;
  }
  PrivateSecurity security(mode, S_ISDIR(information.st_mode));
  if (security.dacl() == nullptr) {
    return;
  }
  SetNamedSecurityInfoW(const_cast<wchar_t*>(path.c_str()), SE_FILE_OBJECT,
                        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr,
                        nullptr, security.dacl(), nullptr);
}

std::atomic<mode_t> creation_mask{022};

// ---------------------------------------------------------------------------
// Mappings

struct Views {
  std::mutex mutex;
  std::map<void*, std::size_t> lengths;
};
Views& MappedViews() {
  static Views* const views = new Views();
  return *views;
}

// ---------------------------------------------------------------------------
// Signals

struct Signals {
  std::mutex mutex;
  struct sigaction actions[32]{};
  bool set[32]{};
  HANDLE events[32]{};
  HANDLE changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  bool waiting = false;
};
Signals& SignalState() {
  static Signals* const state = new Signals();
  return *state;
}

std::wstring SignalEventName(const DWORD process, const int number) {
  return L"Local\\reb-signal-v1-" + std::to_wstring(process) + L"-" + std::to_wstring(number);
}

void Deliver(const int number) {
  void (*handler)(int) = SIG_DFL;
  {
    Signals& state = SignalState();
    const std::lock_guard<std::mutex> lock(state.mutex);
    handler = state.actions[number].sa_handler;
  }
  if (handler == SIG_IGN) {
    return;
  }
  if (handler == SIG_DFL) {
    ExitProcess(0x52454200U | static_cast<unsigned>(number));
  }
  handler(number);
}

void WaitForSignals() {
  for (;;) {
    HANDLE handles[33];
    int numbers[33];
    DWORD count = 0;
    {
      Signals& state = SignalState();
      const std::lock_guard<std::mutex> lock(state.mutex);
      handles[count] = state.changed;
      numbers[count++] = 0;
      for (int number = 1; number < 32; ++number) {
        if (state.events[number] != nullptr) {
          handles[count] = state.events[number];
          numbers[count++] = number;
        }
      }
    }
    const DWORD woke = WaitForMultipleObjects(count, handles, FALSE, INFINITE);
    if (woke == WAIT_FAILED) {
      return;
    }
    const DWORD index = woke - WAIT_OBJECT_0;
    if (index > 0 && index < count) {
      Deliver(numbers[index]);
    }
  }
}

// CRT signals, so that raise() and the console reach the same handler.
void __cdecl FromCrt(const int number) {
  std::signal(number, &FromCrt);
  Deliver(number);
}

BOOL WINAPI FromConsole(const DWORD event) {
  const int number = event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT ? SIGINT : SIGTERM;
  void (*handler)(int) = SIG_DFL;
  {
    Signals& state = SignalState();
    const std::lock_guard<std::mutex> lock(state.mutex);
    if (state.set[number]) {
      handler = state.actions[number].sa_handler;
    }
  }
  if (handler == SIG_DFL) {
    return FALSE;
  }
  if (handler != SIG_IGN) {
    handler(number);
    if (number == SIGTERM) {
      // The process is ended when this handler returns: give it time to close.
      Sleep(5000);
    }
  }
  return TRUE;
}

// Makes the named event of `number`, so that kill() finds a process that
// handles or ignores it. Holds state.mutex.
void Listen(Signals& state, const int number) {
  if (state.events[number] == nullptr) {
    state.events[number] = CreateEventW(nullptr, FALSE, FALSE,
                                        SignalEventName(GetCurrentProcessId(), number).c_str());
    SetEvent(state.changed);
  }
  if (!state.waiting) {
    state.waiting = true;
    std::thread(WaitForSignals).detach();
    SetConsoleCtrlHandler(FromConsole, TRUE);
  }
}

bool InterruptIgnoredByParent() {
  wchar_t value[8];
  const DWORD length = GetEnvironmentVariableW(L"REB_SIGINT_IGNORED", value, 8);
  return length == 1 && value[0] == L'1';
}

// ---------------------------------------------------------------------------
// Processes

struct Children {
  std::mutex mutex;
  std::map<pid_t, HANDLE> handles;
};
Children& ChildProcesses() {
  static Children* const children = new Children();
  return *children;
}

constexpr DWORD kKilledBase = 0x52454200U;

std::wstring Quote(const std::wstring& argument) {
  if (!argument.empty() && argument.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
    return argument;
  }
  std::wstring quoted = L"\"";
  for (std::size_t i = 0;; ++i) {
    std::size_t slashes = 0;
    while (i < argument.size() && argument[i] == L'\\') {
      ++i;
      ++slashes;
    }
    if (i == argument.size()) {
      quoted.append(slashes * 2, L'\\');
      break;
    }
    if (argument[i] == L'"') {
      quoted.append(slashes * 2 + 1, L'\\');
    } else {
      quoted.append(slashes, L'\\');
    }
    quoted.push_back(argument[i]);
  }
  quoted.push_back(L'"');
  return quoted;
}

HANDLE ResourceJob() {
  static const HANDLE job = [] {
    const HANDLE made = CreateJobObjectW(nullptr, nullptr);
    if (made != nullptr && !AssignProcessToJobObject(made, GetCurrentProcess())) {
      CloseHandle(made);
      return HANDLE{nullptr};
    }
    return made;
  }();
  return job;
}

struct Limits {
  std::mutex mutex;
  rlimit values[16];
  Limits() {
    for (rlimit& value : values) {
      value = {RLIM_INFINITY, RLIM_INFINITY};
    }
  }
};
Limits& ResourceLimits() {
  static Limits limits;
  return limits;
}

}  // namespace

// ===========================================================================
// Files

int open(const char* path, const int flags, const int mode) {
  return OpenPath(Wide(path), flags, mode & ~static_cast<int>(creation_mask.load()));
}
int open(const wchar_t* path, const int flags, const int mode) {
  return OpenPath(path, flags, mode & ~static_cast<int>(creation_mask.load()));
}
int openat(const int directory, const char* name, const int flags, const int mode) {
  std::wstring path;
  if (!Resolve(directory, name, path)) {
    return -1;
  }
  return OpenPath(path, flags, mode & ~static_cast<int>(creation_mask.load()));
}

int close(const int descriptor) {
  Table& table = Descriptors();
  EntryPtr entry;
  {
    const std::lock_guard<std::mutex> lock(table.mutex);
    if (descriptor < 0 || static_cast<std::size_t>(descriptor) >= table.entries.size() ||
        !table.entries[static_cast<std::size_t>(descriptor)]) {
      return FailWith(EBADF);
    }
    entry = std::move(table.entries[static_cast<std::size_t>(descriptor)]);
  }
  return 0;
}

ssize_t read(const int descriptor, void* buffer, const std::size_t count) {
  const EntryPtr entry = Find(descriptor);
  if (!entry) {
    return -1;
  }
  if (entry->kind == Kind::kSocket) {
    return static_cast<ssize_t>(sockets::Receive(entry->socket, buffer, count));
  }
  if (entry->kind == Kind::kDirectory) {
    return FailWith(EISDIR);
  }
  DWORD got = 0;
  const DWORD want = static_cast<DWORD>(std::min<std::size_t>(count, 0x40000000U));
  if (!ReadFile(entry->handle, buffer, want, &got, nullptr)) {
    const DWORD error = GetLastError();
    if (error == ERROR_BROKEN_PIPE || error == ERROR_HANDLE_EOF) {
      return 0;
    }
    if (error == ERROR_NO_DATA) {
      return FailWith(EAGAIN);
    }
    return FailWith(Errno(error));
  }
  return static_cast<ssize_t>(got);
}

ssize_t write(const int descriptor, const void* buffer, const std::size_t count) {
  const EntryPtr entry = Find(descriptor);
  if (!entry) {
    return -1;
  }
  if (entry->kind == Kind::kSocket) {
    return static_cast<ssize_t>(sockets::Send(entry->socket, buffer, count));
  }
  if ((entry->flags & O_ACCMODE) == O_RDONLY) {
    return FailWith(EBADF);
  }
  DWORD put = 0;
  const DWORD want = static_cast<DWORD>(std::min<std::size_t>(count, 0x40000000U));
  OVERLAPPED end{};
  end.Offset = 0xFFFFFFFFU;
  end.OffsetHigh = 0xFFFFFFFFU;
  const bool append = entry->kind == Kind::kFile && (entry->flags & O_APPEND);
  if (!WriteFile(entry->handle, buffer, want, &put, append ? &end : nullptr)) {
    return Fail();
  }
  if (put == 0 && want != 0 && entry->kind == Kind::kPipe) {
    return FailWith(EAGAIN);
  }
  return static_cast<ssize_t>(put);
}

namespace {
ssize_t Positioned(const int descriptor, void* buffer, const std::size_t count, const off_t offset,
                   const bool writing) {
  const EntryPtr entry = Find(descriptor);
  if (!entry) {
    return -1;
  }
  if (entry->kind != Kind::kFile) {
    return FailWith(ESPIPE);
  }
  // A synchronous handle moves its position with a positioned call; pread and
  // pwrite do not, so it is put back.
  LARGE_INTEGER zero{};
  LARGE_INTEGER before{};
  SetFilePointerEx(entry->handle, zero, &before, FILE_CURRENT);
  OVERLAPPED at{};
  at.Offset = static_cast<DWORD>(static_cast<unsigned long long>(offset));
  at.OffsetHigh = static_cast<DWORD>(static_cast<unsigned long long>(offset) >> 32);
  const DWORD want = static_cast<DWORD>(std::min<std::size_t>(count, 0x40000000U));
  DWORD moved = 0;
  const bool done = writing ? WriteFile(entry->handle, buffer, want, &moved, &at) != 0
                            : ReadFile(entry->handle, buffer, want, &moved, &at) != 0;
  const DWORD error = done ? ERROR_SUCCESS : GetLastError();
  SetFilePointerEx(entry->handle, before, nullptr, FILE_BEGIN);
  if (!done && error != ERROR_HANDLE_EOF) {
    return FailWith(Errno(error));
  }
  return static_cast<ssize_t>(moved);
}
}  // namespace

ssize_t pread(const int descriptor, void* buffer, const std::size_t count, const off_t offset) {
  return Positioned(descriptor, buffer, count, offset, false);
}
ssize_t pwrite(const int descriptor, const void* buffer, const std::size_t count,
               const off_t offset) {
  return Positioned(descriptor, const_cast<void*>(buffer), count, offset, true);
}

off_t lseek(const int descriptor, const off_t offset, const int whence) {
  const EntryPtr entry = Find(descriptor);
  if (!entry) {
    return -1;
  }
  if (entry->kind != Kind::kFile) {
    return FailWith(ESPIPE);
  }
  LARGE_INTEGER distance{};
  distance.QuadPart = offset;
  LARGE_INTEGER position{};
  if (!SetFilePointerEx(entry->handle, distance, &position, static_cast<DWORD>(whence))) {
    return Fail();
  }
  return position.QuadPart;
}

int ftruncate(const int descriptor, const off_t size) {
  const EntryPtr entry = Find(descriptor);
  if (!entry) {
    return -1;
  }
  if (entry->kind != Kind::kFile || (entry->flags & O_ACCMODE) == O_RDONLY || size < 0) {
    return FailWith(EINVAL);
  }
  FILE_END_OF_FILE_INFO end{};
  end.EndOfFile.QuadPart = size;
  return SetFileInformationByHandle(entry->handle, FileEndOfFileInfo, &end, sizeof(end)) ? 0
                                                                                         : Fail();
}

int truncate(const char* path, const off_t size) {
  const int descriptor = open(path, O_WRONLY);
  if (descriptor < 0) {
    return -1;
  }
  const int result = ftruncate(descriptor, size);
  const int error = errno;
  close(descriptor);
  errno = error;
  return result;
}

int fsync(const int descriptor) {
  if (reb::win::fsync_hook != nullptr) {
    return reb::win::fsync_hook(descriptor);
  }
  const EntryPtr entry = Find(descriptor);
  if (!entry) {
    return -1;
  }
  if (entry->kind == Kind::kSocket) {
    return FailWith(EINVAL);
  }
  if (FlushFileBuffers(entry->handle)) {
    return 0;
  }
  DWORD error = GetLastError();
  if (entry->kind == Kind::kDirectory &&
      (error == ERROR_ACCESS_DENIED || error == ERROR_INVALID_FUNCTION ||
       error == ERROR_INVALID_PARAMETER)) {
    return 0;
  }
  // A read-only descriptor syncs on POSIX; Windows wants write access.
  if (entry->kind == Kind::kFile && error == ERROR_ACCESS_DENIED) {
    const HANDLE writable = ReOpenFile(entry->handle, GENERIC_WRITE, kShareAll, 0);
    if (writable != INVALID_HANDLE_VALUE) {
      const bool flushed = FlushFileBuffers(writable) != 0;
      error = flushed ? ERROR_SUCCESS : GetLastError();
      CloseHandle(writable);
      if (flushed) {
        return 0;
      }
    }
  }
  return FailWith(Errno(error));
}

int dup(const int descriptor) {
  const EntryPtr entry = Find(descriptor);
  if (!entry) {
    return -1;
  }
  if (entry->kind == Kind::kSocket) {
    return FailWith(EINVAL);
  }
  HANDLE copy = nullptr;
  if (!DuplicateHandle(GetCurrentProcess(), entry->handle, GetCurrentProcess(), &copy, 0, FALSE,
                       DUPLICATE_SAME_ACCESS)) {
    return Fail();
  }
  return AddHandle(copy, entry->kind, entry->flags);
}

int fcntl(const int descriptor, const int command, const int argument) {
  const EntryPtr entry = Find(descriptor);
  if (!entry) {
    return -1;
  }
  switch (command) {
    case F_GETFD:
      return entry->inherit ? 0 : FD_CLOEXEC;
    case F_SETFD:
      entry->inherit = (argument & FD_CLOEXEC) == 0;
      return 0;
    case F_GETFL:
      return entry->flags;
    case F_SETFL: {
      const bool nonblocking = (argument & O_NONBLOCK) != 0;
      if (entry->kind == Kind::kSocket) {
        if (sockets::SetNonBlocking(entry->socket, nonblocking) != 0) {
          return -1;
        }
      } else if (entry->kind == Kind::kPipe) {
        DWORD mode = nonblocking ? PIPE_NOWAIT : PIPE_WAIT;
        if (!SetNamedPipeHandleState(entry->handle, &mode, nullptr, nullptr)) {
          return Fail();
        }
      }
      entry->flags = (entry->flags & ~O_NONBLOCK) | (argument & O_NONBLOCK);
      return 0;
    }
    default:
      return FailWith(EINVAL);
  }
}

int stat(const char* path, struct stat* out) {
  return StatPath(Wide(path), out, true);
}
int stat(const wchar_t* path, struct stat* out) {
  return StatPath(path, out, true);
}
int lstat(const char* path, struct stat* out) {
  return StatPath(Wide(path), out, false);
}
int fstat(const int descriptor, struct stat* out) {
  const EntryPtr entry = Find(descriptor);
  if (!entry) {
    return -1;
  }
  if (entry->kind == Kind::kSocket) {
    *out = {};
    out->st_mode = S_IFSOCK | 0600;
    out->st_nlink = 1;
    return 0;
  }
  return StatHandle(entry->handle, out);
}
int fstatat(const int directory, const char* name, struct stat* out, const int flags) {
  std::wstring path;
  if (!Resolve(directory, name, path)) {
    return -1;
  }
  return StatPath(path, out, (flags & AT_SYMLINK_NOFOLLOW) == 0);
}

int chmod(const char* path, const int mode) {
  const std::wstring wide = Wide(path);
  if (GetFileAttributesW(wide.c_str()) == INVALID_FILE_ATTRIBUTES) {
    return Fail();
  }
  if (IsPrivateMode(mode)) {
    ApplyMode(wide, mode);
  }
  return 0;
}

mode_t umask(const mode_t mask) {
  return creation_mask.exchange(mask);
}

int mkdir(const char* path, const int mode) {
  const std::wstring wide = Wide(path);
  const int effective = mode & ~static_cast<int>(creation_mask.load());
  PrivateSecurity security(effective, true);
  if (CreateDirectoryW(wide.c_str(), IsPrivateMode(effective) ? security.get() : nullptr)) {
    return 0;
  }
  return Fail();
}

int mkdirat(const int directory, const char* name, const int mode) {
  std::wstring path;
  if (!Resolve(directory, name, path)) {
    return -1;
  }
  return mkdir(Narrow(path).c_str(), mode);
}

int unlink(const char* path) {
  return RemoveName(Wide(path), false);
}
int rmdir(const char* path) {
  return RemoveName(Wide(path), true);
}
int unlinkat(const int directory, const char* name, const int flags) {
  std::wstring path;
  if (!Resolve(directory, name, path)) {
    return -1;
  }
  return RemoveName(path, (flags & AT_REMOVEDIR) != 0);
}

int link(const char* from, const char* to) {
  return CreateHardLinkW(Wide(to).c_str(), Wide(from).c_str(), nullptr) ? 0 : Fail();
}
int linkat(const int from_directory, const char* from, const int to_directory, const char* to,
           int) {
  std::wstring source;
  std::wstring target;
  if (!Resolve(from_directory, from, source) || !Resolve(to_directory, to, target)) {
    return -1;
  }
  return CreateHardLinkW(target.c_str(), source.c_str(), nullptr) ? 0 : Fail();
}

int access(const char* path, int) {
  return GetFileAttributesW(Wide(path).c_str()) != INVALID_FILE_ATTRIBUTES ? 0 : Fail();
}

char* realpath(const char* path, char* resolved) {
  std::wstring wide = Wide(path);
  if (GetFileAttributesW(wide.c_str()) == INVALID_FILE_ATTRIBUTES) {
    wide += L".exe";
    if (GetFileAttributesW(wide.c_str()) == INVALID_FILE_ATTRIBUTES) {
      errno = ENOENT;
      return nullptr;
    }
  }
  wchar_t full[PATH_MAX];
  const DWORD length = GetFullPathNameW(wide.c_str(), PATH_MAX, full, nullptr);
  if (length == 0 || length >= PATH_MAX) {
    errno = ENAMETOOLONG;
    return nullptr;
  }
  std::string text = Narrow(std::wstring(full, length));
  std::replace(text.begin(), text.end(), '\\', '/');
  if (resolved == nullptr) {
    return _strdup(text.c_str());
  }
  std::memcpy(resolved, text.c_str(), std::min<std::size_t>(text.size() + 1, PATH_MAX));
  resolved[PATH_MAX - 1] = '\0';
  return resolved;
}

char* mkdtemp(char* pattern) {
  const std::size_t length = std::strlen(pattern);
  if (length < 6 || std::strcmp(pattern + length - 6, "XXXXXX") != 0) {
    errno = EINVAL;
    return nullptr;
  }
  static std::atomic<unsigned> count{0};
  constexpr char kAlphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
  for (int attempt = 0; attempt < 100; ++attempt) {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    unsigned long long value = static_cast<unsigned long long>(now.QuadPart) * 2654435761ULL ^
                               (static_cast<unsigned long long>(GetCurrentProcessId()) << 20) ^
                               count.fetch_add(1);
    for (std::size_t i = 0; i < 6; ++i) {
      pattern[length - 6 + i] = kAlphabet[value % 36];
      value /= 36;
    }
    if (mkdir(pattern, 0700) == 0) {
      return pattern;
    }
    if (errno != EEXIST) {
      return nullptr;
    }
  }
  return nullptr;
}

int reb_rename(const char* from, const char* to) {
  return Rename(Wide(from), Wide(to), true);
}
int reb_rename_noreplace(const char* from, const char* to) {
  return Rename(Wide(from), Wide(to), false);
}

int flock(const int descriptor, const int operation) {
  const EntryPtr entry = Find(descriptor);
  if (!entry) {
    return -1;
  }
  OVERLAPPED at{};
  at.OffsetHigh = 0x7FFFFFFFU;
  if (operation & LOCK_UN) {
    return UnlockFileEx(entry->handle, 0, 1, 0, &at) ? 0 : Fail();
  }
  DWORD flags = (operation & LOCK_EX) ? LOCKFILE_EXCLUSIVE_LOCK : 0;
  if (operation & LOCK_NB) {
    flags |= LOCKFILE_FAIL_IMMEDIATELY;
  }
  if (LockFileEx(entry->handle, flags, 0, 1, 0, &at)) {
    return 0;
  }
  const DWORD error = GetLastError();
  return FailWith(error == ERROR_LOCK_VIOLATION || error == ERROR_IO_PENDING ? EWOULDBLOCK
                                                                             : Errno(error));
}

int posix_fallocate(const int descriptor, const off_t offset, const off_t length) {
  const EntryPtr entry = Find(descriptor);
  if (!entry) {
    return EBADF;
  }
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(entry->handle, &size)) {
    return Errno(GetLastError());
  }
  const off_t end = offset + length;
  if (end <= size.QuadPart) {
    return 0;
  }
  // The files are not sparse, so both calls take clusters now and a full volume
  // is found here.
  FILE_ALLOCATION_INFO allocation{};
  allocation.AllocationSize.QuadPart = end;
  if (!SetFileInformationByHandle(entry->handle, FileAllocationInfo, &allocation,
                                  sizeof(allocation))) {
    return Errno(GetLastError());
  }
  FILE_END_OF_FILE_INFO end_of_file{};
  end_of_file.EndOfFile.QuadPart = end;
  if (!SetFileInformationByHandle(entry->handle, FileEndOfFileInfo, &end_of_file,
                                  sizeof(end_of_file))) {
    return Errno(GetLastError());
  }
  return 0;
}

namespace {
int VolumeOf(const std::wstring& directory, struct statvfs* out) {
  ULARGE_INTEGER available{};
  ULARGE_INTEGER total{};
  ULARGE_INTEGER free{};
  if (!GetDiskFreeSpaceExW(directory.c_str(), &available, &total, &free)) {
    return Fail();
  }
  constexpr unsigned long long kBlock = 4096;
  out->f_bsize = kBlock;
  out->f_frsize = kBlock;
  out->f_blocks = total.QuadPart / kBlock;
  out->f_bfree = free.QuadPart / kBlock;
  out->f_bavail = available.QuadPart / kBlock;
  return 0;
}
}  // namespace

int statvfs(const char* path, struct statvfs* out) {
  return VolumeOf(Wide(path), out);
}
int fstatvfs(const int descriptor, struct statvfs* out) {
  if (reb::win::fstatvfs_hook != nullptr) {
    return reb::win::fstatvfs_hook(descriptor, out);
  }
  const EntryPtr entry = Find(descriptor);
  if (!entry) {
    return -1;
  }
  std::wstring path = PathOfHandle(entry->handle);
  if (entry->kind != Kind::kDirectory) {
    path.resize(path.find_last_of(L'\\') + 1);
  }
  return VolumeOf(path, out);
}

// ===========================================================================
// Directories

struct DIR {
  std::wstring path;
  HANDLE find = INVALID_HANDLE_VALUE;
  WIN32_FIND_DATAW data{};
  bool started = false;
  bool finished = false;
  int descriptor = -1;
  dirent entry{};
};

DIR* opendir(const char* path) {
  const int descriptor = open(path, O_RDONLY | O_DIRECTORY);
  if (descriptor < 0) {
    return nullptr;
  }
  DIR* const directory = fdopendir(descriptor);
  if (directory == nullptr) {
    close(descriptor);
  }
  return directory;
}

DIR* fdopendir(const int descriptor) {
  std::wstring path;
  if (!Resolve(descriptor, ".", path)) {
    return nullptr;
  }
  auto* directory = new DIR();
  path.pop_back();
  directory->path = path + L'*';
  directory->descriptor = descriptor;
  return directory;
}

struct dirent* readdir(DIR* directory) {
  if (directory->finished) {
    return nullptr;
  }
  if (!directory->started) {
    directory->find = FindFirstFileW(directory->path.c_str(), &directory->data);
    directory->started = true;
    if (directory->find == INVALID_HANDLE_VALUE) {
      directory->finished = true;
      if (GetLastError() != ERROR_FILE_NOT_FOUND) {
        errno = Errno(GetLastError());
      }
      return nullptr;
    }
  } else if (!FindNextFileW(directory->find, &directory->data)) {
    directory->finished = true;
    if (GetLastError() != ERROR_NO_MORE_FILES) {
      errno = Errno(GetLastError());
    }
    return nullptr;
  }
  const std::string name = Narrow(directory->data.cFileName);
  const std::size_t length = std::min(name.size(), sizeof(directory->entry.d_name) - 1);
  std::memcpy(directory->entry.d_name, name.data(), length);
  directory->entry.d_name[length] = '\0';
  return &directory->entry;
}

void rewinddir(DIR* directory) {
  if (directory->find != INVALID_HANDLE_VALUE) {
    FindClose(directory->find);
    directory->find = INVALID_HANDLE_VALUE;
  }
  directory->started = false;
  directory->finished = false;
}

int closedir(DIR* directory) {
  if (directory->find != INVALID_HANDLE_VALUE) {
    FindClose(directory->find);
  }
  const int descriptor = directory->descriptor;
  delete directory;
  return close(descriptor);
}

// ===========================================================================
// Mappings

void* mmap(void*, const std::size_t length, const int protection, const int flags,
           const int descriptor, const off_t offset) {
  HANDLE file = INVALID_HANDLE_VALUE;
  EntryPtr entry;
  if ((flags & MAP_ANON) == 0) {
    entry = Find(descriptor);
    if (!entry || entry->kind != Kind::kFile) {
      errno = EBADF;
      return MAP_FAILED;
    }
    file = entry->handle;
  }
  const DWORD page = (protection & PROT_WRITE) ? PAGE_READWRITE : PAGE_READONLY;
  const unsigned long long size = (flags & MAP_ANON) ? length : 0;
  const HANDLE mapping = CreateFileMappingW(file, nullptr, page, static_cast<DWORD>(size >> 32),
                                            static_cast<DWORD>(size), nullptr);
  if (mapping == nullptr) {
    errno = Errno(GetLastError());
    return MAP_FAILED;
  }
  const DWORD access = (protection & PROT_WRITE) ? FILE_MAP_WRITE : FILE_MAP_READ;
  void* const view = MapViewOfFile(
      mapping, access, static_cast<DWORD>(static_cast<unsigned long long>(offset) >> 32),
      static_cast<DWORD>(offset), length);
  const DWORD error = view == nullptr ? GetLastError() : ERROR_SUCCESS;
  // The view keeps the section alive.
  CloseHandle(mapping);
  if (view == nullptr) {
    errno = Errno(error);
    return MAP_FAILED;
  }
  Views& views = MappedViews();
  const std::lock_guard<std::mutex> lock(views.mutex);
  views.lengths[view] = length;
  return view;
}

int munmap(void* address, const std::size_t length) {
  Views& views = MappedViews();
  const std::lock_guard<std::mutex> lock(views.mutex);
  const auto found = views.lengths.find(address);
  if (found == views.lengths.end() || length < found->second) {
    return FailWith(EINVAL);
  }
  views.lengths.erase(found);
  return UnmapViewOfFile(address) ? 0 : Fail();
}

int mprotect(void* address, const std::size_t length, const int protection) {
  DWORD previous = 0;
  const DWORD page = (protection & PROT_WRITE)  ? PAGE_READWRITE
                     : (protection & PROT_READ) ? PAGE_READONLY
                                                : PAGE_NOACCESS;
  return VirtualProtect(address, length, page, &previous) ? 0 : Fail();
}

long sysconf(int) {
  SYSTEM_INFO information{};
  GetSystemInfo(&information);
  return static_cast<long>(information.dwPageSize);
}

// ===========================================================================
// Processes and signals

pid_t getpid() {
  return static_cast<pid_t>(GetCurrentProcessId());
}

pid_t getppid() {
  struct Parent {
    DWORD id = 0;
    HANDLE process = nullptr;
  };
  static const Parent parent = [] {
    Parent found;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot != INVALID_HANDLE_VALUE) {
      PROCESSENTRY32W entry{};
      entry.dwSize = sizeof(entry);
      for (BOOL more = Process32FirstW(snapshot, &entry); more;
           more = Process32NextW(snapshot, &entry)) {
        if (entry.th32ProcessID == GetCurrentProcessId()) {
          found.id = entry.th32ParentProcessID;
          break;
        }
      }
      CloseHandle(snapshot);
    }
    if (found.id != 0) {
      found.process = OpenProcess(SYNCHRONIZE, FALSE, found.id);
    }
    return found;
  }();
  if (parent.process == nullptr || WaitForSingleObject(parent.process, 0) == WAIT_OBJECT_0) {
    return 1;
  }
  return static_cast<pid_t>(parent.id);
}

uid_t getuid() {
  return 0;
}
uid_t geteuid() {
  return 0;
}

int usleep(const useconds_t microseconds) {
  // Sleep() rounds up to the timer tick, about 16 ms; a high resolution timer
  // keeps the short waits of the drain loop short.
  thread_local const HANDLE timer = CreateWaitableTimerExW(
      nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  LARGE_INTEGER due{};
  due.QuadPart = -static_cast<long long>(microseconds) * 10;
  if (timer != nullptr && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
    WaitForSingleObject(timer, INFINITE);
  } else {
    Sleep((microseconds + 999) / 1000);
  }
  return 0;
}

int setenv(const char* name, const char* value, const int overwrite) {
  if (!overwrite && std::getenv(name) != nullptr) {
    return 0;
  }
  return _putenv_s(name, value) == 0 ? 0 : -1;
}
int unsetenv(const char* name) {
  return _putenv_s(name, "") == 0 ? 0 : -1;
}

int pipe(int descriptors[2]) {
  HANDLE ends[2] = {nullptr, nullptr};
  if (!CreatePipe(&ends[0], &ends[1], nullptr, 1 << 16)) {
    return Fail();
  }
  descriptors[0] = AddHandle(ends[0], Kind::kPipe, O_RDONLY);
  descriptors[1] = AddHandle(ends[1], Kind::kPipe, O_WRONLY);
  if (descriptors[0] < 0 || descriptors[1] < 0) {
    close(descriptors[0]);
    close(descriptors[1]);
    return FailWith(EMFILE);
  }
  return 0;
}

int sigemptyset(sigset_t* set) {
  *set = 0;
  return 0;
}

int sigaction(const int number, const struct sigaction* action, struct sigaction* previous) {
  if (number <= 0 || number >= 32 || number == SIGKILL || number == SIGSTOP) {
    return FailWith(EINVAL);
  }
  Signals& state = SignalState();
  const std::lock_guard<std::mutex> lock(state.mutex);
  if (number == SIGINT && !state.set[number] && InterruptIgnoredByParent()) {
    state.actions[number].sa_handler = SIG_IGN;
    state.set[number] = true;
    Listen(state, number);
  }
  if (previous != nullptr) {
    *previous = state.actions[number];
    if (!state.set[number]) {
      previous->sa_handler = SIG_DFL;
    }
  }
  if (action != nullptr) {
    state.actions[number] = *action;
    state.set[number] = true;
    const bool crt = number == SIGINT || number == SIGTERM;
    if (action->sa_handler != SIG_DFL) {
      // SIGPIPE does not exist here: a write to a gone peer only fails.
      if (number != SIGPIPE) {
        Listen(state, number);
      }
      if (crt) {
        std::signal(number, action->sa_handler == SIG_IGN ? SIG_IGN : &FromCrt);
      }
    } else if (crt) {
      std::signal(number, SIG_DFL);
    }
  }
  return 0;
}

int kill(const pid_t process, const int number) {
  if (process <= 0) {
    return FailWith(EINVAL);
  }
  const DWORD id = static_cast<DWORD>(process);
  if (number != 0 && number != SIGKILL && number != SIGSTOP && number != SIGCONT) {
    const HANDLE event =
        OpenEventW(EVENT_MODIFY_STATE, FALSE, SignalEventName(id, number).c_str());
    if (event != nullptr) {
      SetEvent(event);
      CloseHandle(event);
      return 0;
    }
  }
  DWORD access = SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION;
  if (number == SIGSTOP || number == SIGCONT) {
    access |= PROCESS_SUSPEND_RESUME;
  } else if (number != 0) {
    access |= PROCESS_TERMINATE;
  }
  const HANDLE handle = OpenProcess(access, FALSE, id);
  if (handle == nullptr) {
    if (GetLastError() == ERROR_INVALID_PARAMETER) {
      return FailWith(ESRCH);
    }
    // It exists and is not ours to open.
    return number == 0 ? 0 : FailWith(EPERM);
  }
  int result = 0;
  if (WaitForSingleObject(handle, 0) == WAIT_OBJECT_0) {
    result = FailWith(ESRCH);
  } else if (number == SIGSTOP || number == SIGCONT) {
    using Change = LONG(NTAPI*)(HANDLE);
    const auto change = reinterpret_cast<Change>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"),
                       number == SIGSTOP ? "NtSuspendProcess" : "NtResumeProcess")));
    if (change == nullptr || change(handle) < 0) {
      result = FailWith(EPERM);
    }
  } else if (number != 0) {
    // No handler there: the default of these signals ends the process.
    if (!TerminateProcess(handle, kKilledBase | static_cast<unsigned>(number))) {
      result = Fail();
    }
  }
  CloseHandle(handle);
  return result;
}

int posix_spawn(pid_t* process, const char* path, const posix_spawn_file_actions_t*,
                const posix_spawnattr_t*, char* const arguments[], char* const[]) {
  std::wstring program = Wide(path);
  if (GetFileAttributesW(program.c_str()) == INVALID_FILE_ATTRIBUTES) {
    program += L".exe";
  }
  std::wstring command;
  for (std::size_t i = 0; arguments[i] != nullptr; ++i) {
    if (i != 0) {
      command += L' ';
    }
    command += Quote(Wide(arguments[i]));
  }

  static std::mutex spawning;
  const std::lock_guard<std::mutex> lock(spawning);
  std::vector<HANDLE> inherited;
  std::vector<HANDLE> temporary;
  std::wstring passed;
  auto duplicate = [&](const HANDLE source) -> HANDLE {
    HANDLE copy = nullptr;
    if (source == nullptr || source == INVALID_HANDLE_VALUE ||
        !DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &copy, 0, TRUE,
                         DUPLICATE_SAME_ACCESS)) {
      return INVALID_HANDLE_VALUE;
    }
    inherited.push_back(copy);
    temporary.push_back(copy);
    return copy;
  };
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = duplicate(GetStdHandle(STD_INPUT_HANDLE));
  startup.StartupInfo.hStdOutput = duplicate(GetStdHandle(STD_OUTPUT_HANDLE));
  startup.StartupInfo.hStdError = duplicate(GetStdHandle(STD_ERROR_HANDLE));
  {
    Table& table = Descriptors();
    const std::lock_guard<std::mutex> table_lock(table.mutex);
    for (std::size_t i = 3; i < table.entries.size(); ++i) {
      const EntryPtr& entry = table.entries[i];
      if (entry && entry->inherit && entry->kind != Kind::kSocket) {
        const HANDLE copy = duplicate(entry->handle);
        if (copy != INVALID_HANDLE_VALUE) {
          passed += std::to_wstring(i) + L"," +
                    std::to_wstring(reinterpret_cast<std::uintptr_t>(copy)) + L";";
        }
      }
    }
  }
  if (!passed.empty()) {
    SetEnvironmentVariableW(L"REB_INHERITED_FDS", passed.c_str());
  }
  void (*const interrupt)(int) = std::signal(SIGINT, SIG_DFL);
  std::signal(SIGINT, interrupt);
  const bool ignore_interrupt = interrupt == SIG_IGN;
  if (ignore_interrupt) {
    SetEnvironmentVariableW(L"REB_SIGINT_IGNORED", L"1");
  }

  SIZE_T size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
  std::vector<std::uint8_t> list(size);
  startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list.data());
  InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size);
  if (!inherited.empty()) {
    UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                              inherited.data(), inherited.size() * sizeof(HANDLE), nullptr,
                              nullptr);
  }
  PROCESS_INFORMATION information{};
  const BOOL created = CreateProcessW(
      program.c_str(), command.data(), nullptr, nullptr, inherited.empty() ? FALSE : TRUE,
      EXTENDED_STARTUPINFO_PRESENT | (ignore_interrupt ? CREATE_NEW_PROCESS_GROUP : 0U), nullptr,
      nullptr, &startup.StartupInfo, &information);
  const int error = created ? 0 : Errno(GetLastError());
  DeleteProcThreadAttributeList(startup.lpAttributeList);
  for (const HANDLE handle : temporary) {
    CloseHandle(handle);
  }
  SetEnvironmentVariableW(L"REB_INHERITED_FDS", nullptr);
  if (ignore_interrupt) {
    SetEnvironmentVariableW(L"REB_SIGINT_IGNORED", nullptr);
  }
  if (!created) {
    return error;
  }
  CloseHandle(information.hThread);
  *process = static_cast<pid_t>(information.dwProcessId);
  Children& children = ChildProcesses();
  const std::lock_guard<std::mutex> children_lock(children.mutex);
  children.handles[*process] = information.hProcess;
  return 0;
}

pid_t waitpid(const pid_t process, int* status, const int options) {
  HANDLE handle = nullptr;
  {
    Children& children = ChildProcesses();
    const std::lock_guard<std::mutex> lock(children.mutex);
    const auto found = children.handles.find(process);
    if (found == children.handles.end()) {
      errno = ECHILD;
      return -1;
    }
    handle = found->second;
  }
  const DWORD waited = WaitForSingleObject(handle, (options & WNOHANG) ? 0 : INFINITE);
  if (waited == WAIT_TIMEOUT) {
    return 0;
  }
  DWORD code = 0;
  if (waited != WAIT_OBJECT_0 || !GetExitCodeProcess(handle, &code)) {
    return Fail();
  }
  if (status != nullptr) {
    if ((code & 0xFFFFFF00U) == kKilledBase) {
      *status = static_cast<int>(code & 0x7FU);
    } else if (code >= 0xC0000000U) {
      *status = SIGSEGV;
    } else {
      *status = static_cast<int>((code & 0xFFU) << 8);
    }
  }
  Children& children = ChildProcesses();
  const std::lock_guard<std::mutex> lock(children.mutex);
  children.handles.erase(process);
  CloseHandle(handle);
  return process;
}

int pause() {
  Sleep(INFINITE);
  return -1;
}

std::FILE* popen(const char* command, const char* mode) {
  return _wpopen(Wide(command).c_str(), Wide(mode).c_str());
}

int pclose(std::FILE* stream) {
  const int code = _pclose(stream);
  return code < 0 ? -1 : (code & 0xFF) << 8;
}

int getrlimit(const int resource, rlimit* limit) {
  if (resource < 0 || resource >= 16) {
    return FailWith(EINVAL);
  }
  if (resource == RLIMIT_NOFILE) {
    Table& table = Descriptors();
    const std::lock_guard<std::mutex> lock(table.mutex);
    *limit = {table.soft_limit, table.hard_limit};
    return 0;
  }
  Limits& limits = ResourceLimits();
  const std::lock_guard<std::mutex> lock(limits.mutex);
  *limit = limits.values[resource];
  return 0;
}

int setrlimit(const int resource, const rlimit* limit) {
  if (resource < 0 || resource >= 16 || limit->rlim_cur > limit->rlim_max) {
    return FailWith(EINVAL);
  }
  if (resource == RLIMIT_NOFILE) {
    Table& table = Descriptors();
    const std::lock_guard<std::mutex> lock(table.mutex);
    if (limit->rlim_max > table.hard_limit) {
      return FailWith(EPERM);
    }
    table.soft_limit = limit->rlim_cur;
    table.hard_limit = limit->rlim_max;
    return 0;
  }
  Limits& limits = ResourceLimits();
  const std::lock_guard<std::mutex> lock(limits.mutex);
  if ((resource == RLIMIT_AS || resource == RLIMIT_CPU) && limit->rlim_cur != RLIM_INFINITY) {
    const HANDLE job = ResourceJob();
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION information{};
    if (job == nullptr ||
        !QueryInformationJobObject(job, JobObjectExtendedLimitInformation, &information,
                                   sizeof(information), nullptr)) {
      return Fail();
    }
    if (resource == RLIMIT_AS) {
      information.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
      information.ProcessMemoryLimit = static_cast<SIZE_T>(limit->rlim_cur);
    } else {
      information.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_TIME;
      information.BasicLimitInformation.PerProcessUserTimeLimit.QuadPart =
          static_cast<LONGLONG>(limit->rlim_cur) * 10'000'000LL;
    }
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &information,
                                 sizeof(information))) {
      return Fail();
    }
  }
  limits.values[resource] = *limit;
  return 0;
}

// ===========================================================================
// Sockets

int socket(const int family, const int type, const int protocol) {
  if (family != AF_UNIX || type != SOCK_STREAM || protocol != 0) {
    return FailWith(EINVAL);
  }
  const std::uintptr_t made = sockets::Open();
  return made == sockets::kInvalid ? -1 : AddSocket(made);
}
int bind(const int descriptor, const sockaddr* address, const socklen_t length) {
  const EntryPtr entry = FindSocket(descriptor);
  return entry ? sockets::Bind(entry->socket, address, length) : -1;
}
int listen(const int descriptor, const int backlog) {
  const EntryPtr entry = FindSocket(descriptor);
  return entry ? sockets::Listen(entry->socket, backlog) : -1;
}
int accept(const int descriptor, sockaddr*, socklen_t*) {
  const EntryPtr entry = FindSocket(descriptor);
  if (!entry) {
    return -1;
  }
  const std::uintptr_t accepted = sockets::Accept(entry->socket);
  return accepted == sockets::kInvalid ? -1 : AddSocket(accepted);
}
int connect(const int descriptor, const sockaddr* address, const socklen_t length) {
  const EntryPtr entry = FindSocket(descriptor);
  return entry ? sockets::Connect(entry->socket, address, length) : -1;
}
ssize_t send(const int descriptor, const void* data, const std::size_t size, const int flags) {
  const EntryPtr entry = FindSocket(descriptor);
  if (!entry) {
    return -1;
  }
  if (flags & MSG_DONTWAIT) {
    sockets::PollEntry wanted;
    wanted.socket = entry->socket;
    wanted.write = true;
    if (sockets::Poll(&wanted, 1, 0) == 0) {
      return FailWith(EAGAIN);
    }
  }
  return static_cast<ssize_t>(sockets::Send(entry->socket, data, size));
}
ssize_t recv(const int descriptor, void* data, const std::size_t size, const int flags) {
  const EntryPtr entry = FindSocket(descriptor);
  if (!entry) {
    return -1;
  }
  if (flags & MSG_DONTWAIT) {
    sockets::PollEntry wanted;
    wanted.socket = entry->socket;
    wanted.read = true;
    if (sockets::Poll(&wanted, 1, 0) == 0) {
      return FailWith(EAGAIN);
    }
  }
  return static_cast<ssize_t>(sockets::Receive(entry->socket, data, size));
}
int shutdown(const int descriptor, const int how) {
  const EntryPtr entry = FindSocket(descriptor);
  return entry ? sockets::Shutdown(entry->socket, how) : -1;
}
int setsockopt(const int descriptor, const int level, const int option, const void* value,
               const socklen_t size) {
  const EntryPtr entry = FindSocket(descriptor);
  if (!entry) {
    return -1;
  }
  if (level == SOL_SOCKET && (option == SO_RCVTIMEO || option == SO_SNDTIMEO) &&
      size == static_cast<socklen_t>(sizeof(timeval))) {
    const auto* time = static_cast<const timeval*>(value);
    DWORD milliseconds = static_cast<DWORD>(time->tv_sec * 1000 + time->tv_usec / 1000);
    if (milliseconds == 0 && time->tv_usec > 0) {
      milliseconds = 1;
    }
    return sockets::SetOption(entry->socket, level, option, &milliseconds, sizeof(milliseconds));
  }
  return sockets::SetOption(entry->socket, level, option, value, size);
}
int getsockopt(const int descriptor, const int level, const int option, void* value,
               socklen_t* size) {
  const EntryPtr entry = FindSocket(descriptor);
  return entry ? sockets::GetOption(entry->socket, level, option, value, size) : -1;
}

namespace {
bool RunsAsCurrentUser(const DWORD process) {
  const HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process);
  if (handle == nullptr) {
    return false;
  }
  const std::vector<std::uint8_t> user = TokenUserOf(handle);
  CloseHandle(handle);
  return !user.empty() && CurrentUserSid() != nullptr &&
         EqualSid(reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid, CurrentUserSid());
}
}  // namespace

int getpeereid(const int descriptor, uid_t* user, gid_t* group) {
  const EntryPtr entry = FindSocket(descriptor);
  if (!entry) {
    return -1;
  }
  const unsigned long peer = sockets::PeerProcess(entry->socket);
  if (peer == 0) {
    return -1;
  }
  *user = RunsAsCurrentUser(peer) ? 0U : 1U;
  *group = 0;
  return 0;
}

int poll(pollfd* descriptors, const nfds_t count, const int timeout_ms) {
  struct Watched {
    EntryPtr entry;
    std::size_t socket_index = 0;
  };
  std::vector<Watched> watched(count);
  std::vector<sockets::PollEntry> socket_set;
  bool other = false;
  for (nfds_t i = 0; i < count; ++i) {
    if (descriptors[i].fd < 0) {
      continue;
    }
    watched[i].entry = Find(descriptors[i].fd);
    if (watched[i].entry && watched[i].entry->kind == Kind::kSocket) {
      watched[i].socket_index = socket_set.size();
      sockets::PollEntry wanted;
      wanted.socket = watched[i].entry->socket;
      wanted.read = (descriptors[i].events & POLLIN) != 0;
      wanted.write = (descriptors[i].events & POLLOUT) != 0;
      socket_set.push_back(wanted);
    } else {
      other = true;
    }
  }
  const ULONGLONG started = GetTickCount64();
  for (;;) {
    // Sockets wait in WSAPoll; a pipe cannot join it, so a set with one is
    // looked at in short turns.
    int turn = timeout_ms;
    if (other || socket_set.empty()) {
      turn = socket_set.empty() ? 0 : 5;
      if (timeout_ms >= 0) {
        const long long left = timeout_ms - static_cast<long long>(GetTickCount64() - started);
        turn = static_cast<int>(std::min<long long>(turn, std::max<long long>(left, 0)));
      }
    }
    if (!socket_set.empty() &&
        sockets::Poll(socket_set.data(), socket_set.size(), turn) < 0) {
      return -1;
    }
    int ready = 0;
    for (nfds_t i = 0; i < count; ++i) {
      pollfd& wanted = descriptors[i];
      wanted.revents = 0;
      if (wanted.fd < 0) {
        continue;
      }
      const EntryPtr& entry = watched[i].entry;
      if (!entry) {
        wanted.revents = POLLNVAL;
      } else if (entry->kind == Kind::kSocket) {
        const sockets::PollEntry& got = socket_set[watched[i].socket_index];
        wanted.revents = static_cast<short>(
            (got.readable ? POLLIN : 0) | (got.writable ? POLLOUT : 0) |
            (got.error ? POLLERR : 0) | (got.hangup ? POLLHUP : 0));
      } else if (entry->kind == Kind::kPipe && (entry->flags & O_ACCMODE) != O_WRONLY) {
        DWORD available = 0;
        if (!PeekNamedPipe(entry->handle, nullptr, 0, nullptr, &available, nullptr)) {
          wanted.revents = POLLHUP;
        } else if (available > 0) {
          wanted.revents = static_cast<short>(wanted.events & POLLIN);
        }
      } else {
        wanted.revents = static_cast<short>(wanted.events & (POLLIN | POLLOUT));
      }
      ready += wanted.revents != 0 ? 1 : 0;
    }
    if (ready > 0) {
      return ready;
    }
    if (timeout_ms >= 0 &&
        static_cast<long long>(GetTickCount64() - started) >= timeout_ms) {
      return 0;
    }
    if (socket_set.empty()) {
      usleep(2000);
    }
  }
}

// ===========================================================================
// Handles between processes

namespace reb::win {

int SecureRandom(void* data, const std::size_t size) {
  return BCryptGenRandom(nullptr, static_cast<PUCHAR>(data), static_cast<ULONG>(size),
                         BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0
             ? 0
             : FailWith(EIO);
}

int SendHandleToPeer(const int socket, const int descriptor, std::uint64_t* handle) {
  const EntryPtr connection = FindSocket(socket);
  const EntryPtr file = Find(descriptor);
  if (!connection || !file) {
    return -1;
  }
  const unsigned long peer = sockets::PeerProcess(connection->socket);
  if (peer == 0) {
    return -1;
  }
  const HANDLE process = OpenProcess(PROCESS_DUP_HANDLE, FALSE, peer);
  if (process == nullptr) {
    return Fail();
  }
  HANDLE copy = nullptr;
  const bool done = DuplicateHandle(GetCurrentProcess(), file->handle, process, &copy, 0, FALSE,
                                    DUPLICATE_SAME_ACCESS) != 0;
  const DWORD error = done ? ERROR_SUCCESS : GetLastError();
  CloseHandle(process);
  if (!done) {
    return FailWith(Errno(error));
  }
  *handle = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(copy));
  return 0;
}

int AdoptHandle(const std::uint64_t handle) {
  const HANDLE adopted = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(handle));
  return AddHandle(adopted, KindOfHandle(adopted), O_RDWR);
}

std::uint64_t HandleOf(const int descriptor) {
  const EntryPtr entry = Find(descriptor);
  return entry ? static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(entry->handle)) : 0;
}

}  // namespace reb::win
