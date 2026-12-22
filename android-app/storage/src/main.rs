// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

mod fs;

use fuser::{Config, Session, SessionACL};
use std::collections::HashMap;
use std::ffi::CString;
use std::fs::{DirBuilder, File, OpenOptions, metadata};
use std::io::{self, Read, Write};
use std::os::fd::{AsFd, AsRawFd};
use std::os::unix::fs::{DirBuilderExt, MetadataExt, OpenOptionsExt};
use std::path::Path;
use std::process::{Command, Stdio};

const BASE: &str = "/data/adb/isolview";
const TARGET: &str = "/mnt/.new/storage/emulated";
const INIT_NS: &str = "/proc/1/ns/mnt";

fn valid(s: &str) -> bool {
    !s.is_empty()
        && s != "."
        && s != ".."
        && s.len() <= 255
        && s.bytes()
            .all(|b| b.is_ascii_alphanumeric() || b"._-".contains(&b))
}

fn parse(pairs: &str) -> io::Result<HashMap<String, u32>> {
    let mut packages = HashMap::new();
    for pair in pairs.split_whitespace() {
        let (pkg, raw) = pair
            .split_once(':')
            .ok_or_else(|| io::Error::other("invalid package pair"))?;
        let uid = raw.parse::<u32>().map_err(io::Error::other)?;
        if !valid(pkg)
            || !(10000..100000).contains(&uid)
            || packages.insert(pkg.to_owned(), uid).is_some()
        {
            return Err(io::Error::other("invalid or repeated package"));
        }
    }
    if packages.is_empty() {
        return Err(io::Error::other("no packages"));
    }
    Ok(packages)
}

fn worker(name: &str, pairs: &str) -> io::Result<()> {
    // Leave the holder before the new tree is moved. A worker pinning it
    // would prevent last-unmount notification and view retirement.
    let ns = File::open(INIT_NS)?;
    // SAFETY: single-threaded worker, live mount namespace fd, no shared fs context.
    if unsafe { libc::setns(ns.as_raw_fd(), libc::CLONE_NEWNS) } != 0 {
        return Err(io::Error::last_os_error());
    }
    std::env::set_current_dir("/")?;
    let root = Path::new(BASE).join("views").join(name);
    DirBuilder::new()
        .recursive(true)
        .mode(0o700)
        .create(&root)?;
    let owner = File::open(&root)?;
    rustix::fs::flock(&owner, rustix::fs::FlockOperation::NonBlockingLockExclusive)?;
    let media = root.join("emulated");
    DirBuilder::new()
        .recursive(true)
        .mode(0o700)
        .create(&media)?;
    let backend = fs::create(media, parse(pairs)?, name)?;
    let fuse = io::stdin().as_fd().try_clone_to_owned()?;
    let session = Session::from_fd(backend, fuse, SessionACL::All, Config::default())?;
    io::stdout().write_all(b"1")?;
    io::stdout().flush()?;
    session.run()
}

fn start(name: &str, pairs: &str, fuse: File) -> io::Result<()> {
    let log = OpenOptions::new()
        .create(true)
        .append(true)
        .mode(0o600)
        .open(Path::new(BASE).join("storage.log"))?;
    let mut child = Command::new(std::env::current_exe()?)
        .args(["serve", name, pairs])
        .current_dir("/")
        .stdin(fuse)
        .stdout(Stdio::piped())
        .stderr(log)
        .spawn()?;
    let ready = (|| {
        let mut pipe = child
            .stdout
            .take()
            .ok_or_else(|| io::Error::other("missing readiness pipe"))?;
        let mut p = libc::pollfd {
            fd: pipe.as_raw_fd(),
            events: libc::POLLIN,
            revents: 0,
        };
        // SAFETY: valid one-element pollfd array, pipe remains live.
        let rc = unsafe { libc::poll(&mut p, 1, 10000) };
        if rc < 0 {
            return Err(io::Error::last_os_error());
        }
        if rc == 0 {
            return Err(io::Error::new(io::ErrorKind::TimedOut, "FUSE init"));
        }
        let mut b = [0];
        pipe.read_exact(&mut b)?;
        if b != *b"1" {
            return Err(io::Error::other("bad readiness response"));
        }
        Ok(())
    })();
    if ready.is_err() {
        let _ = child.kill();
        let _ = child.wait();
    }
    ready
}

fn attach(name: &str, pairs: &str) -> io::Result<()> {
    parse(pairs)?;
    if metadata("/proc/self/ns/mnt")?.ino() == metadata(INIT_NS)?.ino()
        || rustix::fs::statfs("/mnt/.new")?.f_type == rustix::fs::statfs("/mnt")?.f_type
        || !std::fs::symlink_metadata(TARGET)?.is_dir()
    {
        return Err(io::Error::other(
            "expected staged view in a private namespace",
        ));
    }
    let fuse = OpenOptions::new()
        .read(true)
        .write(true)
        .open("/dev/fuse")?;
    let opts = CString::new(format!(
        "fd={},rootmode=40000,user_id=0,group_id=0,allow_other",
        fuse.as_raw_fd()
    ))
    .map_err(io::Error::other)?;
    let target = CString::new(TARGET).map_err(io::Error::other)?;
    // SAFETY: all strings are NUL-terminated, and the FUSE file stays live through mount.
    if unsafe {
        libc::mount(
            c"/dev/fuse".as_ptr(),
            target.as_ptr(),
            c"fuse".as_ptr(),
            libc::MS_NOSUID | libc::MS_NODEV | libc::MS_NOEXEC | libc::MS_NOATIME,
            opts.as_ptr().cast(),
        )
    } != 0
    {
        return Err(io::Error::last_os_error());
    }
    if let Err(err) = start(name, pairs, fuse) {
        // SAFETY: this is the staged mount just created above.
        if unsafe { libc::umount2(target.as_ptr(), libc::MNT_DETACH) } != 0 {
            eprintln!("detach failed: {}", io::Error::last_os_error());
        }
        return Err(err);
    }
    Ok(())
}

fn main() -> io::Result<()> {
    if !rustix::process::geteuid().is_root() {
        return Err(io::Error::other("root required"));
    }
    let args: Vec<_> = std::env::args().collect();
    match args.as_slice() {
        [_, cmd, name, target, pairs] if cmd == "mount" && target == TARGET && valid(name) => {
            attach(name, pairs)
        }
        [_, cmd, name, pairs] if cmd == "serve" && valid(name) => worker(name, pairs),
        _ => Err(io::Error::other("invalid storage arguments")),
    }
}
