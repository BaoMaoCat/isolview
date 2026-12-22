// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 BaoMaoCat

//! Android 17 private package directories. The parent remains a Rust lookup gate.
use super::{EXT_DATA_RW, EXT_OBB_RW, State, directory, entries};
use rustix::{
    fs as at,
    process::{Gid, Uid},
};
use std::{fs::File, io, os::unix::fs::MetadataExt, path::Path};

const LABEL: &str = "security.selinux";
const DEFAULT_ACL: &str = "system.posix_acl_default";

// Linux posix_acl_xattr v2: little-endian header and five 8-byte entries.
// Mirror vold's SetDefaultAcl(02770, additionalGids = {app_uid}).
fn package_acl(uid: u32) -> [u8; 44] {
    let mut bytes = [0; 44];
    bytes[..4].copy_from_slice(&2u32.to_le_bytes());
    let entries: [(u16, u16, u32); 5] = [
        (0x01, 7, u32::MAX), // owner
        (0x04, 7, u32::MAX), // owning group
        (0x08, 7, uid),      // app's primary group
        (0x10, 7, u32::MAX), // mask, restricted by the child's creation mode
        (0x20, 0, u32::MAX), // other
    ];
    for (dst, (tag, perm, id)) in bytes[4..].as_chunks_mut::<8>().0.iter_mut().zip(entries) {
        dst[..2].copy_from_slice(&tag.to_le_bytes());
        dst[2..4].copy_from_slice(&perm.to_le_bytes());
        dst[4..].copy_from_slice(&id.to_le_bytes());
    }
    bytes
}

fn ensure_default_acl(dir: &File, uid: u32) -> io::Result<()> {
    let expected = package_acl(uid);
    let mut buf = [0; 44];
    match at::fgetxattr(dir, DEFAULT_ACL, &mut buf[..]) {
        Ok(44) if buf == expected => return Ok(()),
        Ok(_) | Err(rustix::io::Errno::RANGE) => {
            return Err(io::Error::other("conflicting package default ACL"));
        }
        Err(rustix::io::Errno::NODATA) => {}
        Err(e) => return Err(e.into()),
    }
    if !entries(dir)?.is_empty() {
        return Err(io::Error::other(
            "populated package needs offline ACL migration",
        ));
    }
    at::fsetxattr(dir, DEFAULT_ACL, &expected, at::XattrFlags::CREATE)?;
    if at::fgetxattr(dir, DEFAULT_ACL, &mut buf[..])? != expected.len() || buf != expected {
        return Err(io::Error::other("package default ACL verification failed"));
    }
    Ok(())
}

pub(super) fn context(file: &File) -> io::Result<String> {
    let mut buf = [0; 256];
    let n = at::fgetxattr(file, LABEL, &mut buf[..])?;
    let text = std::str::from_utf8(&buf[..n]).map_err(io::Error::other)?;
    Ok(text.trim_end_matches('\0').to_owned())
}

// Android user 0, levelFrom=all. Confirm the installed package's actual
// categories before assigning a private type. Never use a trusted MLS object.
fn expected(uid: u32) -> io::Result<String> {
    if !(10000..100000).contains(&uid) {
        return Err(io::Error::other("unsupported app uid"));
    }
    let app = uid - 10000;
    Ok(format!(
        "s0:c{},c{},c512,c768",
        app & 255,
        256 + ((app >> 8) & 255)
    ))
}

fn package_label(pkg: &str, uid: u32) -> io::Result<String> {
    let base = File::open("/data/user/0")?;
    let app = directory(&base, Path::new(pkg))?;
    let level = expected(uid)?;
    if app.metadata()?.uid() != uid || context(&app)? != format!("u:object_r:app_data_file:{level}")
    {
        return Err(io::Error::other(format!(
            "package identity mismatch: {pkg}"
        )));
    }
    Ok(format!("u:object_r:isolview_storage_file:{level}"))
}

fn provision(dir: &File, uid: u32, gid: u32, label: &str) -> io::Result<()> {
    let m = dir.metadata()?;
    let current = context(dir)?;
    if m.uid() == uid && m.gid() == gid && current == label {
        if m.mode() & 0o7777 != 0o2770 {
            return Err(io::Error::other("unexpected package root permissions"));
        }
        return Ok(());
    }
    if m.uid() != 0
        || m.gid() != 0
        || m.mode() & 0o7777 != 0o700
        || current != "u:object_r:adb_data_file:s0"
        || !entries(dir)?.is_empty()
    {
        return Err(io::Error::other(
            "refusing to relabel untrusted or populated package directory",
        ));
    }
    at::fsetxattr(
        dir,
        LABEL,
        format!("{label}\0").as_bytes(),
        at::XattrFlags::empty(),
    )?;
    at::fchown(dir, Some(Uid::from_raw(uid)), Some(Gid::from_raw(gid)))?;
    at::fchmod(dir, at::Mode::from_raw_mode(0o2770))?;
    let m = dir.metadata()?;
    if (m.uid(), m.gid(), m.mode() & 0o7777) != (uid, gid, 0o2770) || context(dir)? != label {
        return Err(io::Error::other("package root verification failed"));
    }
    Ok(())
}

pub(super) fn prepare(s: &mut State) -> io::Result<()> {
    if !s.native_casefold
        || std::fs::read_to_string("/sys/fs/fuse/features/fuse_bpf")?.trim() != "supported"
    {
        return Err(io::Error::other(
            "requires F2FS casefold and Android FUSE backing",
        ));
    }
    for (pkg, &uid) in &s.packages {
        let label = package_label(pkg, uid)?;
        for (face, gid) in [("data", EXT_DATA_RW), ("obb", EXT_OBB_RW)] {
            let path = Path::new("0/Android").join(face).join(pkg);
            let dir = match directory(&s.root, &path) {
                Err(e) if face == "obb" && e.kind() == io::ErrorKind::NotFound => continue,
                result => result?,
            };
            if !at::ioctl_getflags(&dir)?.contains(super::CASEFOLD)
                || super::native_name(
                    &directory(&s.root, &Path::new("0/Android").join(face))?,
                    pkg.as_ref(),
                )? != pkg.as_str()
            {
                return Err(io::Error::other(format!(
                    "backing name/flags mismatch: {}",
                    path.display()
                )));
            }
            provision(&dir, uid, gid, &label)
                .and_then(|()| ensure_default_acl(&dir, uid))
                .map_err(|e| io::Error::other(format!("{}: {e}", path.display())))?;
            s.backing.insert(path, dir);
        }
    }
    Ok(())
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn package_acl_wire_format() {
        assert_eq!(
            package_acl(10356),
            [
                2, 0, 0, 0, 1, 0, 7, 0, 255, 255, 255, 255, 4, 0, 7, 0, 255, 255, 255, 255, 8, 0,
                7, 0, 0x74, 0x28, 0, 0, 16, 0, 7, 0, 255, 255, 255, 255, 32, 0, 0, 0, 255, 255,
                255, 255,
            ]
        );
    }

    #[cfg(target_os = "android")]
    #[test]
    fn f2fs_acl_inheritance() -> io::Result<()> {
        use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt};
        let root = std::path::PathBuf::from(format!("target/acl-{}", std::process::id()));
        std::fs::create_dir_all("target")?;
        std::fs::create_dir(&root)?;
        let dir = File::open(&root)?;
        ensure_default_acl(&dir, 10356)?;
        assert!(ensure_default_acl(&dir, 10347).is_err());
        let sub = root.join("child");
        std::fs::DirBuilder::new().mode(0o700).create(&sub)?;
        ensure_default_acl(&dir, 10356)?;
        let mut buf = [0; 44];
        assert_eq!(
            at::fgetxattr(File::open(&sub)?, DEFAULT_ACL, &mut buf[..])?,
            44
        );
        assert_eq!(buf, package_acl(10356));
        let name = sub.join("file");
        let file = File::options()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(&name)?;
        assert_eq!(file.metadata()?.mode() & 0o777, 0o600);
        assert_eq!(
            at::fgetxattr(&file, "system.posix_acl_access", &mut buf[..])?,
            44
        );
        let mut masked = package_acl(10356);
        masked[6] = 6; // owner rw
        masked[30] = 0; // group class masked out
        assert_eq!(buf, masked);
        std::fs::remove_file(name)?;
        std::fs::remove_dir(sub)?;
        std::fs::remove_dir(root)
    }
    #[test]
    fn android_user_zero_categories() -> io::Result<()> {
        assert_eq!(expected(10356)?, "s0:c100,c257,c512,c768");
        assert_eq!(expected(10046)?, "s0:c46,c256,c512,c768");
        assert!(expected(9999).is_err());
        assert!(expected(110356).is_err());
        Ok(())
    }
}
