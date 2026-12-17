use serde::{Deserialize, Serialize};
use std::{
    fs::{self, File, OpenOptions},
    io::{self, Read, Seek, SeekFrom, Write},
    os::unix::{
        fs::{MetadataExt, OpenOptionsExt},
        io::AsRawFd,
    },
    path::{Path, PathBuf},
};

const ROOT_JOURNAL: &str = "/run/revo-ctrl-fan-recovery";
const MAX_JOURNAL: u64 = 1024 * 1024;

#[derive(Deserialize, Serialize)]
pub(super) enum Snapshot {
    Pwm {
        device: PathBuf,
        duty: u8,
        mode: Option<u32>,
    },
    Ec {
        duty: (u8, u8),
        mode: Option<(u8, u8)>,
    },
    Tuxedo,
}

pub(super) struct Journal(File);

pub(super) fn root_pending() -> bool {
    fs::symlink_metadata(ROOT_JOURNAL)
        .is_ok_and(|meta| meta.is_file() && meta.uid() == 0 && meta.len() != 0)
}

fn user_journal_path(uid: u32) -> io::Result<PathBuf> {
    let runtime = std::env::var_os("XDG_RUNTIME_DIR")
        .map(PathBuf::from)
        .filter(|path| path.is_absolute() && path.is_dir())
        .unwrap_or_else(|| PathBuf::from(format!("/run/user/{uid}")));
    if runtime.is_dir() {
        return Ok(runtime.join("revo-ctrl-fan-recovery"));
    }
    let boot = fs::read_to_string("/proc/sys/kernel/random/boot_id")?;
    Ok(crate::linux::config_dir().join(format!("fan-recovery-{}", boot.trim())))
}

pub(super) fn user_pending() -> bool {
    user_journal_path(unsafe { libc::geteuid() })
        .and_then(fs::symlink_metadata)
        .is_ok_and(|meta| meta.is_file() && meta.len() != 0)
}

impl Drop for Journal {
    fn drop(&mut self) {
        // A child between fork and exec can briefly outlive this session's fd.
        // Release ownership as soon as the session finishes its recovery work.
        unsafe { libc::flock(self.0.as_raw_fd(), libc::LOCK_UN) };
    }
}

impl Journal {
    pub(super) fn open_for_session() -> io::Result<(Self, Vec<Snapshot>)> {
        let uid = unsafe { libc::geteuid() };
        let path = if uid == 0 {
            PathBuf::from(ROOT_JOURNAL)
        } else {
            user_journal_path(uid)?
        };
        let dir = path.parent().expect("journal has a parent");
        fs::create_dir_all(dir)?;
        let meta = fs::symlink_metadata(dir)?;
        if !meta.is_dir() || meta.uid() != uid || meta.mode() & 0o022 != 0 {
            return Err(io::Error::other("Unsafe fan recovery directory"));
        }
        Self::open(&path)
    }

    pub(super) fn open(path: &Path) -> io::Result<(Self, Vec<Snapshot>)> {
        let mut file = OpenOptions::new()
            .read(true)
            .write(true)
            .create(true)
            .truncate(false)
            .mode(0o600)
            .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK)
            .open(path)?;
        let meta = file.metadata()?;
        // The descriptor stays open across the privileged worker's UID drop.
        if !meta.is_file() || meta.uid() != unsafe { libc::geteuid() } || meta.mode() & 0o077 != 0 {
            return Err(io::Error::other("Unsafe fan recovery file"));
        }
        if unsafe { libc::flock(file.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) } != 0 {
            return Err(io::Error::other("Another fan session holds the recovery file"));
        }
        let mut bytes = Vec::new();
        (&mut file).take(MAX_JOURNAL + 1).read_to_end(&mut bytes)?;
        if bytes.len() as u64 > MAX_JOURNAL {
            return Err(io::Error::other("Fan recovery file is too large"));
        }
        // Writes are synced before changing hardware. A partial last line has
        // no corresponding hardware write and can be discarded.
        let committed = bytes.iter().rposition(|&b| b == b'\n').map_or(0, |i| i + 1);
        let entries = bytes[..committed]
            .split_inclusive(|&b| b == b'\n')
            .map(serde_json::from_slice)
            .collect::<Result<_, _>>()?;
        file.set_len(committed as u64)?;
        Ok((Self(file), entries))
    }

    pub(super) fn record(&mut self, snapshot: &Snapshot) -> io::Result<()> {
        let mut line = serde_json::to_vec(snapshot)?;
        line.push(b'\n');
        let start = self.0.seek(SeekFrom::End(0))?;
        let result = self.0.write_all(&line).and_then(|()| self.0.sync_data());
        if result.is_err() {
            self.0.set_len(start)?;
        }
        result
    }

    pub(super) fn clear(&mut self) -> io::Result<()> {
        if self.0.metadata()?.len() != 0 {
            self.0.set_len(0)?;
            self.0.sync_data()?;
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn closing_session_releases_lock_even_with_inherited_descriptor() {
        let path = std::env::temp_dir().join(format!("revo-journal-{}", std::process::id()));
        let (journal, _) = Journal::open(&path).unwrap();
        // A concurrent fork can retain the open file description until exec.
        let inherited = journal.0.try_clone().unwrap();
        assert!(Journal::open(&path).is_err());
        drop(journal);
        let reopened = Journal::open(&path);
        drop(inherited);
        fs::remove_file(path).unwrap();
        assert!(reopened.is_ok());
    }
}
