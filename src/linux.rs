use serde::Serialize;
use std::{
    env, fs,
    io::{self, BufRead, Read, Write},
    os::unix::fs::{OpenOptionsExt, PermissionsExt},
    path::{Path, PathBuf},
    process::{Command, Output},
    ptr,
    sync::atomic::{AtomicU64, Ordering},
};

fn is_exec_file(path: &Path) -> bool {
    fs::metadata(path)
        .map(|m| m.is_file() && (m.permissions().mode() & 0o111) != 0)
        .unwrap_or(false)
}

/// Locate an executable in `trusted_dirs` first, then `PATH` when `search_path` is true.
pub fn find_bin(name: &str, trusted_dirs: &[&str], search_path: bool) -> Option<PathBuf> {
    let direct = Path::new(name);
    if direct.is_absolute() || name.contains('/') {
        return is_exec_file(direct).then(|| direct.to_path_buf());
    }
    for dir in trusted_dirs {
        let candidate = Path::new(dir).join(name);
        if is_exec_file(&candidate) {
            return Some(candidate);
        }
    }
    if search_path && unsafe { libc::geteuid() } != 0 {
        if let Some(paths) = env::var_os("PATH") {
            for dir in env::split_paths(&paths) {
                let candidate = dir.join(name);
                if is_exec_file(&candidate) {
                    return Some(candidate);
                }
            }
        }
    }
    None
}

/// Run `program` with a wall-clock `timeout` (`5s`, `4s`, etc.) using coreutils `timeout` if available.
pub fn run_timeout_output(program: &str, args: &[&str], limit: &str) -> Result<Output, String> {
    let resolved = find_bin(program, &["/usr/bin", "/usr/local/bin", "/bin"], true)
        .ok_or_else(|| format!("{program}: command not found"))?;
    let output = if let Some(timeout_bin) = find_bin("timeout", &["/usr/bin", "/bin", "/usr/local/bin"], true) {
        Command::new(timeout_bin)
            .args(["--kill-after=1s", limit])
            .arg(&resolved)
            .args(args)
            .output()
    } else {
        Command::new(&resolved).args(args).output()
    }
    .map_err(|error| format!("{program}: {error}"))?;
    if matches!(output.status.code(), Some(124 | 137)) {
        return Err(format!("{program} timed out"));
    }
    Ok(output)
}

pub fn real_home() -> Option<PathBuf> {
    env::var_os("REVO_CTRL_HOME")
        .or_else(|| env::var_os("REVO_PANEL_HOME"))
        .or_else(|| env::var_os("HOME"))
        .filter(|value| !value.is_empty())
        .map(PathBuf::from)
}

pub fn config_home() -> PathBuf {
    if let Some(dir) = env::var_os("XDG_CONFIG_HOME").filter(|v| !v.is_empty()) {
        // Under pkexec XDG_CONFIG_HOME may point to /root/.config unless REVO_CTRL_HOME is set.
        if env::var_os("PKEXEC_UID").is_none() {
            return PathBuf::from(dir);
        }
    }
    real_home()
        .unwrap_or_else(|| PathBuf::from("."))
        .join(".config")
}

pub fn config_dir() -> PathBuf {
    config_home().join("revo-ctrl")
}

/// Write and sync a private sibling before atomically replacing the destination.
pub fn write_atomic(path: &Path, write: impl FnOnce(&mut fs::File) -> io::Result<()>) -> io::Result<()> {
    static NEXT_TEMP: AtomicU64 = AtomicU64::new(0);
    let dir = path.parent().filter(|p| !p.as_os_str().is_empty())
        .unwrap_or_else(|| Path::new("."));
    let (temp, mut file) = loop {
        let id = NEXT_TEMP.fetch_add(1, Ordering::Relaxed);
        let temp = dir.join(format!(".revo-ctrl-{}-{id}.tmp", std::process::id()));
        match fs::OpenOptions::new().write(true).create_new(true).mode(0o600).open(&temp) {
            Ok(file) => break (temp, file),
            Err(err) if err.kind() == io::ErrorKind::AlreadyExists => continue,
            Err(err) => return Err(err),
        }
    };
    let result = (|| {
        write(&mut file)?;
        file.sync_all()?;
        fs::rename(&temp, path)?;
        fs::File::open(dir)?.sync_all()
    })();
    if result.is_err() {
        let _ = fs::remove_file(&temp);
    }
    result
}

#[cfg(test)]
#[test]
fn failed_atomic_write_leaves_previous_contents() {
    let dir = env::temp_dir().join(format!("revo-atomic-test-{}", std::process::id()));
    fs::create_dir(&dir).unwrap();
    let path = dir.join("tuning-last.json");
    fs::write(&path, b"{\"old\":1}").unwrap();
    let failed = write_atomic(&path, |file| {
        file.write_all(b"{\"new\":")?;
        Err(io::Error::other("simulated write failure"))
    });
    assert!(failed.is_err());
    assert_eq!(fs::read(&path).unwrap(), b"{\"old\":1}");
    assert_eq!(fs::read_dir(&dir).unwrap().count(), 1);
    write_atomic(&path, |file| file.write_all(b"{\"new\":2}")).unwrap();
    assert_eq!(fs::read(&path).unwrap(), b"{\"new\":2}");
    fs::remove_dir_all(dir).unwrap();
}

pub fn legacy_config_dir() -> PathBuf {
    config_home().join("revo-panel")
}

pub fn drop_pkexec_privileges() -> io::Result<()> {
    let Some(uid) = env::var_os("PKEXEC_UID").filter(|_| unsafe { libc::geteuid() } == 0) else {
        return Ok(());
    };
    let uid: libc::uid_t = uid
        .to_str()
        .and_then(|value| value.parse().ok())
        .filter(|uid| *uid != 0)
        .ok_or_else(|| io::Error::other("Cannot identify invoking non-root user"))?;
    let entry = unsafe { libc::getpwuid(uid) };
    if entry.is_null() {
        return Err(io::Error::other("Cannot read user group info"));
    }
    let gid = unsafe { (*entry).pw_gid };
    if unsafe { libc::setgroups(0, ptr::null()) } < 0
        || unsafe { libc::setresgid(gid, gid, gid) } < 0
        || unsafe { libc::setresuid(uid, uid, uid) } < 0
    {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

pub fn text(path: impl AsRef<Path>) -> Option<String> {
    let bytes = fs::read(path).ok()?;
    let value = String::from_utf8_lossy(&bytes);
    let value = value.trim();
    (!value.is_empty()).then(|| value.to_owned())
}

pub fn entries(path: impl AsRef<Path>) -> Vec<PathBuf> {
    let Ok(iter) = fs::read_dir(path) else {
        return Vec::new();
    };
    let mut paths: Vec<_> = iter
        .filter_map(Result::ok)
        .map(|entry| entry.path())
        .collect();
    paths.sort_unstable();
    paths
}

pub fn name(path: &Path) -> &str {
    path.file_name()
        .and_then(|value| value.to_str())
        .unwrap_or("")
}

pub fn emit(value: &impl Serialize) -> io::Result<()> {
    let mut out = io::stdout().lock();
    serde_json::to_writer(&mut out, value)?;
    out.write_all(b"\n")?;
    out.flush()
}

pub fn request_line(input: &mut impl BufRead) -> io::Result<Option<Vec<u8>>> {
    const MAX_LINE: u64 = 4096;
    let mut line = Vec::with_capacity(256);
    if input.take(MAX_LINE + 1).read_until(b'\n', &mut line)? == 0 {
        return Ok(None);
    }
    if line.len() as u64 > MAX_LINE || line.last() != Some(&b'\n') {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "Hardware request too long or missing newline",
        ));
    }
    Ok(Some(line))
}

pub fn rgb(value: &str) -> Result<[u8; 3], &'static str> {
    let bytes = value.as_bytes();
    if bytes.len() != 7 || bytes[0] != b'#' || !bytes[1..].iter().all(u8::is_ascii_hexdigit) {
        return Err("Color must be #RRGGBB");
    }
    let byte = |offset| u8::from_str_radix(&value[offset..offset + 2], 16).unwrap_or_default();
    Ok([byte(1), byte(3), byte(5)])
}
