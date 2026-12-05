// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//! The raw system calls and descriptor handling of the helper: the only module that holds `unsafe` code
//!
//! The declarations below are the libc symbols the standard library already links, so no crate is needed; a `libc` dependency would replace them

use std::ffi::{CStr, c_char, c_int, c_long};
use std::fs;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::os::unix::net::UnixStream;
use std::sync::atomic::{AtomicBool, Ordering};

pub const ESRCH: i32 = 3;
pub const EBADF: i32 = 9;
pub const ENOSYS: i32 = 38;

// The same numbers on x86_64 and aarch64
const SYS_PIDFD_SEND_SIGNAL: c_long = 424;
const SYS_PIDFD_OPEN: c_long = 434;
const PR_SET_NAME: c_int = 15;

static CLOSED: AtomicBool = AtomicBool::new(false);
static TAKEN: AtomicBool = AtomicBool::new(false);

unsafe extern "C" {
    fn syscall(number: c_long, ...) -> c_long;
    fn prctl(option: c_int, ...) -> c_int;
    fn close(fd: c_int) -> c_int;
}

/// A pidfd for `pid`; the caller has checked that `pid` is positive and at most `i32::MAX`
pub fn pidfd_open(pid: u32) -> io::Result<OwnedFd> {
    // SAFETY: pidfd_open takes two integers and returns a descriptor or -1, and no memory is passed
    let fd = unsafe { syscall(SYS_PIDFD_OPEN, pid as c_long, 0 as c_long) };
    if fd < 0 {
        return Err(io::Error::last_os_error());
    }
    let fd = c_int::try_from(fd).map_err(|_| io::Error::from(io::ErrorKind::InvalidData))?;
    // SAFETY: the kernel has just returned `fd` as a new descriptor that nothing else owns
    Ok(unsafe { OwnedFd::from_raw_fd(fd) })
}

/// Sends `signal` to the process the pidfd refers to
pub fn pidfd_send_signal(pidfd: &OwnedFd, signal: c_int) -> io::Result<()> {
    // SAFETY: the arguments are the pidfd, the signal number, a null siginfo pointer and no flags; the kernel reads no memory of ours
    let result = unsafe {
        syscall(
            SYS_PIDFD_SEND_SIGNAL,
            pidfd.as_raw_fd() as c_long,
            signal as c_long,
            0 as c_long,
            0 as c_long,
        )
    };
    if result < 0 {
        Err(io::Error::last_os_error())
    } else {
        Ok(())
    }
}

/// Closes a descriptor that no Rust value owns, such as the helper's own file that the start leaves open
///
/// Works once per process: a second call is refused, since by then the number may belong to a descriptor that Rust code owns
pub fn close_inherited(fd: RawFd) -> io::Result<()> {
    if CLOSED.swap(true, Ordering::SeqCst) {
        return Err(io::Error::other(
            "an inherited descriptor was closed already",
        ));
    }
    // SAFETY: close takes only the integer; the caller names a descriptor it never wrapped in an owning type, so nothing closes it twice
    if unsafe { close(fd) } < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

/// Names the process, since an exec through `/proc/self/fd/4` leaves the name `4`
pub fn set_process_name(name: &CStr) -> io::Result<()> {
    // SAFETY: PR_SET_NAME reads a NUL-terminated string of which the kernel keeps 15 bytes; `name` is one and outlives the call, and the unused arguments are zeros as prctl(2) asks
    if unsafe {
        prctl(
            PR_SET_NAME,
            name.as_ptr() as *const c_char,
            0 as c_long,
            0 as c_long,
            0 as c_long,
        )
    } < 0
    {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

/// Takes ownership of the inherited descriptor `fd` as a stream socket, once; anything but a socket is refused
///
/// Works once per process, for the same reason as `close_inherited`
pub fn take_socket(fd: RawFd) -> io::Result<UnixStream> {
    if TAKEN.swap(true, Ordering::SeqCst) {
        return Err(io::Error::other("the socket was taken already"));
    }
    let target = fs::read_link(format!("/proc/self/fd/{fd}"))?;
    if !target.to_string_lossy().starts_with("socket:") {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "the descriptor is not a socket",
        ));
    }
    // SAFETY: the descriptor is open (the link above resolved) and is a socket the parent passed for this use; the start path calls this once and nothing else in the process holds `fd`
    Ok(unsafe { UnixStream::from_raw_fd(fd) })
}
