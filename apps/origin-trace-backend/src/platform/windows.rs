//! The Windows forms of the file, lock, process and socket primitives the
//! Unix code takes from libc.
use super::net::UnixStream;
use std::{
    ffi::c_void,
    fs::{File, OpenOptions},
    io,
    os::windows::{
        ffi::OsStrExt,
        fs::OpenOptionsExt,
        io::{AsRawHandle, AsRawSocket, FromRawHandle, OwnedHandle},
    },
    path::{Path, PathBuf},
    ptr::{null, null_mut},
};
use windows_sys::Win32::{
    Foundation::{
        CloseHandle, ERROR_IO_PENDING, ERROR_LOCK_VIOLATION, ERROR_NOT_LOCKED, FILETIME, HANDLE,
        INVALID_HANDLE_VALUE, LocalFree, WAIT_TIMEOUT,
    },
    Networking::WinSock::{SOCKET, WSAIoctl},
    Security::{
        AdjustTokenPrivileges, Authorization::ConvertStringSidToSidW, Cryptography, EqualSid,
        GetLengthSid, GetTokenInformation, SID_AND_ATTRIBUTES, SetTokenInformation,
        TOKEN_ADJUST_DEFAULT, TOKEN_ADJUST_PRIVILEGES, TOKEN_MANDATORY_LABEL, TOKEN_QUERY,
        TOKEN_USER, TokenIntegrityLevel, TokenUser,
    },
    Storage::FileSystem::{
        BY_HANDLE_FILE_INFORMATION, FILE_ATTRIBUTE_DIRECTORY, FILE_ATTRIBUTE_REPARSE_POINT,
        FILE_ATTRIBUTE_TAG_INFO, FILE_BASIC_INFO, FILE_FLAG_BACKUP_SEMANTICS,
        FILE_FLAG_OPEN_REPARSE_POINT, FILE_SHARE_DELETE, FILE_SHARE_READ, FILE_SHARE_WRITE,
        FileAttributeTagInfo, FileBasicInfo, GetFileInformationByHandle,
        GetFileInformationByHandleEx, LOCKFILE_EXCLUSIVE_LOCK, LOCKFILE_FAIL_IMMEDIATELY,
        LockFileEx, UnlockFileEx,
    },
    System::{
        IO::OVERLAPPED,
        JobObjects::{AssignProcessToJobObject, CreateJobObjectW, TerminateJobObject},
        ProcessStatus::{GetProcessMemoryInfo, PROCESS_MEMORY_COUNTERS},
        SystemInformation::{GlobalMemoryStatusEx, MEMORYSTATUSEX},
        Threading::{
            EVENT_MODIFY_STATE, ExitProcess, GetCurrentProcess, GetProcessTimes, OpenEventW,
            OpenProcess, OpenProcessToken, PROCESS_QUERY_LIMITED_INFORMATION, PROCESS_SET_QUOTA,
            PROCESS_SYNCHRONIZE, PROCESS_TERMINATE, SetEvent, SetProcessMitigationPolicy,
            TerminateProcess, WaitForSingleObject,
        },
    },
};

/// `CREATE_NO_WINDOW`: a helper never opens a console of its own.
pub const CREATE_NO_WINDOW: u32 = 0x0800_0000;
/// `CREATE_NEW_PROCESS_GROUP`: a console Ctrl+C for the caller is not for it.
pub const CREATE_NEW_PROCESS_GROUP: u32 = 0x0000_0200;

fn checked(ok: i32) -> io::Result<()> {
    if ok == 0 {
        Err(io::Error::last_os_error())
    } else {
        Ok(())
    }
}

fn owned(handle: HANDLE) -> io::Result<OwnedHandle> {
    if handle.is_null() || handle == INVALID_HANDLE_VALUE {
        Err(io::Error::last_os_error())
    } else {
        // SAFETY: a fresh handle that nothing else owns.
        Ok(unsafe { OwnedHandle::from_raw_handle(handle) })
    }
}

fn wide(text: impl AsRef<std::ffi::OsStr>) -> Vec<u16> {
    text.as_ref().encode_wide().chain(Some(0)).collect()
}

// ---- Locks -----------------------------------------------------------------

/// Windows byte-range locks are mandatory, so one byte far past any content is
/// locked and the file stays readable while it is held. It conflicts with any
/// other lock of that byte or of the whole file. The C++ services lock the
/// same byte (docs/development/windows-ipc.md).
const LOCK_AT: u64 = 0x7FFF_FFFF_0000_0000;

fn overlapped() -> OVERLAPPED {
    // SAFETY: an all-zero OVERLAPPED is valid.
    let mut at: OVERLAPPED = unsafe { std::mem::zeroed() };
    at.Anonymous.Anonymous.Offset = LOCK_AT as u32;
    at.Anonymous.Anonymous.OffsetHigh = (LOCK_AT >> 32) as u32;
    at
}

/// `flock`: shared or exclusive, waiting or not. A lock held elsewhere is
/// `ErrorKind::WouldBlock` when not waiting.
pub fn lock(file: &File, exclusive: bool, wait: bool) -> io::Result<()> {
    let mut flags = 0;
    if exclusive {
        flags |= LOCKFILE_EXCLUSIVE_LOCK;
    }
    if !wait {
        flags |= LOCKFILE_FAIL_IMMEDIATELY;
    }
    let mut at = overlapped();
    // SAFETY: an open handle and an OVERLAPPED that outlives the call.
    if unsafe { LockFileEx(file.as_raw_handle(), flags, 0, 1, 0, &mut at) } != 0 {
        return Ok(());
    }
    let error = io::Error::last_os_error();
    match error.raw_os_error().map(|code| code as u32) {
        Some(ERROR_LOCK_VIOLATION | ERROR_IO_PENDING) => Err(io::ErrorKind::WouldBlock.into()),
        _ => Err(error),
    }
}

pub fn unlock(file: &File) -> io::Result<()> {
    let mut at = overlapped();
    // SAFETY: as in `lock`.
    if unsafe { UnlockFileEx(file.as_raw_handle(), 0, 1, 0, &mut at) } != 0 {
        return Ok(());
    }
    let error = io::Error::last_os_error();
    if error.raw_os_error() == Some(ERROR_NOT_LOCKED as i32) {
        return Ok(());
    }
    Err(error)
}

/// Whether another process holds `path` exclusively. None when nobody can be
/// asked: there is no such regular file.
pub fn writer_holds(path: &Path) -> Option<bool> {
    let file = open_nofollow(OpenOptions::new().read(true), path).ok()?;
    if !file.metadata().ok()?.is_file() {
        return None;
    }
    match lock(&file, false, false) {
        Ok(()) => {
            let _ = unlock(&file);
            Some(false)
        }
        Err(error) => (error.kind() == io::ErrorKind::WouldBlock).then_some(true),
    }
}

// ---- Files -----------------------------------------------------------------

/// What `stat` answers, from an open handle.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Info {
    pub dev: u64,
    pub ino: u64,
    pub size: u64,
    /// Last write and last change, in 100 ns units.
    pub mtime: i64,
    pub ctime: i64,
    pub links: u64,
    pub directory: bool,
    /// A symlink, junction, socket or other stand-in, not a plain entry.
    pub reparse: u32,
}

impl Info {
    pub fn is_dir(&self) -> bool {
        self.directory && self.reparse == 0
    }
    pub fn is_file(&self) -> bool {
        !self.directory && self.reparse == 0
    }
}

const TAG_AF_UNIX: u32 = 0x8000_0023;
/// Set in the tags that stand for another name: symlinks and junctions.
const TAG_NAME_SURROGATE: u32 = 0x2000_0000;

fn reparse_tag(file: &File, attributes: u32) -> io::Result<u32> {
    if attributes & FILE_ATTRIBUTE_REPARSE_POINT == 0 {
        return Ok(0);
    }
    // SAFETY: zeroed is valid, and the size given is the struct's.
    let mut tag: FILE_ATTRIBUTE_TAG_INFO = unsafe { std::mem::zeroed() };
    checked(unsafe {
        GetFileInformationByHandleEx(
            file.as_raw_handle(),
            FileAttributeTagInfo,
            (&raw mut tag).cast(),
            size_of::<FILE_ATTRIBUTE_TAG_INFO>() as u32,
        )
    })?;
    let tag = tag.ReparseTag;
    // Cloud and deduplication placeholders are the file itself.
    Ok(if tag == TAG_AF_UNIX || tag & TAG_NAME_SURROGATE != 0 {
        tag
    } else {
        0
    })
}

fn ticks(time: FILETIME) -> i64 {
    ((u64::from(time.dwHighDateTime) << 32) | u64::from(time.dwLowDateTime)) as i64
}

pub fn info(file: &File) -> io::Result<Info> {
    // SAFETY: zeroed is valid for both structs, and each call gets an open
    // handle and a buffer of the size it names.
    let mut by_handle: BY_HANDLE_FILE_INFORMATION = unsafe { std::mem::zeroed() };
    checked(unsafe { GetFileInformationByHandle(file.as_raw_handle(), &mut by_handle) })?;
    let mut basic: FILE_BASIC_INFO = unsafe { std::mem::zeroed() };
    checked(unsafe {
        GetFileInformationByHandleEx(
            file.as_raw_handle(),
            FileBasicInfo,
            (&raw mut basic).cast(),
            size_of::<FILE_BASIC_INFO>() as u32,
        )
    })?;
    Ok(Info {
        dev: u64::from(by_handle.dwVolumeSerialNumber),
        ino: (u64::from(by_handle.nFileIndexHigh) << 32) | u64::from(by_handle.nFileIndexLow),
        size: (u64::from(by_handle.nFileSizeHigh) << 32) | u64::from(by_handle.nFileSizeLow),
        mtime: ticks(by_handle.ftLastWriteTime),
        ctime: basic.ChangeTime,
        links: u64::from(by_handle.nNumberOfLinks),
        directory: by_handle.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY != 0,
        reparse: reparse_tag(file, by_handle.dwFileAttributes)?,
    })
}

/// `lstat`: the entry itself, a link not followed.
pub fn path_info(path: &Path) -> io::Result<Info> {
    let file = OpenOptions::new()
        .access_mode(0)
        .custom_flags(FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT)
        .open(path)?;
    info(&file)
}

/// `stat`: what `path` leads to.
pub fn followed_info(path: &Path) -> io::Result<Info> {
    let file = OpenOptions::new()
        .access_mode(0)
        .custom_flags(FILE_FLAG_BACKUP_SEMANTICS)
        .open(path)?;
    info(&file)
}

pub fn is_socket(path: &Path) -> bool {
    path_info(path).is_ok_and(|found| found.reparse == TAG_AF_UNIX)
}

fn link_refused() -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, "it is a link, not the file")
}

/// Whether `open_nofollow` refused a link.
pub fn is_link_refusal(error: &io::Error) -> bool {
    error.kind() == io::ErrorKind::InvalidInput
}

/// `O_NOFOLLOW`: opens `path` itself and refuses a link, junction or socket.
/// `options` must not truncate; a directory opens too.
pub fn open_nofollow(options: &OpenOptions, path: &Path) -> io::Result<File> {
    let mut options = options.clone();
    options.custom_flags(FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT);
    let file = options.open(path)?;
    if info(&file)?.reparse != 0 {
        return Err(link_refused());
    }
    Ok(file)
}

/// A directory held open so that neither it nor a directory above it can be
/// renamed or removed while entries are reached through its path. This is
/// what keeps the joined paths below as anchored as `openat`.
pub struct Dir {
    pub file: File,
    pub path: PathBuf,
}

impl Dir {
    /// The directory at `path` itself: a link at its last name is refused.
    pub fn open(path: &Path) -> io::Result<Self> {
        let mut options = OpenOptions::new();
        options
            .access_mode(0x0001 | 0x0080) // list, read attributes
            .share_mode(FILE_SHARE_READ | FILE_SHARE_WRITE);
        let file = open_nofollow(&options, path)?;
        if !info(&file)?.directory {
            return Err(io::ErrorKind::NotADirectory.into());
        }
        Ok(Self {
            file,
            path: path.to_owned(),
        })
    }
    pub fn try_clone(&self) -> io::Result<Self> {
        Ok(Self {
            file: self.file.try_clone()?,
            path: self.path.clone(),
        })
    }
    /// The path of one direct entry. A name that would leave the directory, or
    /// name a stream of a file, is refused.
    pub fn entry(&self, name: &str) -> io::Result<PathBuf> {
        if name.is_empty() || name == "." || name == ".." || name.contains(['/', '\\', ':', '\0'])
        {
            return Err(io::ErrorKind::InvalidFilename.into());
        }
        Ok(self.path.join(name))
    }
    pub fn open_file(&self, name: &str, options: &OpenOptions) -> io::Result<File> {
        open_nofollow(options, &self.entry(name)?)
    }
    pub fn child(&self, name: &str) -> io::Result<Self> {
        Self::open(&self.entry(name)?)
    }
}

/// Share flags that let a file be renamed over or removed while it is open,
/// as on Unix.
pub const SHARE_ALL: u32 = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

// ---- Processes -------------------------------------------------------------

fn process(access: u32, pid: u32) -> io::Result<OwnedHandle> {
    // SAFETY: OpenProcess takes no pointers.
    owned(unsafe { OpenProcess(access, 0, pid) })
}

/// A process and everything it starts from now on: the Windows form of a
/// process group, held by a job object.
#[derive(Debug)]
pub struct Group(Option<OwnedHandle>);

impl Group {
    /// Takes the running process `pid` into a new group.
    pub fn of(pid: u32) -> io::Result<Self> {
        // SAFETY: an unnamed job with default security.
        let job = owned(unsafe { CreateJobObjectW(null(), null()) })?;
        let target = process(PROCESS_SET_QUOTA | PROCESS_TERMINATE, pid)?;
        // SAFETY: two open handles.
        checked(unsafe { AssignProcessToJobObject(job.as_raw_handle(), target.as_raw_handle()) })?;
        Ok(Self(Some(job)))
    }
    /// `Group::of`, or nothing to kill when the process has already gone.
    pub fn attach(pid: u32) -> Self {
        Self::of(pid).unwrap_or(Self(None))
    }
    /// Ends every process of the group.
    pub fn kill(&self) {
        if let Some(job) = &self.0 {
            // SAFETY: an open job handle.
            unsafe { TerminateJobObject(job.as_raw_handle(), 1) };
        }
    }
}

/// One process, held by handle so that its number is never taken for another.
#[derive(Debug)]
pub struct Watched(OwnedHandle);

impl Watched {
    pub fn new(pid: u32) -> Option<Self> {
        process(PROCESS_SYNCHRONIZE, pid).ok().map(Self)
    }
    pub fn alive(&self) -> bool {
        // SAFETY: an open process handle.
        unsafe { WaitForSingleObject(self.0.as_raw_handle(), 0) == WAIT_TIMEOUT }
    }
}

pub fn alive(pid: u32) -> bool {
    Watched::new(pid).is_some_and(|process| process.alive())
}

/// Ends one process at once. Windows has no signal that asks another process
/// without a shared console to stop.
pub fn terminate(pid: u32) -> io::Result<()> {
    let target = process(PROCESS_TERMINATE, pid)?;
    // SAFETY: an open process handle.
    checked(unsafe { TerminateProcess(target.as_raw_handle(), 1) })
}

/// When `pid` started, which tells it from a later process of the same number.
pub fn start_time(pid: u32) -> Option<u64> {
    let target = process(PROCESS_QUERY_LIMITED_INFORMATION, pid).ok()?;
    let zero = FILETIME {
        dwLowDateTime: 0,
        dwHighDateTime: 0,
    };
    let (mut created, mut exited, mut kernel, mut user) = (zero, zero, zero, zero);
    // SAFETY: an open handle and four owned out parameters.
    checked(unsafe {
        GetProcessTimes(
            target.as_raw_handle(),
            &mut created,
            &mut exited,
            &mut kernel,
            &mut user,
        )
    })
    .ok()?;
    Some(ticks(created) as u64)
}

/// The event an event broker waits on for a stop that leaves the browser
/// running: its `SIGUSR1`, number 10. The broker creates it
/// (docs/development/windows-ipc.md, Stopping a service).
pub fn broker_stop_event(pid: u32) -> String {
    format!("Local\\reb-signal-v1-{pid}-10")
}

pub fn set_event(name: &str) -> io::Result<()> {
    let name = wide(name);
    // SAFETY: a NUL-terminated name that outlives the call.
    let event = owned(unsafe { OpenEventW(EVENT_MODIFY_STATE, 0, name.as_ptr()) })?;
    // SAFETY: an open event handle.
    checked(unsafe { SetEvent(event.as_raw_handle()) })
}

/// The peak resident set of this process, in bytes.
pub fn peak_working_set() -> u64 {
    // SAFETY: zeroed counters of the size given.
    let mut counters: PROCESS_MEMORY_COUNTERS = unsafe { std::mem::zeroed() };
    let size = size_of::<PROCESS_MEMORY_COUNTERS>() as u32;
    if unsafe { GetProcessMemoryInfo(GetCurrentProcess(), &mut counters, size) } == 0 {
        return 0;
    }
    counters.PeakWorkingSetSize as u64
}

pub fn physical_memory() -> Option<u64> {
    // SAFETY: zeroed with its length set, as the call requires.
    let mut status: MEMORYSTATUSEX = unsafe { std::mem::zeroed() };
    status.dwLength = size_of::<MEMORYSTATUSEX>() as u32;
    (unsafe { GlobalMemoryStatusEx(&mut status) } != 0 && status.ullTotalPhys > 0)
        .then_some(status.ullTotalPhys)
}

pub fn exit_now(code: i32) -> ! {
    // SAFETY: ends the process without unwinding.
    unsafe { ExitProcess(code as u32) }
}

fn token(access: u32, of: HANDLE) -> io::Result<OwnedHandle> {
    let mut handle = null_mut();
    // SAFETY: a live process handle and an owned out parameter.
    checked(unsafe { OpenProcessToken(of, access, &mut handle) })?;
    owned(handle)
}

/// Restricts a worker that only reads untrusted input from its pipes: no
/// privileges, low integrity (it can write nothing of the user's), no child
/// processes and no generated code. Unlike the Unix sandboxes it cannot deny
/// network sockets or file reads; that needs an AppContainer set by the parent.
pub fn restrict_worker() -> io::Result<()> {
    // SAFETY: the pseudo handle of this process is always valid.
    let token = token(
        TOKEN_ADJUST_PRIVILEGES | TOKEN_ADJUST_DEFAULT | TOKEN_QUERY,
        unsafe { GetCurrentProcess() },
    )?;
    // SAFETY: disabling all privileges takes no new state.
    checked(unsafe {
        AdjustTokenPrivileges(token.as_raw_handle(), 1, null(), 0, null_mut(), null_mut())
    })?;
    let low = wide("S-1-16-4096");
    let mut sid = null_mut();
    // SAFETY: a NUL-terminated SID string; the result is freed below.
    checked(unsafe { ConvertStringSidToSidW(low.as_ptr(), &mut sid) })?;
    let label = TOKEN_MANDATORY_LABEL {
        Label: SID_AND_ATTRIBUTES {
            Sid: sid,
            Attributes: 0x20, // SE_GROUP_INTEGRITY
        },
    };
    // SAFETY: a label and a SID that live across the call.
    let set = checked(unsafe {
        SetTokenInformation(
            token.as_raw_handle(),
            TokenIntegrityLevel,
            (&raw const label).cast(),
            size_of::<TOKEN_MANDATORY_LABEL>() as u32 + GetLengthSid(sid),
        )
    });
    // SAFETY: allocated by ConvertStringSidToSidW.
    unsafe { LocalFree(sid) };
    set?;
    // ProcessDynamicCodePolicy, ProcessExtensionPointDisablePolicy and
    // ProcessChildProcessPolicy, each set by its first flag.
    for policy in [2, 6, 13] {
        let flags: u32 = 1;
        // SAFETY: a four-byte flags word, the size of these policies.
        checked(unsafe {
            SetProcessMitigationPolicy(policy, (&raw const flags).cast(), size_of::<u32>())
        })?;
    }
    Ok(())
}

// ---- Sockets and random ----------------------------------------------------

fn user_of(process: HANDLE) -> io::Result<Vec<u64>> {
    let token = token(TOKEN_QUERY, process)?;
    let mut buffer = vec![0u64; 64];
    let mut length = 0;
    // SAFETY: an aligned buffer of the size given.
    checked(unsafe {
        GetTokenInformation(
            token.as_raw_handle(),
            TokenUser,
            buffer.as_mut_ptr().cast(),
            (buffer.len() * 8) as u32,
            &mut length,
        )
    })?;
    Ok(buffer)
}

/// The process at the other end of a connected socket.
fn peer_pid(socket: SOCKET) -> io::Result<u32> {
    const SIO_AF_UNIX_GETPEERPID: u32 = 0x5800_0100;
    let (mut pid, mut returned) = (0u32, 0u32);
    // SAFETY: a live socket and an output buffer of the size given.
    let status = unsafe {
        WSAIoctl(
            socket,
            SIO_AF_UNIX_GETPEERPID,
            null::<c_void>(),
            0,
            (&raw mut pid).cast(),
            size_of::<u32>() as u32,
            &mut returned,
            null_mut(),
            None,
        )
    };
    if status != 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(pid)
}

/// Whether the peer of `stream` runs as this user. Anything that cannot be
/// read is refused.
pub fn peer_is_current_user(stream: &UnixStream) -> bool {
    let same = || -> io::Result<bool> {
        let peer = peer_pid(stream.as_raw_socket() as SOCKET)?;
        let peer = process(PROCESS_QUERY_LIMITED_INFORMATION, peer)?;
        let theirs = user_of(peer.as_raw_handle())?;
        // SAFETY: the pseudo handle of this process is always valid.
        let ours = user_of(unsafe { GetCurrentProcess() })?;
        // SAFETY: both buffers hold a TOKEN_USER that the system filled.
        Ok(unsafe {
            EqualSid(
                (*theirs.as_ptr().cast::<TOKEN_USER>()).User.Sid,
                (*ours.as_ptr().cast::<TOKEN_USER>()).User.Sid,
            ) != 0
        })
    };
    same().unwrap_or(false)
}

pub fn random(bytes: &mut [u8]) -> io::Result<()> {
    for chunk in bytes.chunks_mut(u32::MAX as usize) {
        // SAFETY: a buffer of the length given.
        let status = unsafe {
            Cryptography::BCryptGenRandom(
                null_mut(),
                chunk.as_mut_ptr(),
                chunk.len() as u32,
                Cryptography::BCRYPT_USE_SYSTEM_PREFERRED_RNG,
            )
        };
        if status != 0 {
            return Err(io::Error::other("The system random source failed"));
        }
    }
    Ok(())
}

/// Closes a raw handle value this module did not wrap.
pub fn close(handle: HANDLE) {
    // SAFETY: the caller owns the handle.
    unsafe { CloseHandle(handle) };
}

// ---- The capture browser ---------------------------------------------------

/// The Chromium process that holds `profile`. Chromium on Windows keeps no
/// lock naming its process; its singleton is a message window of the class
/// `Chrome_MessageWindow` titled with the profile folder.
pub fn profile_holder(profile: &Path) -> Option<u32> {
    use windows_sys::Win32::UI::WindowsAndMessaging::{
        FindWindowExW, GetWindowTextW, GetWindowThreadProcessId, HWND_MESSAGE,
    };
    let spelled = |text: &str| {
        text.trim_start_matches(r"\\?\")
            .replace('/', "\\")
            .trim_end_matches('\\')
            .to_lowercase()
    };
    let wanted = spelled(&std::path::absolute(profile).ok()?.to_string_lossy());
    let class = wide("Chrome_MessageWindow");
    let mut window = null_mut();
    let mut title = vec![0u16; 32768];
    loop {
        // SAFETY: a NUL-terminated class name and the last window found.
        window = unsafe { FindWindowExW(HWND_MESSAGE, window, class.as_ptr(), null()) };
        if window.is_null() {
            return None;
        }
        // SAFETY: a buffer of the length given.
        let length =
            unsafe { GetWindowTextW(window, title.as_mut_ptr(), title.len() as i32) };
        if spelled(&String::from_utf16_lossy(&title[..length.max(0) as usize])) == wanted {
            let mut pid = 0;
            // SAFETY: an owned out parameter.
            unsafe { GetWindowThreadProcessId(window, &mut pid) };
            return (pid != 0).then_some(pid);
        }
    }
}
