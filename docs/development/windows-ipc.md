# Windows IPC contract

What the Windows x64 host tools speak. The browser overlay, the Rust backend
and any launcher must match it. Unix behaviour is unchanged.

## Sockets

- `AF_UNIX`, `SOCK_STREAM` through Winsock (`winsock2.h` + `afunix.h`). No TCP.
- Same socket paths and same wire bytes as on Unix (`include/reb/local_ipc.hpp`:
  64-byte `LocalIpcHello`, then the service protocol).
- `sockaddr_un.sun_path` is 108 bytes including the NUL, UTF-8.
- A listener appears under its final name only once it listens (bind to a
  staging name in the same folder, then rename without replace).
- A socket file is an `IO_REPARSE_TAG_AF_UNIX` reparse point. Check existence
  with `GetFileAttributesW`; remove with `DeleteFileW`.
- Services check the peer with `SIO_AF_UNIX_GETPEERPID` and require the peer
  process to run as the same user SID. Clients need no extra step.

## Token files

- 64 lowercase hex characters plus `\n`, written in binary mode.
- No POSIX mode/uid check. A token file that is a reparse point or a directory
  is refused. Files the tools create get a protected DACL: current user and
  SYSTEM only.

## Recorder ring handoff (replaces `SCM_RIGHTS`)

The request and reply structs of `common/native_recording_protocol.h` are
unchanged (`RecorderRequest` 32 bytes, `RecorderReply` 440 bytes). On Windows:

1. The recorder gets the client's process id with `SIO_AF_UNIX_GETPEERPID`.
2. For each ring of a grant it `DuplicateHandle`s a **file** handle (read and
   write access, not a section handle) of the ring file into the client.
3. It sends the 440-byte `RecorderReply`, immediately followed by
   `reply.ring_count` values of 8 bytes each (little-endian `uint64`), in the
   order of `reply.rings`. Each value is a `HANDLE` valid in the client's
   process. Replies with `ring_count == 0` (status, announce) have no trailer.
4. The client owns the handles (`CloseHandle`). The browser process wraps each
   in `base::File` (`base::File(base::ScopedPlatformFile(handle))`) and sends it
   over the existing `array<mojo_base.mojom.File> rings`.
5. The renderer maps the whole file: `CreateFileMappingW(file, nullptr,
   PAGE_READWRITE, 0, 0, nullptr)` then `MapViewOfFile(FILE_MAP_ALL_ACCESS, 0,
   0, 0)` (or `base::MemoryMappedFile` with `READ_WRITE`). Size is
   `4096 + capacity_words * 8`.

The connecting process must allow the recorder (same user, same or lower
integrity than the recorder's) to open it with `PROCESS_DUP_HANDLE`; an
ordinary browser process does.

## Ring waiting and clock

`common/native_recording_ring.h` (host build and overlay compile the same file):

- `RingClockNs()` is `QueryPerformanceCounter` in nanoseconds
  (`std::chrono::steady_clock` with MSVC), the base of `base::TimeTicks`.
- Windows has no futex for memory shared between processes. A producer that
  waits for room sleeps about 1 ms and rechecks `drained`, `recorder_state` and
  `heartbeat`. `wake` and `producer_waiting` keep their meaning; waking is a
  no-op. Layout is unchanged.

## Stopping a service (replaces signals)

Windows cannot send `SIGTERM` to another process. Each service that installs a
stop handler creates one auto-reset named event per signal:

    Local\reb-signal-v1-<pid>-<number>

| number | meaning | used by |
| --- | --- | --- |
| 2 | SIGINT | recorder, broker, artifact receiver |
| 15 | SIGTERM | recorder, broker, artifact receiver |
| 10 | SIGUSR1 (capture stop) | event broker |

To stop a service: `OpenEventW(EVENT_MODIFY_STATE, FALSE, name)` then
`SetEvent`. The event exists shortly after the process starts, and always before
the service's socket appears. Ctrl+C / Ctrl+Break in a shared console act as
SIGINT; console close, logoff and shutdown as SIGTERM. `TerminateProcess` is the
equivalent of `SIGKILL` (unclean stop record).

A recorder that must ignore SIGINT (as the Unix launcher arranges with
`SIG_IGN`) is started with environment variable `REB_SIGINT_IGNORED=1`,
preferably also with `CREATE_NEW_PROCESS_GROUP`.

The recorder stops itself when the process that started it exits.

## Binary standard streams

All tools switch stdin and stdout to binary mode.

## Host-build note for overlay sources

The CMake host build compiles `common/native_console_io.cc` and other overlay
sources against a POSIX shim (`compat/windows/include`), and defines
`REB_WIN_COMPAT`. A Windows-specific branch added there for Chromium should be
guarded `#if BUILDFLAG(IS_WIN) && !defined(REB_WIN_COMPAT)` (with
`build/build_config.h` included only under `__has_include`).

## File locks

`flock` is `LockFileEx` on one byte at offset `0x7FFFFFFF00000000`
(`OffsetHigh = 0x7FFFFFFF`, `Offset = 0`). A program that must exclude a host
tool locks that byte; a whole-file lock overlaps it and also excludes.

## Differences from Unix

- A mapped ring file cannot be shortened, so a removed ring gives its disk
  space back only when the recorder and the page have both unmapped it.
- Permission bits and file owners are not checked; see Token files.
