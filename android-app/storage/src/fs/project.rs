// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

//! Project accounting is scoped to the F2FS superblock, not the mount namespace.
//! All ioctls here operate on pinned, private lower directories, never FUSE.
use super::{DEFAULTS, FACES, State, directory, entries, native_name};
use rustix::{
    fs as at,
    process::{Gid, Uid},
};
use std::{
    collections::{BTreeMap, BTreeSet},
    fs::{File, OpenOptions},
    io::{self, Write},
    os::{
        fd::AsRawFd,
        unix::fs::{MetadataExt, OpenOptionsExt},
    },
    path::{Path, PathBuf},
};

const FIRST: u32 = 0x7000_0000;
const END: u32 = 0x7100_0000;
const INHERIT: u32 = 0x200; // FS_XFLAG_PROJINHERIT

// linux/fs.h, linux/quota.h (64-bit Android UAPI).
#[derive(Default, Clone, Copy)]
#[repr(C)]
struct Attr {
    flags: u32,
    extsize: u32,
    nextents: u32,
    project: u32,
    cowextsize: u32,
    pad: [u8; 8],
}
#[derive(Default)]
#[repr(C)]
struct Quota {
    bhard: u64,
    bsoft: u64,
    bytes: u64,
    ihard: u64,
    isoft: u64,
    inodes: u64,
    btime: u64,
    itime: u64,
    valid: u32,
    pad: u32,
}
const _: () = assert!(size_of::<Attr>() == 28 && size_of::<Quota>() == 72);

fn get(dir: &File) -> io::Result<Attr> {
    let mut a = Attr::default();
    // SAFETY: live directory fd and writable fsxattr of exactly the encoded size.
    if unsafe { libc::ioctl(dir.as_raw_fd(), 0x801c581fu32 as _, &mut a) } < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(a)
}

fn unused(dir: &File, id: u32) -> io::Result<bool> {
    let mut q = Quota::default();
    // SAFETY: QCMD(Q_GETQUOTA, PRJQUOTA) writes a native if_dqblk on this fd's superblock.
    if unsafe {
        libc::syscall(
            libc::SYS_quotactl_fd,
            dir.as_raw_fd(),
            0x80000702u32,
            id,
            &mut q,
        )
    } < 0
    {
        return Err(io::Error::last_os_error());
    }
    if q.valid & 15 != 15 {
        return Err(io::Error::other("incomplete project quota counters"));
    }
    Ok(q.bytes == 0
        && q.inodes == 0
        && q.bhard == 0
        && q.bsoft == 0
        && q.ihard == 0
        && q.isoft == 0)
}

fn set(dir: &File, mut a: Attr, id: u32) -> io::Result<()> {
    if a.project == id && a.flags & INHERIT != 0 {
        return Ok(());
    }
    a.project = id;
    a.flags |= INHERIT;
    // SAFETY: FS_IOC_FSSETXATTR reads a live native fsxattr; preserve other flags.
    if unsafe { libc::ioctl(dir.as_raw_fd(), 0x401c5820u32 as _, &a) } < 0 {
        return Err(io::Error::last_os_error());
    }
    let after = get(dir)?;
    if after.project != id
        || after.flags & INHERIT == 0
        || !at::ioctl_getflags(dir)?.contains(super::CASEFOLD)
    {
        return Err(io::Error::other(
            "F2FS project or casefold verification failed",
        ));
    }
    Ok(())
}

type Map = BTreeMap<String, u32>;
fn parse(text: &str) -> io::Result<Map> {
    let mut ids = Map::new();
    let mut used = BTreeSet::new();
    for line in text.lines() {
        let (name, number) = line
            .split_once(' ')
            .ok_or_else(|| io::Error::other("invalid project registry"))?;
        let id = number.parse::<u32>().map_err(io::Error::other)?;
        if name.is_empty()
            || !(FIRST..END).contains(&id)
            || !used.insert(id)
            || ids.insert(name.to_owned(), id).is_some()
        {
            return Err(io::Error::other("duplicate or invalid project mapping"));
        }
    }
    Ok(ids)
}

fn reserve(
    ids: &mut Map,
    keys: &BTreeSet<String>,
    mut free: impl FnMut(u32) -> io::Result<bool>,
) -> io::Result<()> {
    let mut next = ids.values().copied().max().map_or(FIRST, |id| id + 1);
    for key in keys {
        if ids.contains_key(key) {
            continue;
        }
        while next < END && !free(next)? {
            next += 1;
        }
        if next >= END {
            return Err(io::Error::other("project ID range exhausted"));
        }
        ids.insert(key.clone(), next);
        next += 1;
    }
    Ok(())
}

// Serialize all workers on the parent directory, not the replaceable map inode.
// Persist reservations before setting any IDs. A stopped view keeps its IDs.
fn registry(base: &Path, keys: &BTreeSet<String>) -> io::Result<Map> {
    let parent = File::open(base)?;
    at::flock(&parent, at::FlockOperation::LockExclusive)?;
    let path = base.join("projects.v1");
    let mut ids = match std::fs::read_to_string(&path) {
        Ok(s) => parse(&s)?,
        Err(e) if e.kind() == io::ErrorKind::NotFound => Map::new(),
        Err(e) => return Err(e),
    };
    let before = ids.len();
    reserve(&mut ids, keys, |id| unused(&parent, id))?;
    if ids.len() != before {
        let tmp = base.join("projects.v1.new");
        let mut f = OpenOptions::new()
            .write(true)
            .create(true)
            .truncate(true)
            .mode(0o600)
            .custom_flags(libc::O_NOFOLLOW)
            .open(&tmp)?;
        for (key, id) in &ids {
            writeln!(f, "{key} {id}")?;
        }
        f.sync_all()?;
        std::fs::rename(tmp, path)?;
        parent.sync_all()?;
    }
    Ok(ids)
}

fn cache(data: &File, uid: u32) -> io::Result<File> {
    // The worker creates this as root. A new inode inherits the type but not
    // the application's MCS categories, so preserve the verified parent label.
    let label = super::backing::context(data)?;
    let created = match at::mkdirat(data, "cache", at::Mode::from_raw_mode(0o770)) {
        Ok(()) => true,
        Err(rustix::io::Errno::EXIST) => false,
        Err(e) => return Err(e.into()),
    };
    let child = directory(data, Path::new("cache"))?;
    if created {
        at::fsetxattr(
            &child,
            "security.selinux",
            format!("{label}\0").as_bytes(),
            at::XattrFlags::empty(),
        )?;
        at::fchown(
            &child,
            Some(Uid::from_raw(uid)),
            Some(Gid::from_raw(super::EXT_DATA_RW)),
        )?;
        at::fchmod(&child, at::Mode::from_raw_mode(0o2770))?;
    }
    let m = child.metadata()?;
    if m.uid() != uid
        || m.gid() != super::EXT_DATA_RW
        || super::backing::context(&child)? != label
        || native_name(data, "cache".as_ref())? != "cache"
    {
        return Err(io::Error::other("cache identity mismatch"));
    }
    Ok(child)
}

pub(super) fn media(dir: &File, data: &File) -> io::Result<()> {
    let a = get(data)?;
    if !(FIRST..END).contains(&a.project) {
        return Err(io::Error::other("missing data project"));
    }
    set(dir, get(dir)?, a.project)
}

pub(super) fn prepare(s: &State, view: &str) -> io::Result<()> {
    let public = format!("{view}:public");
    let mut plan: BTreeMap<PathBuf, String> = BTreeMap::new();
    let user = Path::new("0");
    for name in DEFAULTS.iter().chain(["Android"].iter()) {
        plan.insert(user.join(name), public.clone());
    }
    plan.insert(user.to_owned(), public.clone());
    for face in FACES {
        plan.insert(user.join("Android").join(face), public.clone());
    }
    for (pkg, uid) in &s.packages {
        let prefix = format!("{view}:{pkg}:{uid}");
        let data = user.join("Android/data").join(pkg);
        let root = s
            .backing
            .get(&data)
            .ok_or_else(|| io::Error::other("missing data backing"))?;
        cache(root, *uid)?;
        plan.insert(data.join("cache"), format!("{prefix}:cache"));
        plan.insert(data, format!("{prefix}:data"));
        for (face, role) in [("obb", "obb"), ("media", "data")] {
            let path = user.join("Android").join(face).join(pkg);
            match directory(&s.root, &path) {
                Ok(_) => {
                    plan.insert(path, format!("{prefix}:{role}"));
                }
                Err(e) if e.kind() == io::ErrorKind::NotFound => {}
                Err(e) => return Err(e),
            }
        }
    }
    let ids = registry(Path::new(crate::BASE), &plan.values().cloned().collect())?;
    let mut changes = Vec::new();
    for (path, key) in &plan {
        let dir = directory(&s.root, path)?;
        let a = get(&dir)?;
        let id = *ids
            .get(key)
            .ok_or_else(|| io::Error::other("missing project mapping"))?;
        if a.project == id && a.flags & INHERIT != 0 {
            continue;
        }
        let inherited = path
            .parent()
            .and_then(|p| plan.get(p))
            .and_then(|k| ids.get(k))
            .copied();
        if a.project != 0 && a.project != id && Some(a.project) != inherited {
            return Err(io::Error::other(format!(
                "foreign project on {}",
                path.display()
            )));
        }
        if !at::ioctl_getflags(&dir)?.contains(super::CASEFOLD)
            || entries(&dir)?
                .iter()
                .any(|n| !plan.contains_key(&path.join(n)))
        {
            return Err(io::Error::other(format!(
                "offline migration required for {}",
                path.display()
            )));
        }
        changes.push((path, dir, a, id));
    }
    for (path, dir, a, id) in changes {
        set(&dir, a, id)
            .map_err(|e| io::Error::other(format!("project {id} on {}: {e}", path.display())))?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn ids_stable_across_views_and_restart() -> io::Result<()> {
        let keys = BTreeSet::from([
            "a:x:10356:data".to_owned(),
            "b:x:10356:data".to_owned(),
            "a:x:10356:cache".to_owned(),
            "a:public".to_owned(),
        ]);
        let mut ids = Map::new();
        reserve(&mut ids, &keys, |i| Ok(i != FIRST + 1))?;
        assert_eq!(ids.len(), 4);
        assert!(!ids.values().any(|&i| i == FIRST + 1));
        let text = ids
            .iter()
            .map(|(k, v)| format!("{k} {v}\n"))
            .collect::<String>();
        let mut saved = parse(&text)?;
        reserve(&mut saved, &keys, |_| {
            Err(io::Error::other("unexpected allocation"))
        })?;
        assert_eq!(saved, ids);
        assert!(parse(&format!("a {FIRST}\nb {FIRST}")).is_err());
        assert!(parse("a 2").is_err());
        Ok(())
    }
    #[cfg(target_os = "android")]
    #[test]
    fn inherit_and_account() -> io::Result<()> {
        let path = PathBuf::from(format!("target/project-{}", std::process::id()));
        std::fs::create_dir_all("target")?;
        std::fs::create_dir(&path)?;
        let dir = File::open(&path)?;
        assert!(super::super::prepare_casefold(&dir)?);
        let mut ids = Map::new();
        reserve(&mut ids, &BTreeSet::from(["test".into()]), |id| {
            unused(&dir, id)
        })?;
        let id = ids["test"];
        set(&dir, get(&dir)?, id)?;
        std::fs::create_dir(path.join("child"))?;
        let child = directory(&dir, Path::new("child"))?;
        let attr = get(&child)?;
        assert_eq!(attr.project, id);
        assert_ne!(attr.flags & INHERIT, 0);
        let file = File::create_new(path.join("child/file"))?;
        assert_eq!(get(&file)?.project, id);
        assert!(!unused(&dir, id)?);
        std::fs::remove_file(path.join("child/file"))?;
        std::fs::remove_dir(path.join("child"))?;
        std::fs::remove_dir(path)
    }
}
