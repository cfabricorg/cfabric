//! Shared helpers for the CFabric Rust test harness.
//!
//! Every helper invokes the real compiler/package-manager binaries built by
//! cfpkg. Nothing here links CFabric in-process, so a broken frontend shows up
//! as a test failure rather than a harness build failure.

use std::ffi::OsStr;
use std::fs;
use std::io;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

pub fn repo_root() -> PathBuf {
    // tools/rust-harness/support -> repository root
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .ancestors()
        .nth(3)
        .expect("workspace crate is below the repository root")
        .to_path_buf()
}

pub fn harness_dir() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .ancestors()
        .nth(1)
        .expect("workspace crate is below tools/rust-harness")
        .to_path_buf()
}

fn env_or_built(var: &str, local_name: &str) -> PathBuf {
    if let Some(path) = std::env::var_os(var) {
        let path = PathBuf::from(path);
        return if path.is_absolute() {
            path
        } else {
            repo_root().join(path)
        };
    }
    let local = repo_root().join(local_name);
    if local.is_file() {
        return local;
    }
    let built = repo_root().join("target/host/dev/bin").join(local_name);
    if built.is_file() {
        return built;
    }
    local
}

pub fn cfabric() -> PathBuf {
    env_or_built("CFABRIC", "cfabric")
}

pub fn cfpkg() -> PathBuf {
    env_or_built("CFPKG", "cfpkg")
}

pub fn cases_dir() -> PathBuf {
    harness_dir().join("cases")
}

#[derive(Debug, Clone)]
pub struct RunResult {
    pub status: Option<i32>,
    pub success: bool,
    pub stdout: String,
    pub stderr: String,
}

impl RunResult {
    fn from_output(output: std::process::Output, tmp: &Path) -> Self {
        let normalize = |bytes: &[u8]| normalize(&String::from_utf8_lossy(bytes), tmp);
        Self {
            status: output.status.code(),
            success: output.status.success(),
            stdout: normalize(&output.stdout),
            stderr: normalize(&output.stderr),
        }
    }
}

/// Strip volatile details from compiler/tool output before snapshotting.
pub fn normalize(text: &str, tmp: &Path) -> String {
    let mut out = strip_ansi(text);
    out = out.replace("\r\n", "\n");
    let mut paths = vec![(tmp.to_path_buf(), "<tmp>")];
    if let Ok(canonical) = tmp.canonicalize() {
        if canonical != tmp {
            paths.push((canonical, "<tmp>"));
        }
    }
    let root = repo_root();
    paths.push((root.clone(), "<repo>"));
    if let Ok(canonical) = root.canonicalize() {
        if canonical != root {
            paths.push((canonical, "<repo>"));
        }
    }
    paths.sort_by_key(|(p, _)| std::cmp::Reverse(p.as_os_str().len()));
    for (path, placeholder) in paths {
        let rendered = path.to_string_lossy();
        if !rendered.is_empty() {
            out = out.replace(rendered.as_ref(), placeholder);
        }
    }
    out
}

pub fn strip_ansi(text: &str) -> String {
    let mut out = String::with_capacity(text.len());
    let mut chars = text.chars().peekable();
    while let Some(c) = chars.next() {
        if c == '\u{1b}' && chars.peek() == Some(&'[') {
            chars.next();
            for n in chars.by_ref() {
                if ('@'..='~').contains(&n) {
                    break;
                }
            }
        } else {
            out.push(c);
        }
    }
    out
}

/// Compile and run a single Rust source file through cfabric.
pub fn run_cfabric_source(source: &str, args: &[&str], envs: &[(&str, &str)]) -> RunResult {
    let dir = tempfile::tempdir().expect("create temp dir");
    let path = dir.path().join("case.rs");
    fs::write(&path, source).expect("write fixture");
    run_cfabric_path(&path, args, envs, dir.path())
}

pub fn run_cfabric_path(
    path: &Path,
    args: &[&str],
    envs: &[(&str, &str)],
    tmp: &Path,
) -> RunResult {
    let mut cmd = Command::new(cfabric());
    cmd.args(args);
    for (key, value) in envs {
        cmd.env(key, value);
    }
    cmd.arg(path);
    cmd.stdin(Stdio::null());
    let output = cmd.output().expect("run cfabric");
    RunResult::from_output(output, tmp)
}

/// Run cfpkg in a package directory with CFABRIC pointed at the compiler under test.
pub fn run_cfpkg(
    dir: &Path,
    args: &[&str],
    envs: &[(&str, &str)],
) -> RunResult {
    let mut cmd = Command::new(cfpkg());
    cmd.current_dir(dir).args(args);
    cmd.env("CFABRIC", cfabric());
    cmd.env("CFPKG_NO_CACHE", "1");
    cmd.env("CFPKG_OFFLINE", "1");
    for (key, value) in envs {
        cmd.env(key, value);
    }
    cmd.stdin(Stdio::null());
    let output = cmd.output().expect("run cfpkg");
    RunResult::from_output(output, dir)
}

pub fn write_file(path: &Path, contents: &str) {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent).expect("create parent dirs");
    }
    fs::write(path, contents).expect("write fixture file");
}

pub fn copy_dir(src: &Path, dst: &Path) -> io::Result<()> {
    fs::create_dir_all(dst)?;
    for entry in fs::read_dir(src)? {
        let entry = entry?;
        let ty = entry.file_type()?;
        let target = dst.join(entry.file_name());
        if ty.is_dir() {
            copy_dir(&entry.path(), &target)?;
        } else if ty.is_file() {
            fs::copy(entry.path(), target)?;
        }
    }
    Ok(())
}

pub fn assert_success(result: &RunResult, what: &str) {
    assert!(
        result.success,
        "{what} failed (status {:?})\nstdout:\n{}\nstderr:\n{}",
        result.status, result.stdout, result.stderr
    );
}

pub fn assert_failure(result: &RunResult, what: &str) {
    assert!(
        !result.success,
        "{what} unexpectedly succeeded\nstdout:\n{}\nstderr:\n{}",
        result.stdout, result.stderr
    );
}

/// For tests that want to inspect an arbitrary environment variable set
/// without inheriting ambient CFABRIC_* settings.
pub fn clean_env(cmd: &mut Command) {
    for (key, _) in std::env::vars_os() {
        if key.to_string_lossy().starts_with("CFABRIC_")
            || key.to_string_lossy().starts_with("CF_RUST_")
            || key.to_string_lossy().starts_with("CFPKG_")
        {
            cmd.env_remove(key);
        }
    }
}

pub fn os(s: &str) -> &OsStr {
    OsStr::new(s)
}


pub fn rustc() -> std::ffi::OsString {
    std::env::var_os("RUSTC").unwrap_or_else(|| "rustc".into())
}

pub fn cargo() -> std::ffi::OsString {
    std::env::var_os("CARGO").unwrap_or_else(|| "cargo".into())
}

#[derive(Debug, Clone)]
pub struct OracleRun {
    pub compiled: bool,
    pub compile_status: Option<i32>,
    pub compile_stderr: String,
    pub run_status: Option<i32>,
    pub stdout: String,
    pub stderr: String,
}

/// Compile a fixture with rustc and, on success, execute it. Used as the
/// semantic oracle for generated programs and compile-fail classification.
pub fn run_rustc_source(source: &str, args: &[&str]) -> OracleRun {
    let dir = tempfile::tempdir().expect("create oracle temp dir");
    let src = dir.path().join("main.rs");
    fs::write(&src, source).expect("write oracle source");
    let bin = dir.path().join("oracle-bin");
    let mut cmd = Command::new(rustc());
    cmd.arg("--edition=2021");
    cmd.args(args);
    cmd.arg(&src);
    cmd.arg("-o");
    cmd.arg(&bin);
    cmd.stdin(Stdio::null());
    let compile = cmd.output().expect("run rustc");
    if !compile.status.success() {
        return OracleRun {
            compiled: false,
            compile_status: compile.status.code(),
            compile_stderr: normalize(&String::from_utf8_lossy(&compile.stderr), dir.path()),
            run_status: None,
            stdout: String::new(),
            stderr: String::new(),
        };
    }
    let mut run = Command::new(&bin);
    run.stdin(Stdio::null());
    let output = run.output().expect("run oracle binary");
    OracleRun {
        compiled: true,
        compile_status: compile.status.code(),
        compile_stderr: normalize(&String::from_utf8_lossy(&compile.stderr), dir.path()),
        run_status: output.status.code(),
        stdout: normalize(&String::from_utf8_lossy(&output.stdout), dir.path()),
        stderr: normalize(&String::from_utf8_lossy(&output.stderr), dir.path()),
    }
}
