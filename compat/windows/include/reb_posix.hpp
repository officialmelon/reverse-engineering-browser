#ifndef REB_COMPAT_WINDOWS_POSIX_HPP_
#define REB_COMPAT_WINDOWS_POSIX_HPP_

// The part of POSIX the host tools use, over Win32 and Winsock. On Windows this
// directory is on the include path, so `#include <unistd.h>` and its relatives
// resolve here and the sources keep their POSIX calls. Descriptors are entries
// of this layer's own table (files, directories, pipes and AF_UNIX sockets);
// they are not CRT descriptors. Paths are UTF-8. No windows.h here.
//
// What differs from POSIX is written beside the declaration that differs.

#ifndef _WIN32
#error "this shim is for Windows only"
#endif

#include <../ucrt/sys/types.h>

#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>

#ifndef EDQUOT
#define EDQUOT 1122
#endif

using ssize_t = std::ptrdiff_t;
using pid_t = int;
using uid_t = unsigned int;
using gid_t = unsigned int;
using mode_t = unsigned int;
using off_t = long long;
using socklen_t = int;
using useconds_t = unsigned int;
using nfds_t = unsigned long;
using rlim_t = unsigned long long;

// -- Files --------------------------------------------------------------------

#define O_RDONLY 0x0
#define O_WRONLY 0x1
#define O_RDWR 0x2
#define O_ACCMODE 0x3
#define O_APPEND 0x8
#define O_CREAT 0x100
#define O_TRUNC 0x200
#define O_EXCL 0x400
#define O_CLOEXEC 0x10000
#define O_DIRECTORY 0x20000
#define O_NOFOLLOW 0x40000
#define O_NONBLOCK 0x80000

#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4
#define FD_CLOEXEC 1

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

#define AT_FDCWD (-100)
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR 0x200

#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4

#define PATH_MAX 4096

#define S_IFMT 0170000
#define S_IFSOCK 0140000
#define S_IFLNK 0120000
#define S_IFREG 0100000
#define S_IFDIR 0040000
#define S_IFCHR 0020000
#define S_IFIFO 0010000
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
#define S_ISLNK(m) (((m) & S_IFMT) == S_IFLNK)
#define S_IRWXU 0700
#define S_IRUSR 0400
#define S_IWUSR 0200
#define S_IXUSR 0100
#define S_IRWXG 0070
#define S_IRGRP 0040
#define S_IWGRP 0020
#define S_IXGRP 0010
#define S_IRWXO 0007
#define S_IROTH 0004
#define S_IWOTH 0002
#define S_IXOTH 0001

// st_uid is always the caller's and group/other bits are always clear: Windows
// has no such modes. Privacy is a DACL (current user and SYSTEM) set on every
// file and folder made with a private mode. A reparse point is never S_ISREG.
struct stat {
  unsigned long long st_dev;
  unsigned long long st_ino;
  mode_t st_mode;
  unsigned int st_nlink;
  uid_t st_uid;
  gid_t st_gid;
  off_t st_size;
  long long st_mtime;
  long long st_blocks;  // of 512 bytes, from the allocation size
};
using ino_t = unsigned long long;

int open(const char* path, int flags, int mode = 0);
int open(const wchar_t* path, int flags, int mode = 0);
int openat(int directory, const char* name, int flags, int mode = 0);
int close(int descriptor);
ssize_t read(int descriptor, void* buffer, std::size_t count);
ssize_t write(int descriptor, const void* buffer, std::size_t count);
ssize_t pread(int descriptor, void* buffer, std::size_t count, off_t offset);
ssize_t pwrite(int descriptor, const void* buffer, std::size_t count, off_t offset);
off_t lseek(int descriptor, off_t offset, int whence);
int ftruncate(int descriptor, off_t size);
int truncate(const char* path, off_t size);
// A directory, which NTFS cannot always flush, succeeds: its metadata is
// journaled.
int fsync(int descriptor);
int dup(int descriptor);
int fcntl(int descriptor, int command, int argument = 0);

int stat(const char* path, struct stat* out);
int lstat(const char* path, struct stat* out);
int stat(const wchar_t* path, struct stat* out);
int fstat(int descriptor, struct stat* out);
int fstatat(int directory, const char* name, struct stat* out, int flags);

int chmod(const char* path, int mode);
mode_t umask(mode_t mask);
int mkdir(const char* path, int mode = 0777);
int mkdirat(int directory, const char* name, int mode);
int unlink(const char* path);
int unlinkat(int directory, const char* name, int flags);
int rmdir(const char* path);
int link(const char* from, const char* to);
int linkat(int from_directory, const char* from, int to_directory, const char* to, int flags);
int access(const char* path, int mode);
char* realpath(const char* path, char* resolved);
char* mkdtemp(char* pattern);
// rename(2): replaces `to`. The CRT's ::rename fails when `to` exists.
int reb_rename(const char* from, const char* to);
// renameat2(RENAME_NOREPLACE).
int reb_rename_noreplace(const char* from, const char* to);

#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8
// LockFileEx on one byte far past any data, so reads are never blocked.
int flock(int descriptor, int operation);

int posix_fallocate(int descriptor, off_t offset, off_t length);

using fsblkcnt_t = unsigned long long;
struct statvfs {
  unsigned long long f_bsize;
  unsigned long long f_frsize;
  fsblkcnt_t f_blocks;
  fsblkcnt_t f_bfree;
  fsblkcnt_t f_bavail;
};
int statvfs(const char* path, struct statvfs* out);
int fstatvfs(int descriptor, struct statvfs* out);

// -- Directories --------------------------------------------------------------

struct dirent {
  char d_name[1024];
};
struct DIR;
DIR* opendir(const char* path);
DIR* fdopendir(int descriptor);
struct dirent* readdir(DIR* directory);
void rewinddir(DIR* directory);
int closedir(DIR* directory);

// -- Mappings -----------------------------------------------------------------

#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_ANON 0x20
#define MAP_ANONYMOUS MAP_ANON
#define MAP_FAILED (reinterpret_cast<void*>(-1))
void* mmap(void* address, std::size_t length, int protection, int flags, int descriptor,
           off_t offset);
// Whole mappings only: Windows cannot unmap a part of a view.
int munmap(void* address, std::size_t length);
int mprotect(void* address, std::size_t length, int protection);

#define _SC_PAGESIZE 30
long sysconf(int name);

// -- Processes ----------------------------------------------------------------

pid_t getpid();
// 1 once the parent has exited, as a reparented POSIX process would see.
pid_t getppid();
uid_t getuid();
uid_t geteuid();
int usleep(useconds_t microseconds);
int setenv(const char* name, const char* value, int overwrite);
int unsetenv(const char* name);
int pipe(int descriptors[2]);

#ifndef SIGHUP
#define SIGHUP 1
#endif
#define SIGBUS 7
#define SIGKILL 9
#define SIGUSR1 10
#define SIGPIPE 13
#define SIGCONT 18
#define SIGSTOP 19
#define SA_RESTART 1
#define SA_NODEFER 2

using sigset_t = unsigned long long;
struct sigaction {
  void (*sa_handler)(int);
  sigset_t sa_mask;
  int sa_flags;
};
int sigemptyset(sigset_t* set);
// A handled signal is a named event of this process, Local\reb-signal-v1-<pid>-<n>,
// which kill() of another process sets (docs/development/windows-ipc.md).
int sigaction(int number, const struct sigaction* action, struct sigaction* previous);
int kill(pid_t process, int number);

struct posix_spawn_file_actions_t;
struct posix_spawnattr_t;
// The child gets the caller's environment (`environment` is not read) and the
// descriptors marked with fcntl(F_SETFD, 0), under the same numbers.
int posix_spawn(pid_t* process, const char* path, const posix_spawn_file_actions_t* actions,
                const posix_spawnattr_t* attributes, char* const arguments[],
                char* const environment[]);
extern "C" char** environ;

#define WNOHANG 1
#define WIFEXITED(status) (((status) & 0x7f) == 0)
#define WEXITSTATUS(status) (((status) >> 8) & 0xff)
#define WIFSIGNALED(status) (((status) & 0x7f) != 0)
#define WTERMSIG(status) ((status) & 0x7f)
pid_t waitpid(pid_t process, int* status, int options);
// Sleeps until the process is ended.
int pause();
// _popen with the exit status encoded as wait() encodes it.
std::FILE* popen(const char* command, const char* mode);
int pclose(std::FILE* stream);

#define RLIMIT_CPU 0
#define RLIMIT_FSIZE 1
#define RLIMIT_CORE 4
#define RLIMIT_NOFILE 7
#define RLIMIT_AS 9
#define RLIM_INFINITY (~0ULL)
struct rlimit {
  rlim_t rlim_cur;
  rlim_t rlim_max;
};
// RLIMIT_NOFILE bounds this layer's table; RLIMIT_AS and RLIMIT_CPU are
// enforced by a job object; the others have no Windows meaning and only store.
int getrlimit(int resource, struct rlimit* limit);
int setrlimit(int resource, const struct rlimit* limit);

// -- Sockets ------------------------------------------------------------------

#define AF_UNIX 1
#define SOCK_STREAM 1
#define SOL_SOCKET 0xffff
#define SO_SNDBUF 0x1001
#define SO_RCVBUF 0x1002
#define SO_SNDTIMEO 0x1005
#define SO_RCVTIMEO 0x1006
#define MSG_NOSIGNAL 0
#define MSG_DONTWAIT 0x40000000
#define SHUT_RD 0
#define SHUT_WR 1
#define SHUT_RDWR 2

struct sockaddr {
  unsigned short sa_family;
  char sa_data[14];
};
struct sockaddr_un {
  unsigned short sun_family;
  char sun_path[108];
};
struct timeval {
  long long tv_sec;
  long tv_usec;
};

int socket(int family, int type, int protocol);
int bind(int descriptor, const sockaddr* address, socklen_t length);
int listen(int descriptor, int backlog);
int accept(int descriptor, sockaddr* address, socklen_t* length);
int connect(int descriptor, const sockaddr* address, socklen_t length);
ssize_t send(int descriptor, const void* data, std::size_t size, int flags);
ssize_t recv(int descriptor, void* data, std::size_t size, int flags);
int shutdown(int descriptor, int how);
int setsockopt(int descriptor, int level, int option, const void* value, socklen_t size);
int getsockopt(int descriptor, int level, int option, void* value, socklen_t* size);
// uid 0 when the peer process runs as the current user, 1 when it does not.
int getpeereid(int descriptor, uid_t* user, gid_t* group);

#define POLLIN 0x1
#define POLLOUT 0x4
#define POLLERR 0x8
#define POLLHUP 0x10
#define POLLNVAL 0x20
struct pollfd {
  int fd;
  short events;
  short revents;
};
int poll(pollfd* descriptors, nfds_t count, int timeout_ms);

// -- Test hooks ---------------------------------------------------------------

namespace reb::win {
// In place of the link-time replacement the tests use on Unix: when set, called
// instead of the real fsync and fstatvfs.
extern int (*fsync_hook)(int descriptor);
extern int (*fstatvfs_hook)(int descriptor, struct statvfs* out);
}  // namespace reb::win

// -- Randomness ---------------------------------------------------------------

namespace reb::win {
// BCryptGenRandom. 0, or -1 with errno.
int SecureRandom(void* data, std::size_t size);
}  // namespace reb::win

// -- Handles between processes (in place of SCM_RIGHTS) ------------------------

namespace reb::win {
// Duplicates the file behind `descriptor` into the process at the other end of
// the connected socket. `handle` is valid in that process.
int SendHandleToPeer(int socket, int descriptor, std::uint64_t* handle);
// A descriptor that owns `handle`, a file handle of this process.
int AdoptHandle(std::uint64_t handle);
// The handle behind a descriptor, still owned by the descriptor.
std::uint64_t HandleOf(int descriptor);
}  // namespace reb::win

#endif  // REB_COMPAT_WINDOWS_POSIX_HPP_
