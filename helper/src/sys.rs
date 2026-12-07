// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//! The raw system calls and descriptor handling of the helper: the only module that holds `unsafe` code

use std::ffi::{CStr, c_int, c_long};
use std::fs;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::os::unix::net::UnixStream;
use std::sync::atomic::{AtomicBool, Ordering};

pub use libc::{EBADF, ENOSYS, ESRCH};

static CLOSED: AtomicBool = AtomicBool::new(false);
static TAKEN: AtomicBool = AtomicBool::new(false);

/// A pidfd for `pid`; the caller has checked that `pid` is positive and at most `i32::MAX`
pub fn pidfd_open(pid: u32) -> io::Result<OwnedFd> {
    // SAFETY: pidfd_open takes two integers and returns a descriptor or -1, and no memory is passed
    let fd = unsafe { libc::syscall(libc::SYS_pidfd_open, pid as c_long, 0 as c_long) };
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
        libc::syscall(
            libc::SYS_pidfd_send_signal,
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
    if unsafe { libc::close(fd) } < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

/// Names the process, since an exec through `/proc/self/fd/4` leaves the name `4`
pub fn set_process_name(name: &CStr) -> io::Result<()> {
    // SAFETY: PR_SET_NAME reads a NUL-terminated string of which the kernel keeps 15 bytes; `name` is one and outlives the call, and the unused arguments are zeros as prctl(2) asks
    if unsafe {
        libc::prctl(
            libc::PR_SET_NAME,
            name.as_ptr(),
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

/// `CLOCK_MONOTONIC` in nanoseconds
pub fn monotonic_ns() -> io::Result<u64> {
    let mut now = libc::timespec {
        tv_sec: 0,
        tv_nsec: 0,
    };
    // SAFETY: clock_gettime writes one timespec through the pointer, which is `now`, alive and borrowed by nothing else for the call
    if unsafe { libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut now) } < 0 {
        return Err(io::Error::last_os_error());
    }
    let invalid = || io::Error::from(io::ErrorKind::InvalidData);
    let seconds = u64::try_from(now.tv_sec).map_err(|_| invalid())?;
    let nanos = u64::try_from(now.tv_nsec).map_err(|_| invalid())?;
    seconds
        .checked_mul(1_000_000_000)
        .and_then(|ns| ns.checked_add(nanos))
        .ok_or_else(invalid)
}

/// Clock ticks per second, the unit of the start times in `/proc/<pid>/stat`
pub fn clock_ticks() -> io::Result<u32> {
    // SAFETY: sysconf takes one integer and returns a number or -1; no memory is passed
    let ticks = unsafe { libc::sysconf(libc::_SC_CLK_TCK) };
    u32::try_from(ticks).map_err(|_| io::Error::from(io::ErrorKind::Unsupported))
}

/// The effective UID of the process
pub fn effective_uid() -> u32 {
    // SAFETY: geteuid takes no argument, cannot fail and touches no memory
    unsafe { libc::geteuid() }
}
