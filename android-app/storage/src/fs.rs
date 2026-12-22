// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

//! One trusted backing directory per logical view. No symlinks, device nodes or hard links.
mod backing;
mod project;
use fuser::*;
use rustix::fs::{self as at, AtFlags, OFlags, ResolveFlags};
use std::os::fd::AsFd;
use std::{
    collections::HashMap,
    ffi::{OsStr, OsString},
    fs::{File, Metadata},
    io,
    os::unix::{
        ffi::OsStrExt,
        fs::{FileExt, MetadataExt},
    },
    path::{Path, PathBuf},
    sync::Mutex,
    time::{Duration, SystemTime},
};

type Result<T> = std::result::Result<T, Errno>;
const TTL: Duration = Duration::ZERO;
const ROOT: INodeNo = INodeNo(1);

const FACES: [&str; 3] = ["data", "obb", "media"];

const DEFAULTS: &[&str] = &[
    "Alarms",
    "Audiobooks",
    "DCIM",
    "Documents",
    "Download",
    "Movies",
    "Music",
    "Notifications",
    "Pictures",
    "Podcasts",
    "Recordings",
    "Ringtones",
];
const CREATOR: &str = "user.isolview.creator";
fn is_default(name: &OsStr) -> bool {
    DEFAULTS
        .iter()
        .any(|n| name.as_bytes().eq_ignore_ascii_case(n.as_bytes()))
}

fn provider_uid(list: &str) -> io::Result<u32> {
    for package in [
        "com.google.android.providers.media.module",
        "com.android.providers.media.module",
        "com.android.providers.media",
    ] {
        for line in list.lines() {
            let mut fields = line.split_whitespace();
            if fields.next() == Some(package) {
                if let Some(uid) = fields
                    .next()
                    .and_then(|s| s.parse().ok())
                    .filter(|u| (10000..100000).contains(u))
                {
                    return Ok(uid);
                }
                return Err(io::Error::other("invalid MediaProvider UID"));
            }
        }
    }
    Err(io::Error::other("MediaProvider missing in packages.list"))
}

fn record_creator(file: &File, uid: u32) -> Result<()> {
    at::fsetxattr(file, CREATOR, &uid.to_le_bytes(), at::XattrFlags::CREATE)
        .map_err(io::Error::from)?;
    Ok(())
}
fn creator(file: &File, fallback: u32) -> Result<u32> {
    let mut bytes = [0; 4];
    match at::fgetxattr(file, CREATOR, &mut bytes[..]) {
        Ok(4) => Ok(u32::from_le_bytes(bytes)),
        Ok(_) => Err(Errno::EIO),
        Err(rustix::io::Errno::NODATA) => Ok(fallback),
        Err(e) => Err(io::Error::from(e).into()),
    }
}

struct Node {
    restrict_write: bool,
    path: PathBuf,
    refs: u64,
    generation: Generation,
}
struct Handle {
    file: File,
    uid: u32,
    ino: INodeNo,
    location: Location,
}
struct State {
    backing: HashMap<PathBuf, File>,
    native_casefold: bool,
    provider: u32,
    root: File,
    packages: HashMap<String, u32>,
    nodes: HashMap<INodeNo, Node>,
    handles: HashMap<FileHandle, Handle>,
    next: u64,
}
struct Storage(Mutex<State>);

fn check(ok: bool, err: Errno) -> Result<()> {
    if ok { Ok(()) } else { Err(err) }
}
fn valid(name: &OsStr) -> bool {
    !name.is_empty()
        && name != "."
        && name != ".."
        && !name.as_bytes().contains(&b'/')
        && !name.as_bytes().contains(&0)
}
fn open(root: &File, p: &Path, flags: OFlags) -> io::Result<File> {
    let path = if p.as_os_str().is_empty() {
        Path::new(".")
    } else {
        p
    };
    let mode = if flags.contains(OFlags::CREATE) {
        at::Mode::from_raw_mode(0o600)
    } else {
        at::Mode::empty()
    };
    Ok(at::openat2(
        root,
        path,
        flags | OFlags::CLOEXEC,
        mode,
        ResolveFlags::BENEATH | ResolveFlags::NO_SYMLINKS | ResolveFlags::NO_XDEV,
    )?
    .into())
}
fn directory(root: &File, p: &Path) -> io::Result<File> {
    open(root, p, OFlags::RDONLY | OFlags::DIRECTORY)
}

// Linux UAPI FS_CASEFOLD_FL is not named by rustix 1.1.6.
const CASEFOLD: at::IFlags = at::IFlags::from_bits_retain(0x4000_0000);

fn prepare_casefold(user: &File) -> io::Result<bool> {
    if at::fstatfs(user)?.f_type as u32 != libc::F2FS_SUPER_MAGIC as u32 {
        return Ok(false);
    }
    let flags = at::ioctl_getflags(user)?;
    if flags.contains(CASEFOLD) {
        return Ok(true);
    }
    // F2FS permits the transition only on an empty directory. Existing
    // populated views retain their old resolver until migrated offline.
    if !entries(user)?.is_empty() {
        return Ok(false);
    }
    at::ioctl_setflags(user, flags | CASEFOLD)?;
    if !at::ioctl_getflags(user)?.contains(CASEFOLD) {
        return Err(io::Error::other("F2FS casefold flag was not retained"));
    }
    Ok(true)
}

// Let F2FS decide equality. The spelling used by the permission checks must
// come from the directory entry, not the request or the dentry cache.
fn native_name(dir: &File, requested: &OsStr) -> io::Result<OsString> {
    let pinned = match open(dir, Path::new(requested), OFlags::PATH) {
        Ok(file) => file,
        Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(requested.to_owned()),
        Err(e) => return Err(e),
    };
    let meta = pinned.metadata()?;
    if !meta.is_dir() && (!meta.is_file() || meta.nlink() != 1) {
        return Err(io::Error::from_raw_os_error(libc::EACCES));
    }
    for entry in at::Dir::read_from(dir)? {
        let entry = entry?;
        if entry.ino() == meta.ino() {
            let name = OsStr::from_bytes(entry.file_name().to_bytes());
            if valid(name) {
                return Ok(name.to_owned());
            }
        }
    }
    Err(io::Error::from_raw_os_error(libc::ESTALE))
}

fn ensure(dir: &File, n: &str, native: bool) -> io::Result<File> {
    if !valid(n.as_ref()) {
        return Err(io::Error::from(io::ErrorKind::InvalidInput));
    }
    match at::mkdirat(dir, n, at::Mode::from_raw_mode(0o700)) {
        Ok(()) | Err(rustix::io::Errno::EXIST) => {}
        Err(e) => return Err(e.into()),
    }
    let child = directory(dir, Path::new(n))?;
    if native
        && (native_name(dir, n.as_ref())? != n || !at::ioctl_getflags(&child)?.contains(CASEFOLD))
    {
        return Err(io::Error::other(format!(
            "casefold conflict or missing inheritance: {n}"
        )));
    }
    Ok(child)
}
pub fn create(
    root: PathBuf,
    packages: HashMap<String, u32>,
    view: &str,
) -> io::Result<impl Filesystem> {
    let provider = provider_uid(&std::fs::read_to_string("/data/system/packages.list")?)?;
    let mut state = State::prepare(root, packages, provider)?;
    backing::prepare(&mut state)?;
    project::prepare(&state, view)?;
    Ok(Storage(Mutex::new(state)))
}

impl State {
    fn prepare(root: PathBuf, packages: HashMap<String, u32>, provider: u32) -> io::Result<Self> {
        let root: File = at::open(
            root,
            OFlags::DIRECTORY | OFlags::NOFOLLOW | OFlags::CLOEXEC | OFlags::RDONLY,
            at::Mode::empty(),
        )?
        .into();
        let user = ensure(&root, "0", false)?;
        let native_casefold = prepare_casefold(&user)?;
        for n in DEFAULTS {
            ensure(&user, n, native_casefold)?;
        }
        let android = ensure(&user, "Android", native_casefold)?;
        for n in FACES {
            let face = ensure(&android, n, native_casefold)?;
            if n == "data" {
                for pkg in packages.keys() {
                    ensure(&face, pkg, native_casefold)?;
                }
            }
        }
        Ok(State {
            backing: HashMap::new(),
            native_casefold,
            provider,
            root,
            packages,
            nodes: HashMap::from([(
                ROOT,
                Node {
                    restrict_write: false,
                    path: PathBuf::new(),
                    refs: 1,
                    generation: Generation(1),
                },
            )]),
            handles: HashMap::new(),
            next: 2,
        })
    }
}

fn entries(dir: &File) -> io::Result<Vec<OsString>> {
    let mut names = Vec::new();
    for entry in at::Dir::read_from(dir)? {
        let entry = entry?;
        let name = OsStr::from_bytes(entry.file_name().to_bytes());
        if valid(name) {
            names.push(name.to_owned());
        }
    }
    names.sort_unstable();
    Ok(names)
}

fn kind(m: &Metadata) -> FileType {
    if m.is_dir() {
        FileType::Directory
    } else {
        FileType::RegularFile
    }
}
// Fold only comparison keys. Never use a folded string as a backing path.
#[cfg(target_os = "android")]
fn folded(s: &str) -> Result<Vec<u16>> {
    use std::ffi::c_void;
    #[link(name = "icu")]
    unsafe extern "C" {
        fn u_hasBinaryProperty(c: i32, property: i32) -> i8;
        fn u_strFoldCase(
            dst: *mut u16,
            cap: i32,
            src: *const u16,
            len: i32,
            options: u32,
            error: *mut i32,
        ) -> i32;
        fn unorm2_getNFDInstance(error: *mut i32) -> *const c_void;
        fn unorm2_normalize(
            nfd: *const c_void,
            src: *const u16,
            len: i32,
            dst: *mut u16,
            cap: i32,
            error: *mut i32,
        ) -> i32;
    }
    const DEFAULT_IGNORABLE_CODE_POINT: i32 = 5;
    let mut src = Vec::with_capacity(s.len());
    for c in s.chars() {
        // SAFETY: c is a valid Unicode scalar, and the property is defined by ICU.
        if unsafe { u_hasBinaryProperty(c as i32, DEFAULT_IGNORABLE_CODE_POINT) } == 0 {
            src.extend_from_slice(c.encode_utf16(&mut [0; 2]));
        }
    }
    if src.is_empty() {
        return Ok(src);
    }
    // Each input is one NAME_MAX byte component. Fail closed on ICU overflow.
    let mut dst = vec![0u16; 1024];
    let mut error = 0;
    // SAFETY: valid out parameter; the immutable singleton is owned by ICU.
    let nfd = unsafe { unorm2_getNFDInstance(&mut error) };
    check(error <= 0 && !nfd.is_null(), Errno::EIO)?;
    for fold in [false, true, false] {
        let len = i32::try_from(src.len()).map_err(|_| Errno::ENAMETOOLONG)?;
        let cap = dst.len() as i32;
        error = 0;
        // SAFETY: disjoint UTF-16 buffers of the indicated lengths, live singleton and error slot.
        let written = unsafe {
            if fold {
                u_strFoldCase(dst.as_mut_ptr(), cap, src.as_ptr(), len, 0, &mut error)
            } else {
                unorm2_normalize(nfd, src.as_ptr(), len, dst.as_mut_ptr(), cap, &mut error)
            }
        };
        check(error <= 0 && (0..=cap).contains(&written), Errno::EIO)?;
        dst.truncate(written as usize);
        std::mem::swap(&mut src, &mut dst);
        dst.resize(1024, 0);
    }
    Ok(src)
}

// Development hosts lack Android's public libicu ABI.
#[cfg(not(target_os = "android"))]
fn folded(s: &str) -> Result<Vec<u16>> {
    Ok(s.chars()
        .filter(|c| !matches!(c, '\u{200b}'..='\u{200f}' | '\u{2060}' | '\u{feff}'))
        .flat_map(char::to_lowercase)
        .collect::<String>()
        .encode_utf16()
        .collect())
}

fn resolve_name(names: Vec<OsString>, requested: &OsStr) -> Result<OsString> {
    if names.iter().any(|n| n == requested) {
        return Ok(requested.to_owned());
    }
    let mut found = None;
    let mut key = None;
    for actual in names {
        let matches = match (requested.to_str(), actual.to_str()) {
            (Some(a), Some(b)) if !a.is_ascii() || !b.is_ascii() => {
                if key.is_none() {
                    key = Some(folded(a)?);
                }
                key.as_ref() == Some(&folded(b)?)
            }
            _ => requested.as_bytes().eq_ignore_ascii_case(actual.as_bytes()),
        };
        if matches {
            check(found.is_none(), Errno::ENOENT)?;
            found = Some(actual);
        }
    }
    Ok(found.unwrap_or_else(|| requested.to_owned()))
}

const MEDIA_RW: u32 = 1023;
const EXT_DATA_RW: u32 = 1078;
const EXT_OBB_RW: u32 = 1079;

#[derive(Clone, Copy, Debug, PartialEq)]
enum Location {
    EmulatedRoot,
    UserRoot,
    Android,
    PrivateParent(u32),
    MediaParent,
    DefaultPublic(u32),
    CustomPublic(u32),
    PublicChild(u32),
    Package(u32, u32),
}
impl Location {
    fn owner(self) -> (u32, u32) {
        match self {
            Self::PrivateParent(group) => (MEDIA_RW, group),
            Self::EmulatedRoot | Self::UserRoot | Self::Android | Self::MediaParent => {
                (MEDIA_RW, MEDIA_RW)
            }
            Self::DefaultPublic(uid) | Self::CustomPublic(uid) | Self::PublicChild(uid) => {
                (uid, MEDIA_RW)
            }
            Self::Package(uid, group) => (uid, group),
        }
    }
}

fn attr(i: INodeNo, location: Location, m: Metadata) -> Result<FileAttr> {
    let (uid, gid) = location.owner();
    let perm = if !m.is_dir() {
        0o660
    } else if i == ROOT {
        0o550
    } else if matches!(
        location,
        Location::Android | Location::PrivateParent(_) | Location::MediaParent
    ) {
        0o2771
    } else {
        0o2770
    };
    let ctime =
        SystemTime::UNIX_EPOCH + Duration::new(m.ctime().max(0) as u64, m.ctime_nsec() as u32);
    Ok(FileAttr {
        ino: i,
        size: m.len(),
        blocks: m.blocks(),
        atime: m.accessed()?,
        mtime: m.modified()?,
        ctime,
        crtime: SystemTime::UNIX_EPOCH,
        kind: kind(&m),
        perm,
        nlink: m.nlink() as u32,
        uid,
        gid,
        rdev: 0,
        blksize: m.blksize() as u32,
        flags: 0,
    })
}
fn flags(f: OpenFlags) -> Result<OFlags> {
    let mut of = match f.0 & libc::O_ACCMODE {
        libc::O_RDONLY => OFlags::RDONLY,
        // Writeback can require a read to fill a partially written page.
        libc::O_WRONLY => OFlags::RDWR,
        libc::O_RDWR => OFlags::RDWR,
        _ => return Err(Errno::EINVAL),
    };
    if f.0 & libc::O_TRUNC != 0 {
        of |= OFlags::TRUNC;
    }
    Ok(of)
}
#[derive(Clone, Copy)]
enum DirOp {
    Access(AccessFlags),
    List,
    ChangeEntries,
}

impl State {
    fn id(&mut self) -> Result<u64> {
        let n = self.next;
        self.next = n.checked_add(1).ok_or(Errno::EOVERFLOW)?;
        Ok(n)
    }
    // Always classify the resolved backing name, including for directory listing.
    fn location(&self, p: &Path) -> Result<Location> {
        let mut parts = p.iter();
        let Some(user) = parts.next() else {
            return Ok(Location::EmulatedRoot);
        };
        check(user == "0", Errno::ENOENT)?;
        let Some(top) = parts.next() else {
            return Ok(Location::UserRoot);
        };
        if top != "Android" {
            return Ok(if parts.next().is_some() {
                Location::PublicChild(self.provider)
            } else if is_default(top) {
                Location::DefaultPublic(self.provider)
            } else {
                Location::CustomPublic(self.provider)
            });
        }
        let Some(face) = parts.next() else {
            return Ok(Location::Android);
        };
        let group = match face.to_str() {
            Some("data") => EXT_DATA_RW,
            Some("obb") => EXT_OBB_RW,
            Some("media") => MEDIA_RW,
            _ => return Err(Errno::ENOENT),
        };
        let Some(pkg) = parts.next() else {
            return Ok(if group == MEDIA_RW {
                Location::MediaParent
            } else {
                Location::PrivateParent(group)
            });
        };
        if let Some(owner) = pkg.to_str().and_then(|s| self.packages.get(s)) {
            return Ok(Location::Package(*owner, group));
        }
        check(group == MEDIA_RW, Errno::ENOENT)?;
        // Never publish old package trees when their owner leaves the view.
        // Only ordinary entries created under media carry a creator attribute.
        let top = Path::new("0/Android/media").join(pkg);
        match open(&self.root, &top, OFlags::RDONLY | OFlags::NONBLOCK) {
            Ok(file) => check(creator(&file, u32::MAX)? != u32::MAX, Errno::ENOENT)?,
            Err(e) if e.kind() == io::ErrorKind::NotFound => (),
            Err(e) => return Err(e.into()),
        }
        Ok(Location::PublicChild(self.provider))
    }

    fn authorize(&self, uid: u32, p: &Path, write: bool) -> Result<()> {
        check(
            uid == 0 || self.packages.values().any(|id| *id == uid),
            Errno::EACCES,
        )?;
        match self.location(p)? {
            Location::Package(owner, _) => check(uid == 0 || uid == owner, Errno::ENOENT),
            Location::EmulatedRoot
            | Location::UserRoot
            | Location::Android
            | Location::PrivateParent(_)
            | Location::MediaParent => check(!write, Errno::EACCES),
            Location::CustomPublic(_) => check(!write, Errno::EACCES),
            Location::DefaultPublic(_) | Location::PublicChild(_) => Ok(()),
        }
    }
    fn ownership(&self, p: &Path) -> Result<Location> {
        match self.location(p)? {
            Location::PublicChild(default) => {
                let file = open(&self.root, p, OFlags::RDONLY | OFlags::NONBLOCK)?;
                Ok(Location::PublicChild(creator(&file, default)?))
            }
            other => Ok(other),
        }
    }
    fn path(&self, uid: u32, i: INodeNo, w: bool) -> Result<PathBuf> {
        let node = self.nodes.get(&i).ok_or(Errno::ESTALE)?;
        check(!w || !node.restrict_write, Errno::EACCES)?;
        let p = &node.path;
        self.authorize(uid, p, w)?;
        Ok(p.clone())
    }
    // Search, listing and modifying entries are distinct from mutating
    // the parent inode. In particular traversal must work for private paths.
    fn dir_op(&self, uid: u32, i: INodeNo, op: DirOp) -> Result<PathBuf> {
        let p = self.path(uid, i, false)?;
        let (read, write) = match op {
            DirOp::Access(mask) => (
                mask.contains(AccessFlags::R_OK),
                mask.contains(AccessFlags::W_OK),
            ),
            DirOp::List => (true, false),
            DirOp::ChangeEntries => (false, true),
        };
        match self.location(&p)? {
            // Apps can traverse the volume root to reach their user directory.
            // MediaProvider distinguishes ACCESS from opening the user list.
            Location::EmulatedRoot if uid != 0 => match op {
                DirOp::Access(_) => check(!read && !write, Errno::EPERM)?,
                DirOp::List => return Err(Errno::ENOENT),
                DirOp::ChangeEntries => return Err(Errno::EACCES),
            },
            Location::PrivateParent(_) => check(uid == 0 || !(read || write), Errno::EACCES)?,
            Location::MediaParent => (),
            _ if write => return self.path(uid, i, true),
            _ => (),
        }
        Ok(p)
    }
    fn child(
        &self,
        u: u32,
        i: INodeNo,
        name: &OsStr,
        w: bool,
    ) -> Result<(File, OsString, PathBuf)> {
        check(valid(name), Errno::EINVAL)?;
        let p = if w {
            self.dir_op(u, i, DirOp::ChangeEntries)?
        } else {
            self.path(u, i, false)?
        };
        // Never let a userspace rename inject a public inode into backing.
        check(!self.backing.contains_key(&p), Errno::EXDEV)?;
        let d = directory(&self.root, &p)?;
        let n = if self.native_casefold && i != ROOT {
            check(
                at::ioctl_getflags(&d)
                    .map_err(io::Error::from)?
                    .contains(CASEFOLD),
                Errno::EIO,
            )?;
            native_name(&d, name)?
        } else {
            resolve_name(entries(&d)?, name)?
        };
        let path = p.join(&n);
        self.authorize(u, &path, w)?;
        Ok((d, n, path))
    }
    // FUSE ACCESS receives a node id, not the original spelling. A non-default
    // spelling of a standard top-level directory can only reduce write rights.
    fn lookup(&mut self, u: u32, i: INodeNo, n: &OsStr) -> Result<(FileAttr, Generation)> {
        let (_, _, p) = self.child(u, i, n, false)?;
        let restricted = matches!(self.location(&p)?, Location::DefaultPublic(_)) && !is_default(n);
        self.entry_for(p, restricted)
    }
    fn entry(&mut self, p: PathBuf) -> Result<(FileAttr, Generation)> {
        self.entry_for(p, false)
    }
    fn entry_for(&mut self, p: PathBuf, restrict_write: bool) -> Result<(FileAttr, Generation)> {
        let m = open(&self.root, &p, OFlags::PATH)?.metadata()?;
        check(m.is_file() || m.is_dir(), Errno::EACCES)?;
        const RESTRICTED: u64 = 1 << 63;
        check(m.ino() > ROOT.0 && m.ino() < RESTRICTED, Errno::EIO)?;
        let i = INodeNo(if restrict_write {
            m.ino() | RESTRICTED
        } else {
            m.ino()
        });
        let a = attr(i, self.ownership(&p)?, m)?;
        let generation = if let Some(node) = self.nodes.get_mut(&i) {
            check(node.path == p, Errno::ESTALE)?;
            node.refs = node.refs.checked_add(1).ok_or(Errno::EOVERFLOW)?;
            node.generation
        } else {
            let generation = Generation(self.id()?);
            self.nodes.insert(
                i,
                Node {
                    restrict_write,
                    path: p,
                    refs: 1,
                    generation,
                },
            );
            generation
        };
        Ok((a, generation))
    }
    fn save(&mut self, uid: u32, ino: INodeNo, file: File) -> Result<FileHandle> {
        let h = FileHandle(self.id()?);
        let location = self.ownership(&self.path(uid, ino, false)?)?;
        self.handles.insert(
            h,
            Handle {
                file,
                uid,
                ino,
                location,
            },
        );
        Ok(h)
    }
    fn file(&self, u: u32, i: INodeNo, h: FileHandle) -> Result<&File> {
        let x = self.handles.get(&h).ok_or(Errno::EBADF)?;
        check(x.ino == i && x.uid == u, Errno::EACCES)?;
        Ok(&x.file)
    }
    fn request_mkdir(&mut self, u: u32, i: INodeNo, n: &OsStr) -> Result<(FileAttr, Generation)> {
        self.dir_op(u, i, DirOp::ChangeEntries)?;
        self.make_dir(u, i, n)
    }

    fn make_dir(&mut self, u: u32, i: INodeNo, n: &OsStr) -> Result<(FileAttr, Generation)> {
        let parent = self.path(u, i, false)?;
        let (d, name, p) = if parent == Path::new("0/Android/obb") {
            // Creating an OBB root requires provisioning, not ordinary app mkdir.
            check(valid(n), Errno::EINVAL)?;
            let pkg = n.to_str().ok_or(Errno::ENOENT)?;
            let owner = self.packages.get(pkg).ok_or(Errno::ENOENT)?;
            check(*owner == u || u == 0, Errno::ENOENT)?;
            (
                directory(&self.root, &parent)?,
                n.to_owned(),
                parent.join(n),
            )
        } else {
            self.child(u, i, n, true)?
        };
        if parent == Path::new("0/Android/media")
            && matches!(self.location(&p)?, Location::Package(..))
        {
            check(name == n, Errno::ENOENT)?;
        }
        let public = matches!(self.location(&p)?, Location::PublicChild(_));
        at::mkdirat(&d, &name, at::Mode::from_raw_mode(0o700)).map_err(io::Error::from)?;
        let result = (|| {
            if public {
                record_creator(&directory(&d, Path::new(&name))?, u)?;
            } else if parent == Path::new("0/Android/media")
                && let Some(data) = self.backing.get(&Path::new("0/Android/data").join(&name))
            {
                project::media(&directory(&d, Path::new(&name))?, data)?;
            }
            self.entry(p)
        })();
        if result.is_err()
            && let Err(e) = at::unlinkat(&d, &name, AtFlags::REMOVEDIR)
        {
            eprintln!("rollback new directory: {e}");
        }
        result
    }

    fn remove(&mut self, u: u32, i: INodeNo, n: &OsStr, flags: AtFlags) -> Result<()> {
        let (d, name, p) = self.child(u, i, n, true)?;
        at::unlinkat(d, name, flags).map_err(io::Error::from)?;
        self.nodes.retain(|_, node| node.path != p);
        Ok(())
    }
}
impl Storage {
    fn run<T>(&self, r: &Request, f: impl FnOnce(&mut State, u32) -> Result<T>) -> Result<T> {
        let u = r.uid().ok_or(Errno::EACCES)?;
        let mut s = self.0.lock().map_err(|_| Errno::EIO)?;
        s.authorize(u, Path::new(""), false)?;
        f(&mut s, u)
    }
}
impl Filesystem for Storage {
    fn init(&mut self, _: &Request, config: &mut KernelConfig) -> io::Result<()> {
        config
            .add_capabilities(InitFlags::FUSE_WRITEBACK_CACHE | InitFlags::FUSE_ATOMIC_O_TRUNC)
            .map_err(|flags| {
                io::Error::other(format!("required FUSE capabilities unavailable: {flags:?}"))
            })
    }
    fn lookup(&self, r: &Request, i: INodeNo, n: &OsStr, q: ReplyEntry) {
        match self.run(r, |s, u| {
            let (a, generation) = s.lookup(u, i, n)?;
            let node = s.nodes.get(&a.ino).ok_or(Errno::ESTALE)?;
            let fd = s.backing.get(&node.path).map(File::try_clone).transpose()?;
            if let Some(dir) = &fd {
                check(dir.metadata()?.ino() == a.ino.0, Errno::ESTALE)?;
            }
            Ok((a, generation, fd))
        }) {
            Ok((a, generation, Some(dir))) => {
                q.entry_android_backing(&TTL, &a, generation, dir.as_fd())
            }
            Ok((a, generation, None)) => q.entry(&TTL, &a, generation),
            Err(err) => q.error(err),
        }
    }
    fn forget(&self, _: &Request, i: INodeNo, n: u64) {
        if i != ROOT
            && let Ok(mut s) = self.0.lock()
            && let Some(node) = s.nodes.get_mut(&i)
        {
            node.refs = node.refs.saturating_sub(n);
            if node.refs == 0 {
                s.nodes.remove(&i);
            }
        }
    }
    fn getattr(&self, r: &Request, i: INodeNo, h: Option<FileHandle>, q: ReplyAttr) {
        match self.run(r, |s, u| {
            if let Some(h) = h.filter(|h| h.0 != 0) {
                let file = s.file(u, i, h)?;
                let location = if let Some(node) = s.nodes.get(&i) {
                    s.authorize(u, &node.path, false)?;
                    s.ownership(&node.path)?
                } else {
                    s.handles.get(&h).ok_or(Errno::EBADF)?.location
                };
                return attr(i, location, file.metadata()?);
            }
            let p = s.path(u, i, false)?;
            let meta = open(&s.root, &p, OFlags::PATH)?.metadata()?;
            let ino = if i == ROOT { ROOT } else { INodeNo(meta.ino()) };
            attr(ino, s.ownership(&p)?, meta)
        }) {
            Ok(a) => q.attr(&TTL, &a),
            Err(err) => q.error(err),
        }
    }
    fn setattr(
        &self,
        r: &Request,
        i: INodeNo,
        mode: Option<u32>,
        uid: Option<u32>,
        gid: Option<u32>,
        size: Option<u64>,
        atime: Option<TimeOrNow>,
        mtime: Option<TimeOrNow>,
        _: Option<SystemTime>,
        h: Option<FileHandle>,
        _: Option<SystemTime>,
        _: Option<SystemTime>,
        _: Option<SystemTime>,
        _: Option<BsdFileFlags>,
        _: bool,
        q: ReplyAttr,
    ) {
        match self.run(r, |s, u| {
            check(
                mode.is_none() && uid.is_none() && gid.is_none(),
                Errno::EPERM,
            )?;
            let p = s.path(u, i, true)?;
            let f = if let Some(h) = h {
                s.file(u, i, h)?.try_clone()?
            } else {
                open(
                    &s.root,
                    &p,
                    if size.is_some() {
                        OFlags::WRONLY
                    } else {
                        OFlags::RDONLY
                    },
                )?
            };
            if let Some(size) = size {
                f.set_len(size)?;
            }
            let time = |t| match t {
                TimeOrNow::SpecificTime(t) => t,
                TimeOrNow::Now => SystemTime::now(),
            };
            let mut times = std::fs::FileTimes::new();
            if let Some(t) = atime {
                times = times.set_accessed(time(t));
            }
            if let Some(t) = mtime {
                times = times.set_modified(time(t));
            }
            if atime.is_some() || mtime.is_some() {
                f.set_times(times)?;
            }
            attr(i, s.ownership(&p)?, f.metadata()?)
        }) {
            Ok(a) => q.attr(&TTL, &a),
            Err(err) => q.error(err),
        }
    }
    fn access(&self, r: &Request, i: INodeNo, m: AccessFlags, q: ReplyEmpty) {
        match self.run(r, |s, u| {
            let p = s.dir_op(u, i, DirOp::Access(m))?;
            if m.contains(AccessFlags::X_OK) {
                check(
                    open(&s.root, &p, OFlags::PATH)?.metadata()?.is_dir(),
                    Errno::EACCES,
                )?;
            }
            Ok(())
        }) {
            Ok(()) => q.ok(),
            Err(err) => q.error(err),
        }
    }
    fn mkdir(
        &self,
        r: &Request,
        i: INodeNo,
        n: &OsStr,
        _: u32,
        _: u32,
        _: Owner,
        _: &[SecurityContext<'_>],
        q: ReplyEntry,
    ) {
        match self.run(r, |s, u| s.request_mkdir(u, i, n)) {
            Ok((a, generation)) => q.entry(&TTL, &a, generation),
            Err(err) => q.error(err),
        }
    }
    fn unlink(&self, r: &Request, i: INodeNo, n: &OsStr, q: ReplyEmpty) {
        match self.run(r, |s, u| s.remove(u, i, n, AtFlags::empty())) {
            Ok(()) => q.ok(),
            Err(err) => q.error(err),
        }
    }
    fn rmdir(&self, r: &Request, i: INodeNo, n: &OsStr, q: ReplyEmpty) {
        match self.run(r, |s, u| s.remove(u, i, n, AtFlags::REMOVEDIR)) {
            Ok(()) => q.ok(),
            Err(err) => q.error(err),
        }
    }
    fn rename(
        &self,
        r: &Request,
        i: INodeNo,
        n: &OsStr,
        j: INodeNo,
        m: &OsStr,
        f: RenameFlags,
        _: Option<Owner>,
        q: ReplyEmpty,
    ) {
        match self.run(r, |s, u| {
            let (d, src, p) = s.child(u, i, n, true)?;
            let (e, mut dst, mut target) = s.child(u, j, m, true)?;
            // Keep ownership boundaries stable when moving files. A package
            // root itself cannot be renamed or replaced via its public parent.
            for path in [&p, &target] {
                if path.parent() == Some(Path::new("0/Android/media")) {
                    check(
                        matches!(s.location(path)?, Location::PublicChild(_)),
                        Errno::EACCES,
                    )?;
                }
            }
            if target.parent() == Some(Path::new("0/Android/media")) {
                check(
                    matches!(s.location(&p)?, Location::PublicChild(_)),
                    Errno::EXDEV,
                )?;
            }
            let same_entry = p == target;
            if same_entry {
                dst = m.to_owned();
                target.set_file_name(m);
            }
            check(f.bits() <= 1, Errno::EINVAL)?;
            at::renameat_with(
                d,
                src,
                &e,
                &dst,
                at::RenameFlags::from_bits_retain(f.bits()),
            )
            .map_err(io::Error::from)?;
            if same_entry && s.native_casefold {
                // A same-inode rename can succeed without changing spelling.
                target.set_file_name(native_name(&e, &dst)?);
            }
            if p != target {
                s.nodes.retain(|_, node| !node.path.starts_with(&target));
                for node in s.nodes.values_mut() {
                    if let Ok(rest) = node.path.strip_prefix(&p) {
                        node.path = if rest.as_os_str().is_empty() {
                            target.clone()
                        } else {
                            target.join(rest)
                        };
                    }
                }
            }
            Ok(())
        }) {
            Ok(()) => q.ok(),
            Err(err) => q.error(err),
        }
    }
    fn open(&self, r: &Request, i: INodeNo, f: OpenFlags, _: bool, q: ReplyOpen) {
        match self.run(r, |s, u| {
            let p = s.path(u, i, f.0 & (libc::O_ACCMODE | libc::O_TRUNC) != 0)?;
            let file = open(&s.root, &p, flags(f)?)?;
            check(file.metadata()?.is_file(), Errno::EISDIR)?;
            s.save(u, i, file)
        }) {
            Ok(h) => q.opened(h, FopenFlags::empty()),
            Err(err) => q.error(err),
        }
    }
    fn create(
        &self,
        r: &Request,
        i: INodeNo,
        n: &OsStr,
        _: u32,
        _: u32,
        f: i32,
        _: bool,
        _: Owner,
        _: &[SecurityContext<'_>],
        q: ReplyCreate,
    ) {
        match self.run(r, |s, u| {
            let (d, name, p) = s.child(u, i, n, true)?;
            if p.parent() == Some(Path::new("0/Android/media")) {
                check(
                    matches!(s.location(&p)?, Location::PublicChild(_)),
                    Errno::EACCES,
                )?;
            }
            let public = matches!(s.location(&p)?, Location::PublicChild(_));
            let file = open(
                &s.root,
                &p,
                flags(OpenFlags(f))? | OFlags::CREATE | OFlags::EXCL,
            )?;
            if public && let Err(err) = record_creator(&file, u) {
                if let Err(e) = at::unlinkat(&d, &name, AtFlags::empty()) {
                    eprintln!("rollback new file: {e}");
                }
                return Err(err);
            }
            let (a, generation) = s.entry(p)?;
            Ok((a, generation, s.save(u, a.ino, file)?))
        }) {
            Ok((a, generation, h)) => q.created(&TTL, &a, generation, h, FopenFlags::empty()),
            Err(err) => q.error(err),
        }
    }
    fn release(
        &self,
        _: &Request,
        _: INodeNo,
        h: FileHandle,
        _: OpenFlags,
        _: Option<LockOwner>,
        _: bool,
        q: ReplyEmpty,
    ) {
        match self.0.lock() {
            Ok(mut s) => {
                s.handles.remove(&h);
                q.ok()
            }
            Err(_) => q.error(Errno::EIO),
        }
    }
    fn read(
        &self,
        r: &Request,
        i: INodeNo,
        h: FileHandle,
        off: u64,
        size: u32,
        _: OpenFlags,
        _: Option<LockOwner>,
        q: ReplyData,
    ) {
        match self.run(r, |s, u| {
            let mut buf = vec![0; size as usize];
            let len = s.file(u, i, h)?.read_at(&mut buf, off)?;
            buf.truncate(len);
            Ok(buf)
        }) {
            Ok(buf) => q.data(&buf),
            Err(err) => q.error(err),
        }
    }
    fn write(
        &self,
        r: &Request,
        i: INodeNo,
        h: FileHandle,
        off: u64,
        data: &[u8],
        flags: WriteFlags,
        _: OpenFlags,
        _: Option<LockOwner>,
        q: ReplyWrite,
    ) {
        // Delayed dirty pages carry kernel credentials. Only use the live
        // handle originally authorized for this inode, never reopen a path.
        match self.run(r, |s, u| {
            let file = if flags.contains(WriteFlags::FUSE_WRITE_CACHE) && u == 0 {
                let pinned = s.handles.get(&h).ok_or(Errno::EBADF)?;
                check(pinned.ino == i, Errno::EBADF)?;
                &pinned.file
            } else {
                s.file(u, i, h)?
            };
            Ok(file.write_at(data, off)? as u32)
        }) {
            Ok(n) => q.written(n),
            Err(err) => q.error(err),
        }
    }
    fn fsync(&self, r: &Request, i: INodeNo, h: FileHandle, data: bool, q: ReplyEmpty) {
        match self.run(r, |s, u| {
            let f = s.file(u, i, h)?;
            if data {
                f.sync_data()?
            } else {
                f.sync_all()?
            }
            Ok(())
        }) {
            Ok(()) => q.ok(),
            Err(err) => q.error(err),
        }
    }
    fn opendir(&self, r: &Request, i: INodeNo, _: OpenFlags, q: ReplyOpen) {
        match self.run(r, |s, u| s.dir_op(u, i, DirOp::List)) {
            Ok(_) => q.opened(FileHandle(0), FopenFlags::empty()),
            Err(err) => q.error(err),
        }
    }
    fn readdir(&self, r: &Request, i: INodeNo, _: FileHandle, off: u64, mut q: ReplyDirectory) {
        match self.run(r, |s, u| {
            let p = s.dir_op(u, i, DirOp::List)?;
            let d = directory(&s.root, &p)?;
            let names = entries(&d)?;
            for (index, n) in [OsString::from("."), OsString::from("..")]
                .into_iter()
                .chain(names)
                .enumerate()
                .skip(off as usize)
            {
                let (ino, t) = if index == 1 {
                    let parent = match p.parent() {
                        Some(dir) if !dir.as_os_str().is_empty() => {
                            INodeNo(directory(&s.root, dir)?.metadata()?.ino())
                        }
                        _ => ROOT,
                    };
                    (parent, FileType::Directory)
                } else if index == 0 {
                    (i, FileType::Directory)
                } else {
                    if s.authorize(u, &p.join(&n), false).is_err() {
                        continue;
                    }
                    let m = open(&d, Path::new(&n), OFlags::PATH)?.metadata()?;
                    (INodeNo(m.ino()), kind(&m))
                };
                if q.add(ino, (index + 1) as u64, t, n) {
                    break;
                }
            }
            Ok(())
        }) {
            Ok(()) => q.ok(),
            Err(err) => q.error(err),
        }
    }
    fn statfs(&self, r: &Request, _: INodeNo, q: ReplyStatfs) {
        match self.run(
            r,
            |s, _| Ok(at::fstatvfs(&s.root).map_err(io::Error::from)?),
        ) {
            Ok(a) => q.statfs(
                a.f_blocks,
                a.f_bfree,
                a.f_bavail,
                a.f_files,
                a.f_ffree,
                a.f_bsize as u32,
                a.f_namemax as u32,
                a.f_frsize as u32,
            ),
            Err(err) => q.error(err),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn populated_backend_stays_intact() -> io::Result<()> {
        let base = PathBuf::from(format!("target/legacy-{}", std::process::id()));
        std::fs::create_dir_all("target")?;
        std::fs::create_dir(&base)?;
        std::fs::create_dir(base.join("0"))?;
        std::fs::write(base.join("0/Existing"), b"kept")?;
        let state = State::prepare(base.clone(), HashMap::new(), 10001)?;
        assert!(!state.native_casefold);
        assert_eq!(std::fs::read(base.join("0/Existing"))?, b"kept");
        drop(state);
        std::fs::remove_dir_all(base)
    }

    #[cfg(target_os = "android")]
    #[test]
    fn native_f2fs_lookup_and_ownership() -> Result<()> {
        let base = PathBuf::from(format!("target/native-{}", std::process::id()));
        std::fs::create_dir_all("target")?;
        std::fs::create_dir(&base)?;
        let mut state = State::prepare(
            base.clone(),
            HashMap::from([("own.app".into(), 10001), ("second.app".into(), 10002)]),
            10111,
        )?;
        assert!(state.native_casefold);
        let downloads = state.entry("0/Download".into())?.0.ino;
        for (a, b) in [
            ("Straße", "STRASSE"),
            ("Café", "Cafe\u{301}"),
            ("Sample", "Sam\u{200b}ple"),
        ] {
            let original = state.request_mkdir(10001, downloads, a.as_ref())?.0;
            assert_eq!(
                state.lookup(10001, downloads, b.as_ref())?.0.ino,
                original.ino
            );
            assert_eq!(
                state.request_mkdir(10001, downloads, b.as_ref()).err(),
                Some(Errno::EEXIST)
            );
            state.remove(10001, downloads, b.as_ref(), AtFlags::REMOVEDIR)?;
        }
        let data = state.entry("0/Android/data".into())?.0.ino;
        assert_eq!(
            state.lookup(10002, data, "OWN.APP".as_ref()).err(),
            Some(Errno::ENOENT)
        );
        assert_eq!(state.lookup(10001, data, "OWN.APP".as_ref())?.0.uid, 10001);
        drop(state);
        std::fs::remove_dir_all(base)?;
        Ok(())
    }

    #[test]
    fn provider_identity() -> io::Result<()> {
        assert_eq!(
            provider_uid("com.android.providers.media.module 10111 rest")?,
            10111
        );
        assert_eq!(
            provider_uid("com.google.android.providers.media.module 10222 rest")?,
            10222
        );
        assert!(provider_uid("other 10111").is_err());
        Ok(())
    }
    #[test]
    fn fresh_storage() -> Result<()> {
        let base = PathBuf::from(format!("target/storage-{}", std::process::id()));
        std::fs::create_dir_all("target")?;
        std::fs::create_dir(&base)?;
        let packages = HashMap::from([
            ("own.app".to_string(), 10001),
            ("other.app".to_string(), 10002),
        ]);
        let mut s = State::prepare(base.clone(), packages.clone(), 10111)?;
        assert!(base.join("0/Android/data/own.app").is_dir());
        for face in ["obb", "media"] {
            let dir = PathBuf::from(format!("0/Android/{face}"));
            let i = s.entry(dir.clone())?.0.ino;
            let pkg = OsStr::new("own.app");
            assert_eq!(s.lookup(10001, i, pkg).err(), Some(Errno::ENOENT));
            assert_eq!(s.make_dir(10002, i, pkg).err(), Some(Errno::ENOENT));
            assert!(!base.join(&dir).join(pkg).exists());
            let a = s.make_dir(10001, i, pkg)?.0;
            assert_eq!(a.uid, 10001);
            assert_eq!(s.lookup(10002, i, pkg).err(), Some(Errno::ENOENT));
        }
        let user = s.entry(PathBuf::from("0"))?.0.ino;
        let dl = s.lookup(10001, user, OsStr::new("Download"))?.0;
        let alias = s.lookup(10001, user, OsStr::new("Down\u{200b}load"))?.0;
        assert_eq!(dl.uid, 10111);
        assert_eq!(s.path(10001, alias.ino, true), Err(Errno::EACCES));
        assert_eq!(
            s.path(10001, alias.ino, false)?,
            s.path(10001, dl.ino, true)?
        );
        assert_eq!(s.lookup(10002, user, OsStr::new("dOWNLOAD"))?.0.ino, dl.ino);
        assert_eq!(
            s.authorize(10001, Path::new("0/Custom"), true),
            Err(Errno::EACCES)
        );
        let a = s.make_dir(10001, dl.ino, OsStr::new("created"))?.0;
        assert_eq!(a.uid, 10001);
        std::fs::rename(
            base.join("0/Download/created"),
            base.join("0/Download/moved"),
        )?;
        drop(s);
        let mut s = State::prepare(base.clone(), packages, 10111)?;
        assert_eq!(s.entry(PathBuf::from("0/Download/moved"))?.0.uid, 10001);
        assert!(base.join("0/Android/media/own.app").is_dir());
        drop(s);
        std::fs::remove_dir_all(base)?;
        Ok(())
    }

    #[test]
    fn volume_and_user_roots() -> Result<()> {
        let base = PathBuf::from(format!("target/volume-{}", std::process::id()));
        std::fs::create_dir_all("target")?;
        std::fs::create_dir(&base)?;
        let uid = 10001;
        let mut s = State::prepare(
            base.clone(),
            HashMap::from([("own.app".into(), uid)]),
            10111,
        )?;
        let user = s.lookup(uid, ROOT, OsStr::new("0"))?.0.ino;
        assert_eq!(
            s.lookup(uid, ROOT, OsStr::new("1")).err(),
            Some(Errno::ENOENT)
        );
        for bits in 0..=7 {
            let op = DirOp::Access(AccessFlags::from_bits_retain(bits));
            let root_result = if bits <= 1 {
                Ok(PathBuf::new())
            } else {
                Err(Errno::EPERM)
            };
            let user_result = if bits & libc::W_OK == 0 {
                Ok(PathBuf::from("0"))
            } else {
                Err(Errno::EACCES)
            };
            assert_eq!(s.dir_op(uid, ROOT, op), root_result);
            assert_eq!(s.dir_op(uid, user, op), user_result);
        }
        assert_eq!(s.dir_op(uid, ROOT, DirOp::List), Err(Errno::ENOENT));
        assert_eq!(s.dir_op(uid, user, DirOp::List)?, PathBuf::from("0"));
        assert_eq!(
            s.dir_op(uid, ROOT, DirOp::ChangeEntries),
            Err(Errno::EACCES)
        );
        assert_eq!(s.dir_op(0, ROOT, DirOp::List)?, PathBuf::new());
        assert_eq!(
            s.dir_op(10002, ROOT, DirOp::Access(AccessFlags::X_OK)),
            Err(Errno::EACCES)
        );
        s.lookup(uid, user, OsStr::new("Download"))?;
        drop(s);
        std::fs::remove_dir_all(base)?;
        Ok(())
    }

    #[test]
    fn parent_operations() -> Result<()> {
        let base = PathBuf::from(format!("target/parents-{}", std::process::id()));
        std::fs::create_dir_all("target")?;
        std::fs::create_dir(&base)?;
        let uid = 10001;
        let mut s = State::prepare(
            base.clone(),
            HashMap::from([("own.app".into(), uid), ("other.app".into(), 10002)]),
            10111,
        )?;
        for face in ["data", "obb"] {
            let p = PathBuf::from(format!("0/Android/{face}"));
            let i = s.entry(p.clone())?.0.ino;
            for mask in [AccessFlags::F_OK, AccessFlags::X_OK] {
                assert_eq!(s.dir_op(uid, i, DirOp::Access(mask))?, p);
            }
            for op in [
                DirOp::List,
                DirOp::Access(AccessFlags::R_OK),
                DirOp::Access(AccessFlags::W_OK),
                DirOp::Access(AccessFlags::R_OK | AccessFlags::X_OK),
            ] {
                assert_eq!(s.dir_op(uid, i, op), Err(Errno::EACCES));
            }
            assert_eq!(
                s.request_mkdir(uid, i, OsStr::new("ordinary")).err(),
                Some(Errno::EACCES)
            );
            if face == "obb" {
                assert_eq!(
                    s.request_mkdir(uid, i, OsStr::new("own.app")).err(),
                    Some(Errno::EACCES)
                );
                s.request_mkdir(0, i, OsStr::new("own.app"))?;
            }
            let own = s.lookup(uid, i, OsStr::new("own.app"))?.0.ino;
            s.request_mkdir(uid, own, OsStr::new("child"))?;
            s.remove(uid, own, OsStr::new("child"), AtFlags::REMOVEDIR)?;
            assert_eq!(
                s.lookup(10002, i, OsStr::new("own.app")).err(),
                Some(Errno::ENOENT)
            );
        }
        let p = PathBuf::from("0/Android/media");
        let i = s.entry(p.clone())?.0.ino;
        for op in [
            DirOp::List,
            DirOp::Access(AccessFlags::R_OK | AccessFlags::W_OK | AccessFlags::X_OK),
        ] {
            assert_eq!(s.dir_op(uid, i, op)?, p);
        }
        s.request_mkdir(uid, i, OsStr::new("own.app"))?;
        assert_eq!(
            s.lookup(10002, i, OsStr::new("own.app")).err(),
            Some(Errno::ENOENT)
        );
        let name = OsStr::new("ordinary");
        s.request_mkdir(uid, i, name)?;
        assert_eq!(s.lookup(10002, i, name)?.0.uid, uid);
        s.remove(uid, i, name, AtFlags::REMOVEDIR)?;
        assert_eq!(s.lookup(uid, i, name).err(), Some(Errno::ENOENT));
        s.packages.remove("own.app");
        assert_eq!(
            s.lookup(10002, i, OsStr::new("own.app")).err(),
            Some(Errno::ENOENT)
        );
        drop(s);
        std::fs::remove_dir_all(base)?;
        Ok(())
    }

    #[test]
    fn directory_identity() -> io::Result<()> {
        let base = PathBuf::from(format!("target/identity-{}", std::process::id()));
        std::fs::create_dir_all("target")?;
        std::fs::create_dir(&base)?;
        std::fs::create_dir(base.join("0"))?;
        let mut state = State {
            backing: HashMap::new(),
            native_casefold: false,
            provider: 10003,
            root: File::open(&base)?,
            packages: HashMap::new(),
            nodes: HashMap::new(),
            handles: HashMap::new(),
            next: 2,
        };
        let entry = state
            .entry(PathBuf::from("0"))
            .map_err(|_| io::Error::other("lookup 0"))?;
        assert_eq!(
            entry.0.ino.0,
            directory(&state.root, Path::new("0"))?.metadata()?.ino()
        );
        std::fs::remove_dir(base.join("0"))?;
        std::fs::remove_dir(base)?;
        Ok(())
    }

    #[test]
    fn name_comparison_preserves_spelling() -> Result<()> {
        for name in ["DOWNLOAD", "Down\u{200b}load", "D\u{feff}ownload"] {
            assert_eq!(
                resolve_name(vec!["Download".into()], name.as_ref())?,
                "Download"
            );
        }
        let new = OsStr::new("test\u{200b}file");
        assert_eq!(resolve_name(Vec::new(), new)?, new);
        assert_eq!(
            resolve_name(vec!["Test".into(), "TEST".into()], "test".as_ref()),
            Err(Errno::ENOENT)
        );
        Ok(())
    }

    #[cfg(target_os = "android")]
    #[test]
    fn android_unicode() -> Result<()> {
        assert_eq!(folded("Straße")?, folded("STRASSE")?);
        assert_eq!(folded("é")?, folded("e\u{301}")?);
        Ok(())
    }

    #[test]
    fn package_boundaries() -> io::Result<()> {
        let s = State {
            backing: HashMap::new(),
            native_casefold: false,
            provider: 10003,
            root: File::open(".")?,
            packages: HashMap::from([("a.app".to_string(), 10001), ("b.app".to_string(), 10002)]),
            nodes: HashMap::new(),
            handles: HashMap::new(),
            next: 2,
        };
        let allowed = |uid, p: &str, w| s.authorize(uid, Path::new(p), w).is_ok();
        assert!(!allowed(10001, "0", true));
        assert!(allowed(10001, "0", false));
        assert!(!allowed(10001, "0/Android", true));
        assert!(allowed(10001, "0/Download", true));
        assert!(allowed(10002, "0/Download", true));
        assert!(!allowed(10003, "0/Download", false));
        for face in FACES {
            let dir = format!("0/Android/{face}");
            assert!(!allowed(10001, &dir, true));
            let own = format!("{dir}/a.app");
            let group = match face {
                "data" => 1078,
                "obb" => 1079,
                _ => 1023,
            };
            for (p, owner) in [(&dir, 1023), (&own, 10001), (&format!("{own}/item"), 10001)] {
                assert_eq!(
                    s.location(Path::new(p)).map(Location::owner),
                    Ok((owner, group))
                );
            }
            assert_eq!(
                s.authorize(10002, Path::new(&own), false),
                Err(Errno::ENOENT)
            );
            assert_eq!(
                s.authorize(10001, Path::new(&dir), true),
                Err(Errno::EACCES)
            );
            assert!(allowed(10001, &own, true));
            assert!(!allowed(10002, &own, false));
            assert!(!allowed(10002, &format!("{own}/item"), true));
        }
        for name in ["..", ".", "../outside", "/", "a/b", ""] {
            assert!(!valid(OsStr::new(name)));
        }
        assert!(directory(&s.root, Path::new("..")).is_err());
        assert!(at::fstatvfs(&s.root)?.f_bsize > 0);
        Ok(())
    }
}
