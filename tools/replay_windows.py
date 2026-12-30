#!/usr/bin/env python3
# Copyright 2026 The Reverse Engineering Browser Authors
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this file,
# You can obtain one at https://mozilla.org/MPL/2.0/.
"""What tools/replay-recording.py needs of Windows.

The program runs in an AppContainer of its own with no capability, so it has no
network, loopback included, and opens only what is granted to that container: the
recording and its own two data files to read, and its folder to write. A job
object keeps it from starting processes, from the desktop and the clipboard, and
ends it with the launcher. Like any AppContainer it can also read what Windows
grants all of them, which is the Windows folder and Program Files. Where this
cannot be set up, nothing runs.
"""
import contextlib
import ctypes
from ctypes import wintypes
import os
from pathlib import Path
import secrets
import stat
import subprocess

DESCRIPTION = ("AppContainer without capabilities: no network; reads the recording, its own files and folder, and what "
               "Windows grants every AppContainer (the Windows and Program Files folders); writes its own folder. "
               "Job object: starts no process, no desktop or clipboard")


class Unavailable(Exception):
    """This machine cannot isolate the program."""


kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
advapi32 = ctypes.WinDLL("advapi32", use_last_error=True)
userenv = ctypes.WinDLL("userenv", use_last_error=True)


def function(library, name, result, *arguments):
    found = getattr(library, name)
    found.restype, found.argtypes = result, arguments
    return found


class SECURITY_CAPABILITIES(ctypes.Structure):
    _fields_ = [("AppContainerSid", ctypes.c_void_p), ("Capabilities", ctypes.c_void_p),
                ("CapabilityCount", wintypes.DWORD), ("Reserved", wintypes.DWORD)]


class STARTUPINFOW(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("lpReserved", wintypes.LPWSTR), ("lpDesktop", wintypes.LPWSTR),
                ("lpTitle", wintypes.LPWSTR)] + [
        (name, wintypes.DWORD) for name in ("dwX", "dwY", "dwXSize", "dwYSize", "dwXCountChars", "dwYCountChars",
                                            "dwFillAttribute", "dwFlags")] + [
        ("wShowWindow", wintypes.WORD), ("cbReserved2", wintypes.WORD), ("lpReserved2", ctypes.c_void_p),
        ("hStdInput", wintypes.HANDLE), ("hStdOutput", wintypes.HANDLE), ("hStdError", wintypes.HANDLE)]


class STARTUPINFOEXW(ctypes.Structure):
    _fields_ = [("StartupInfo", STARTUPINFOW), ("lpAttributeList", ctypes.c_void_p)]


class PROCESS_INFORMATION(ctypes.Structure):
    _fields_ = [("hProcess", wintypes.HANDLE), ("hThread", wintypes.HANDLE), ("dwProcessId", wintypes.DWORD),
                ("dwThreadId", wintypes.DWORD)]


class BASIC_LIMITS(ctypes.Structure):
    _fields_ = [("PerProcessUserTimeLimit", ctypes.c_int64), ("PerJobUserTimeLimit", ctypes.c_int64),
                ("LimitFlags", wintypes.DWORD), ("MinimumWorkingSetSize", ctypes.c_size_t),
                ("MaximumWorkingSetSize", ctypes.c_size_t), ("ActiveProcessLimit", wintypes.DWORD),
                ("Affinity", ctypes.c_size_t), ("PriorityClass", wintypes.DWORD),
                ("SchedulingClass", wintypes.DWORD)]


class EXTENDED_LIMITS(ctypes.Structure):
    _fields_ = [("BasicLimitInformation", BASIC_LIMITS), ("IoInfo", ctypes.c_uint64 * 6),
                ("ProcessMemoryLimit", ctypes.c_size_t), ("JobMemoryLimit", ctypes.c_size_t),
                ("PeakProcessMemoryUsed", ctypes.c_size_t), ("PeakJobMemoryUsed", ctypes.c_size_t)]


class OVERLAPPED(ctypes.Structure):
    _fields_ = [("Internal", ctypes.c_size_t), ("InternalHigh", ctypes.c_size_t), ("Offset", wintypes.DWORD),
                ("OffsetHigh", wintypes.DWORD), ("hEvent", wintypes.HANDLE)]


class SERVICE_STATUS(ctypes.Structure):
    _fields_ = [(name, wintypes.DWORD) for name in ("type", "state", "controls", "exit", "specific", "point", "wait")]


HANDLE, DWORD, BOOL, LPCWSTR, VOID = wintypes.HANDLE, wintypes.DWORD, wintypes.BOOL, wintypes.LPCWSTR, ctypes.c_void_p
CreateProfile = function(userenv, "CreateAppContainerProfile", ctypes.c_long, LPCWSTR, LPCWSTR, LPCWSTR, VOID, DWORD,
                         ctypes.POINTER(VOID))
DeleteProfile = function(userenv, "DeleteAppContainerProfile", ctypes.c_long, LPCWSTR)
SidToString = function(advapi32, "ConvertSidToStringSidW", BOOL, VOID, ctypes.POINTER(VOID))
FreeSid = function(advapi32, "FreeSid", VOID, VOID)
LocalFree = function(kernel32, "LocalFree", VOID, VOID)
OpenSCManager = function(advapi32, "OpenSCManagerW", HANDLE, LPCWSTR, LPCWSTR, DWORD)
OpenService = function(advapi32, "OpenServiceW", HANDLE, HANDLE, LPCWSTR, DWORD)
QueryServiceStatus = function(advapi32, "QueryServiceStatus", BOOL, HANDLE, ctypes.POINTER(SERVICE_STATUS))
CloseServiceHandle = function(advapi32, "CloseServiceHandle", BOOL, HANDLE)
InitializeAttributes = function(kernel32, "InitializeProcThreadAttributeList", BOOL, VOID, DWORD, DWORD,
                                ctypes.POINTER(ctypes.c_size_t))
UpdateAttribute = function(kernel32, "UpdateProcThreadAttribute", BOOL, VOID, DWORD, ctypes.c_size_t, VOID,
                           ctypes.c_size_t, VOID, VOID)
DeleteAttributes = function(kernel32, "DeleteProcThreadAttributeList", None, VOID)
CreateProcess = function(kernel32, "CreateProcessW", BOOL, LPCWSTR, wintypes.LPWSTR, VOID, VOID, BOOL, DWORD, VOID,
                         LPCWSTR, VOID, ctypes.POINTER(PROCESS_INFORMATION))
CreateFile = function(kernel32, "CreateFileW", HANDLE, LPCWSTR, DWORD, DWORD, VOID, DWORD, DWORD, HANDLE)
CreateJob = function(kernel32, "CreateJobObjectW", HANDLE, VOID, LPCWSTR)
SetJob = function(kernel32, "SetInformationJobObject", BOOL, HANDLE, ctypes.c_int, VOID, DWORD)
AssignToJob = function(kernel32, "AssignProcessToJobObject", BOOL, HANDLE, HANDLE)
TerminateJob = function(kernel32, "TerminateJobObject", BOOL, HANDLE, wintypes.UINT)
TerminateProcess = function(kernel32, "TerminateProcess", BOOL, HANDLE, wintypes.UINT)
ResumeThread = function(kernel32, "ResumeThread", DWORD, HANDLE)
WaitFor = function(kernel32, "WaitForSingleObject", DWORD, HANDLE, DWORD)
ExitCode = function(kernel32, "GetExitCodeProcess", BOOL, HANDLE, ctypes.POINTER(DWORD))
OpenProcess = function(kernel32, "OpenProcess", HANDLE, DWORD, BOOL, DWORD)
CloseHandle = function(kernel32, "CloseHandle", BOOL, HANDLE)
DuplicateHandle = function(kernel32, "DuplicateHandle", BOOL, HANDLE, HANDLE, HANDLE, ctypes.POINTER(HANDLE), DWORD,
                           BOOL, DWORD)
CurrentProcess = function(kernel32, "GetCurrentProcess", HANDLE)
LockFileEx = function(kernel32, "LockFileEx", BOOL, HANDLE, DWORD, DWORD, DWORD, DWORD, ctypes.POINTER(OVERLAPPED))
SystemDirectory = function(kernel32, "GetSystemDirectoryW", wintypes.UINT, wintypes.LPWSTR, wintypes.UINT)
WindowsDirectory = function(kernel32, "GetWindowsDirectoryW", wintypes.UINT, wintypes.LPWSTR, wintypes.UINT)
VolumeInformation = function(kernel32, "GetVolumeInformationW", BOOL, LPCWSTR, wintypes.LPWSTR, DWORD, VOID, VOID,
                             ctypes.POINTER(DWORD), wintypes.LPWSTR, DWORD)
VolumePathName = function(kernel32, "GetVolumePathNameW", BOOL, LPCWSTR, wintypes.LPWSTR, DWORD)

INVALID = HANDLE(-1).value


def failed(what):
    raise Unavailable(f"{what}: {ctypes.WinError(ctypes.get_last_error()).strerror}")


def is_link(found):
    """A symbolic link, a junction or any other reparse point, from os.lstat."""
    return bool(found.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT)


def keeps_permissions(path):
    root = ctypes.create_unicode_buffer(1024)
    flags = DWORD()
    return bool(VolumePathName(str(path), root, len(root))
                and VolumeInformation(root.value, None, 0, None, None, ctypes.byref(flags), None, 0)
                and flags.value & 0x00000008)  # FILE_PERSISTENT_ACLS


def service_runs(name):
    manager = OpenSCManager(None, None, 0x0001)
    if not manager:
        return False
    try:
        service = OpenService(manager, name, 0x0004)
        if not service:
            return False
        try:
            status = SERVICE_STATUS()
            return bool(QueryServiceStatus(service, ctypes.byref(status))) and status.state == 4
        finally:
            CloseServiceHandle(service)
    finally:
        CloseServiceHandle(manager)


@contextlib.contextmanager
def container():
    """A new AppContainer, never used before: (its SID, the SID as text)."""
    name = f"OriginTrace.RebReplay.{os.getpid()}.{secrets.token_hex(8)}"
    sid = VOID()
    result = CreateProfile(name, name, "One replay of a recording", None, 0, ctypes.byref(sid))
    if result:
        raise Unavailable(f"Windows made no AppContainer (0x{result & 0xffffffff:08x})")
    try:
        text = VOID()
        if not SidToString(sid, ctypes.byref(text)):
            failed("the AppContainer has no name")
        try:
            yield sid, ctypes.wstring_at(text)
        finally:
            LocalFree(text)
    finally:
        FreeSid(sid)
        DeleteProfile(name)


def available(*folders):
    """Raises Unavailable where the program cannot be cut off."""
    # Windows filters the network of an AppContainer through these two.
    for service in ("BFE", "mpssvc"):
        if not service_runs(service):
            raise Unavailable(f"the Windows service {service} does not run, so the network cannot be taken away")
    for folder in folders:
        if not keeps_permissions(folder):
            raise Unavailable(f"{folder} is on a drive without permissions (NTFS or ReFS is needed)")
    with container():
        pass


def icacls(*arguments):
    buffer = ctypes.create_unicode_buffer(32768)
    SystemDirectory(buffer, len(buffer))
    return subprocess.run([os.path.join(buffer.value, "icacls.exe"), *map(str, arguments)], capture_output=True,
                          check=False, creationflags=subprocess.CREATE_NO_WINDOW).returncode == 0


def own_files_only(folder):
    """Refuses a tree whose permissions would reach beyond it."""
    for parent, folders, files in os.walk(folder):
        for name in folders + files:
            found = os.lstat(os.path.join(parent, name))
            if is_link(found) or (name in files and found.st_nlink != 1):
                raise Unavailable(f"{os.path.join(parent, name)} is a link, and a link is not opened to the program")


@contextlib.contextmanager
def granted(sid, program, data, recording, out):
    """Opens to the container what a replay needs, and closes it again."""
    own_files_only(recording)
    taken = []
    try:
        # The recorder gives each file permissions of its own, so each is named.
        taken.append((recording, ["/T"]))
        if not icacls(recording, "/grant", f"*{sid}:(RX)", "/T", "/Q"):
            raise Unavailable(f"the recording could not be opened to the program: {recording}")
        taken.append((out, ["/T"]))
        if not icacls(out, "/grant", f"*{sid}:(OI)(CI)(M)", "/Q"):
            raise Unavailable(f"the folder of the replay could not be opened to the program: {out}")
        for path, access in [(program, "(RX)"), *((path, "(R)") for path in data if path.is_file())]:
            # Under Program Files this is refused and also not needed.
            if icacls(path, "/grant", f"*{sid}:{access}", "/Q"):
                taken.append((path, []))
        yield
    finally:
        for path, more in taken:
            icacls(path, "/remove:g", f"*{sid}", "/Q", *more)


class Program:
    """A process in the container, with what `subprocess.Popen` offers of it."""

    def __init__(self, command, sid, log, folder):
        import msvcrt

        self.job = self.process = None
        self.returncode = None
        handles = []
        attributes = None
        try:
            nothing = CreateFile("NUL", 0x80000000, 3, None, 3, 0, None)
            if nothing == INVALID:
                failed("NUL cannot be opened")
            handles.append(nothing)
            output = HANDLE()
            me = CurrentProcess()
            if not DuplicateHandle(me, msvcrt.get_osfhandle(log.fileno()), me, ctypes.byref(output), 0, True, 2):
                failed("the log cannot be handed on")
            handles.append(output.value)
            if not DuplicateHandle(me, nothing, me, ctypes.byref(entry := HANDLE()), 0, True, 2):
                failed("NUL cannot be handed on")
            handles.append(entry.value)

            size = ctypes.c_size_t()
            InitializeAttributes(None, 2, 0, ctypes.byref(size))
            attributes = ctypes.create_string_buffer(size.value)
            if not InitializeAttributes(attributes, 2, 0, ctypes.byref(size)):
                attributes = None
                failed("no attributes for the program")
            capabilities = SECURITY_CAPABILITIES(sid, None, 0, 0)
            inherited = (HANDLE * 2)(entry.value, output.value)
            for attribute, value in ((0x00020009, capabilities), (0x00020002, inherited)):
                if not UpdateAttribute(attributes, 0, attribute, ctypes.byref(value), ctypes.sizeof(value), None, None):
                    failed("the program cannot be confined")

            startup = STARTUPINFOEXW()
            startup.StartupInfo.cb = ctypes.sizeof(startup)
            startup.StartupInfo.dwFlags = 0x100  # STARTF_USESTDHANDLES
            startup.StartupInfo.hStdInput = entry.value
            startup.StartupInfo.hStdOutput = startup.StartupInfo.hStdError = output.value
            startup.lpAttributeList = ctypes.addressof(attributes)

            self.job = CreateJob(None, None)
            if not self.job:
                failed("no job object")
            limits = EXTENDED_LIMITS()
            # Ends with its last handle; one process; no dialog on a crash.
            limits.BasicLimitInformation.LimitFlags = 0x2000 | 0x8 | 0x400
            limits.BasicLimitInformation.ActiveProcessLimit = 1
            desktop = DWORD(0xFF)  # every restriction of JOBOBJECT_BASIC_UI_RESTRICTIONS
            if not (SetJob(self.job, 9, ctypes.byref(limits), ctypes.sizeof(limits))
                    and SetJob(self.job, 4, ctypes.byref(desktop), ctypes.sizeof(desktop))):
                failed("the job object takes no limits")

            # The program gets nothing of this process's environment.
            windows = ctypes.create_unicode_buffer(32768)
            WindowsDirectory(windows, len(windows))
            # Windows starts no AppContainer without LOCALAPPDATA, and points
            # it to the container's own folder.
            variables = {"LOCALAPPDATA": os.environ.get("LOCALAPPDATA", windows.value), "SystemRoot": windows.value,
                         "windir": windows.value}
            environment = ctypes.create_unicode_buffer("".join(f"{k}={v}\0" for k, v in variables.items()) + "\0")
            line = ctypes.create_unicode_buffer(subprocess.list2cmdline(command))
            started = PROCESS_INFORMATION()
            # Suspended until it is in the job. Detached: it needs no console.
            flags = 0x00000004 | 0x00000008 | 0x00000400 | 0x00080000
            if not CreateProcess(command[0], line, None, None, True, flags, environment, str(folder),
                                 ctypes.byref(startup), ctypes.byref(started)):
                failed("the program did not start in its AppContainer")
            try:
                if not AssignToJob(self.job, started.hProcess):
                    failed("the program cannot be put in its job object")
                if ResumeThread(started.hThread) == 0xFFFFFFFF:
                    failed("the program cannot be let run")
                self.process = started.hProcess
            finally:
                CloseHandle(started.hThread)
                if self.process is None:
                    TerminateProcess(started.hProcess, 1)
                    CloseHandle(started.hProcess)
        except BaseException:
            self.close()
            raise
        finally:
            if attributes is not None:
                DeleteAttributes(attributes)
            for handle in handles:
                CloseHandle(handle)

    def poll(self):
        if self.returncode is None and WaitFor(self.process, 0) == 0:
            code = DWORD()
            ExitCode(self.process, ctypes.byref(code))
            self.returncode = code.value
        return self.returncode

    def wait(self, timeout=None):
        WaitFor(self.process, 0xFFFFFFFF if timeout is None else int(timeout * 1000))
        if self.poll() is None:
            raise subprocess.TimeoutExpired("reb-replay", timeout)
        return self.returncode

    def kill(self):
        TerminateJob(self.job, 1)

    def close(self):
        for handle in (self.process, self.job):
            if handle:
                CloseHandle(handle)
        self.process = self.job = None


class Isolation:
    """A command that is run cut off; `start` gives the running program."""

    def __init__(self, command, data_names, recording, out):
        self.command = command
        program = Path(command[0])
        self.files = (program, [program.with_name(name) for name in data_names])
        self.folders = (recording, out)

    @contextlib.contextmanager
    def start(self, log, folder):
        try:
            with container() as (sid, name), granted(name, *self.files, *self.folders):
                program = Program(self.command, sid, log, folder)
                try:
                    yield program
                finally:
                    if program.poll() is None:
                        program.kill()
                        program.wait(30)
                    program.close()
        except Unavailable as why:
            raise OSError(str(why)) from None


class Owner:
    """The process that asked for the replay."""

    def __init__(self, pid):
        self.handle = OpenProcess(0x00100000, False, pid)  # SYNCHRONIZE

    def gone(self):
        return not self.handle or WaitFor(self.handle, 0) == 0


@contextlib.contextmanager
def locked_shared(path):
    """The shared form of the recorder's lock (compat/windows flock).

    Raises BlockingIOError while the lock is held, and OSError otherwise."""
    import msvcrt

    if is_link(os.lstat(path)):
        raise OSError(0, "it is a link")
    descriptor = os.open(path, os.O_RDONLY | os.O_BINARY)
    try:
        at = OVERLAPPED(OffsetHigh=0x7FFFFFFF)
        # LOCKFILE_FAIL_IMMEDIATELY, without the exclusive flag.
        if not LockFileEx(msvcrt.get_osfhandle(descriptor), 1, 0, 1, 0, ctypes.byref(at)):
            error = ctypes.get_last_error()
            if error in (33, 997):
                raise BlockingIOError(0, "locked")
            raise ctypes.WinError(error)
        yield
    finally:
        os.close(descriptor)


@contextlib.contextmanager
def held_folder(path):
    """Keeps the folder from being moved or replaced while it is open."""
    # Without FILE_SHARE_DELETE; the reparse point itself, and a directory.
    handle = CreateFile(str(path), 0x0001, 3, None, 3, 0x02000000 | 0x00200000, None)
    if handle == INVALID:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        if is_link(os.lstat(path)):
            raise OSError(f"{path} is a link")
        yield Path(path)
    finally:
        CloseHandle(handle)
