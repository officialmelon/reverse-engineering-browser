//! What differs between Unix and Windows. Unix call sites keep their libc
//! calls; this module holds the Windows forms of them and the few names both
//! sides share.

#[cfg(unix)]
pub mod net {
    pub use std::os::unix::net::{UnixListener, UnixStream};
}
#[cfg(windows)]
pub mod net {
    //! AF_UNIX stream sockets (Windows 10 1803 and later), with the same
    //! paths and wire protocol as on Unix.
    pub use uds_windows::{UnixListener, UnixStream};
}

#[cfg(windows)]
pub mod windows;

/// Positional reads and writes of a whole buffer, as Unix `FileExt` names them.
#[cfg(unix)]
pub use std::os::unix::fs::FileExt as FileAt;
#[cfg(windows)]
pub trait FileAt {
    fn read_exact_at(&self, buffer: &mut [u8], offset: u64) -> std::io::Result<()>;
    fn write_all_at(&self, buffer: &[u8], offset: u64) -> std::io::Result<()>;
}
#[cfg(windows)]
impl FileAt for std::fs::File {
    fn read_exact_at(&self, mut buffer: &mut [u8], mut offset: u64) -> std::io::Result<()> {
        use std::os::windows::fs::FileExt;
        while !buffer.is_empty() {
            match self.seek_read(buffer, offset) {
                Ok(0) => return Err(std::io::ErrorKind::UnexpectedEof.into()),
                Ok(read) => {
                    buffer = &mut buffer[read..];
                    offset += read as u64;
                }
                Err(error) if error.kind() == std::io::ErrorKind::Interrupted => {}
                Err(error) => return Err(error),
            }
        }
        Ok(())
    }
    fn write_all_at(&self, mut buffer: &[u8], mut offset: u64) -> std::io::Result<()> {
        use std::os::windows::fs::FileExt;
        while !buffer.is_empty() {
            match self.seek_write(buffer, offset) {
                Ok(0) => return Err(std::io::ErrorKind::WriteZero.into()),
                Ok(written) => {
                    buffer = &buffer[written..];
                    offset += written as u64;
                }
                Err(error) if error.kind() == std::io::ErrorKind::Interrupted => {}
                Err(error) => return Err(error),
            }
        }
        Ok(())
    }
}

/// The signal that ended a process. Windows has none, so an exit code in the
/// NTSTATUS error range (a crash such as an access violation) stands for one.
pub fn exit_signal(status: &std::process::ExitStatus) -> Option<i32> {
    #[cfg(unix)]
    {
        std::os::unix::process::ExitStatusExt::signal(status)
    }
    #[cfg(windows)]
    {
        status.code().filter(|code| *code as u32 >= 0xC000_0000)
    }
}

/// Makes the directory entries of `directory` durable. NTFS journals them
/// itself and offers no flush of a directory to an unprivileged writer.
pub fn sync_directory(directory: &std::path::Path) -> std::io::Result<()> {
    #[cfg(unix)]
    {
        std::fs::File::open(directory)?.sync_all()
    }
    #[cfg(windows)]
    {
        std::fs::metadata(directory).map(drop)
    }
}

/// Bytes from the system's random source.
pub fn random(bytes: &mut [u8]) -> std::io::Result<()> {
    #[cfg(unix)]
    {
        use std::io::Read;
        std::fs::File::open("/dev/urandom")?.read_exact(bytes)
    }
    #[cfg(windows)]
    {
        windows::random(bytes)
    }
}

/// The user's home directory.
pub fn home_dir() -> Option<std::ffi::OsString> {
    let home = std::env::var_os("HOME").filter(|home| !home.is_empty());
    #[cfg(windows)]
    let home = home.or_else(|| std::env::var_os("USERPROFILE").filter(|home| !home.is_empty()));
    home
}

/// Opens `path` itself, refusing a symlink (and on Windows a junction), and
/// without waiting on a pipe put in its place.
pub fn open_nofollow(
    options: &std::fs::OpenOptions,
    path: &std::path::Path,
) -> std::io::Result<std::fs::File> {
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        options
            .clone()
            .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK | libc::O_CLOEXEC)
            .open(path)
    }
    #[cfg(windows)]
    {
        windows::open_nofollow(options, path)
    }
}

/// Mode 0600 for a file `options` creates. On Windows it takes the access list
/// of its per-user folder.
pub fn private(options: &mut std::fs::OpenOptions) -> &mut std::fs::OpenOptions {
    #[cfg(unix)]
    {
        std::os::unix::fs::OpenOptionsExt::mode(options, 0o600);
    }
    options
}

/// Mode 0700 for the folders `builder` creates, as `private` for files.
pub fn private_dir(builder: &mut std::fs::DirBuilder) -> &mut std::fs::DirBuilder {
    #[cfg(unix)]
    {
        std::os::unix::fs::DirBuilderExt::mode(builder, 0o700);
    }
    builder
}

/// Changes the Unix permission bits; Windows has none.
pub fn set_mode(path: &std::path::Path, mode: u32) -> std::io::Result<()> {
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        std::fs::set_permissions(path, std::fs::Permissions::from_mode(mode))
    }
    #[cfg(windows)]
    {
        let _ = mode;
        std::fs::metadata(path).map(drop)
    }
}

/// The volume and file numbers that tell one file object from another.
pub fn file_id(file: &std::fs::File) -> std::io::Result<(u64, u64)> {
    #[cfg(unix)]
    {
        use std::os::unix::fs::MetadataExt;
        file.metadata().map(|found| (found.dev(), found.ino()))
    }
    #[cfg(windows)]
    {
        windows::info(file).map(|found| (found.dev, found.ino))
    }
}
