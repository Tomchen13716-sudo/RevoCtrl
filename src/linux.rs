use serde::Serialize;
use std::{
    env,
    ffi::OsString,
    fs,
    io::{self, BufRead, Read, Write},
    os::unix::{
        ffi::{OsStrExt, OsStringExt},
        fs::{OpenOptionsExt, PermissionsExt},
    },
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

fn is_glibc_loader(path: &[u8]) -> bool {
    Path::new(std::ffi::OsStr::from_bytes(path))
        .file_name()
        .and_then(|name| name.to_str())
        .is_some_and(|name| name.starts_with("ld-linux"))
}

/// Program arguments from a `/proc/<pid>/cmdline` image. Bundled builds are
/// launched as `<ld-linux> --library-path <libdir> <real-elf> <args...>`, so
/// skip those four loader tokens; the loader rewrites the program's own argv,
/// but procfs keeps the original command line.
pub fn program_args_from_cmdline(cmdline: &[u8]) -> Vec<Vec<u8>> {
    let tokens: Vec<&[u8]> = cmdline.split(|&byte| byte == 0).collect();
    let start = if tokens.len() >= 4 && is_glibc_loader(tokens[0]) && tokens[1] == b"--library-path" {
        4
    } else {
        1
    };
    tokens.get(start..).unwrap_or_default().iter()
        .filter(|token| !token.is_empty())
        .map(|token| token.to_vec())
        .collect()
}

/// Arguments after the program entry for an arbitrary process.
pub fn process_args(pid: u32) -> Option<Vec<Vec<u8>>> {
    let bytes = fs::read(format!("/proc/{pid}/cmdline")).ok()?;
    (!bytes.is_empty()).then(|| program_args_from_cmdline(&bytes))
}

/// Command prefix that re-executes this program. For bundled builds this is
/// the bundled loader plus its `--library-path`/real-ELF tokens; a plain
/// `current_exe()` would return ld-linux itself and reject our own flags.
pub fn self_prefix() -> Result<Vec<OsString>, String> {
    let current = env::current_exe().map_err(|error| format!("Cannot locate own executable: {error}"))?;
    let name = current.file_name().and_then(|name| name.to_str()).unwrap_or_default();
    if name.starts_with("ld-linux") {
        let bytes = fs::read("/proc/self/cmdline").map_err(|error| format!("Cannot read own command line: {error}"))?;
        let tokens: Vec<&[u8]> = bytes.split(|&byte| byte == 0).collect();
        if tokens.len() >= 4 && tokens[1] == b"--library-path" && !tokens[2].is_empty() && !tokens[3].is_empty() {
            return Ok(vec![
                current.into_os_string(),
                OsString::from("--library-path"),
                OsString::from_vec(tokens[2].to_vec()),
                OsString::from_vec(tokens[3].to_vec()),
            ]);
        }
        return Err("Cannot resolve bundled program path from own command line".to_owned());
    }
    Ok(vec![current.into_os_string()])
}

/// Installed entry path for pkexec/polkit whitelists. Bundled builds run the
/// real ELF through the loader, so return the root-owned wrapper beside `lib/`
/// (its path and argv match the polkit rule); fall back to the real ELF.
pub fn self_entry() -> Result<PathBuf, String> {
    let current = env::current_exe().map_err(|error| format!("Cannot locate own executable: {error}"))?;
    let name = current.file_name().and_then(|name| name.to_str()).unwrap_or_default();
    if !name.starts_with("ld-linux") {
        return Ok(current);
    }
    let bytes = fs::read("/proc/self/cmdline").map_err(|error| format!("Cannot read own command line: {error}"))?;
    let tokens: Vec<&[u8]> = bytes.split(|&byte| byte == 0).collect();
    if tokens.len() < 4 || tokens[1] != b"--library-path" || tokens[2].is_empty() || tokens[3].is_empty() {
        return Err("Cannot resolve bundled program path from own command line".to_owned());
    }
    let real = PathBuf::from(OsString::from_vec(tokens[3].to_vec()));
    if let (Some(root), Some(file_name)) = (current.parent().and_then(Path::parent), real.file_name()) {
        let wrapper = root.join(file_name);
        if wrapper.is_file() {
            return Ok(wrapper);
        }
    }
    if real.is_file() {
        return Ok(real);
    }
    Err("Cannot resolve installed helper entry path".to_owned())
}

/// A `Command` that re-executes this program through its original entry path.
pub fn self_command() -> Result<Command, String> {
    let prefix = self_prefix()?;
    let mut command = Command::new(&prefix[0]);
    command.args(&prefix[1..]);
    Ok(command)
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

#[test]
fn cmdline_skips_only_loader_prefix() {
    let native = b"/usr/libexec/revo-ctrl/revo-ctrl-hw\0--fan-daemon\0";
    assert_eq!(program_args_from_cmdline(native), vec![b"--fan-daemon".to_vec()]);
    let bundled = b"/opt/revo/lib/ld-linux-x86-64.so.2\0--library-path\0/opt/revo/lib\0/opt/revo/bin/revo-ctrl-hw\0--gpu-power-governor\00\0";
    assert_eq!(
        program_args_from_cmdline(bundled),
        vec![b"--gpu-power-governor".to_vec(), b"0".to_vec()]
    );
    let file_arg = b"/opt/revo/lib/ld-linux-x86-64.so.2\0--library-path\0/opt/revo/lib\0/opt/revo/bin/revo-ctrl-hw\0--fan-raw\0/opt/revo/bin/revo-ctrl-ui\0";
    assert_eq!(
        program_args_from_cmdline(file_arg),
        vec![b"--fan-raw".to_vec(), b"/opt/revo/bin/revo-ctrl-ui".to_vec()]
    );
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
