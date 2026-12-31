//! systema-bootlog — foreground boot-log viewer for the System A notify channel.
//!
//! System A broadcasts sd_notify-style `key=value` datagrams to every Unix
//! datagram socket in the notify directory (`/run/systema/notify` by default,
//! or `SYSTEMA_NOTIFY_DIR`).  This tool binds its own socket there before
//! System Init starts, prints the human-readable boot progress to stdout, and
//! exits once the requested target unit has started (or the timeout expires).
//!
//! It is intended to be run as the foreground command of a container entry
//! script: start systema-sysi in the background, run systema-bootlog in the
//! foreground so the terminal blocks while boot events scroll, then hand the
//! terminal to login/agetty.

use std::collections::BTreeMap;
use std::fs;
use std::io::{self, IsTerminal, Write};
use std::os::unix::fs::FileTypeExt;
use std::os::unix::net::UnixDatagram;
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

use anyhow::{bail, Context, Result};
use clap::Parser;

#[derive(Parser, Debug)]
#[command(
    name = "systema-bootlog",
    about = "Print System A boot progress events on the terminal",
    version
)]
struct Args {
    /// Notify socket path. A relative path is resolved inside the notify
    /// directory; defaults to <notify_dir>/bootlog.sock.
    #[arg(long)]
    socket: Option<PathBuf>,

    /// Exit successfully once this unit has started (empty = never exit on
    /// its own; use --follow to keep printing after it is reached).
    #[arg(long, default_value = "default.target")]
    wait_unit: String,

    /// Timeout in seconds waiting for --wait-unit (0 = wait forever).
    #[arg(long, default_value_t = 60)]
    timeout: u64,

    /// Exit after this many seconds with no notify events (0 = disabled).
    /// Useful as a fallback when the requested wait unit may not exist.
    #[arg(long, default_value_t = 0)]
    idle_exit: u64,

    /// Keep printing events after --wait-unit has been reached.
    #[arg(long)]
    follow: bool,

    /// Disable ANSI colors.
    #[arg(long)]
    no_color: bool,
}

struct SocketGuard {
    path: PathBuf,
}

impl Drop for SocketGuard {
    fn drop(&mut self) {
        let _ = fs::remove_file(&self.path);
    }
}

/// One parsed datagram: ordered `key=value` pairs from its non-empty lines.
fn parse_event(body: &[u8]) -> Vec<(String, String)> {
    let text = String::from_utf8_lossy(body);
    let mut pairs = Vec::new();
    for line in text.lines() {
        let line = line.trim();
        if line.is_empty() {
            continue;
        }
        if let Some((k, v)) = line.split_once('=') {
            pairs.push((k.trim().to_string(), v.trim().to_string()));
        }
    }
    pairs
}

fn paint(enabled: bool, code: &str, text: &str) -> String {
    if enabled {
        format!("\x1b[{code}m{text}\x1b[0m")
    } else {
        text.to_string()
    }
}

/// Render one notify datagram into zero or more output lines.
/// Returns the lines and whether the `wait_unit` was seen as started.
fn render_event(
    pairs: &[(String, String)],
    wait_unit: &str,
    color: bool,
) -> (Vec<String>, bool) {
    let kv: BTreeMap<&str, &str> = pairs
        .iter()
        .map(|(k, v)| (k.as_str(), v.as_str()))
        .collect();
    let mut lines = Vec::new();
    let mut reached = false;

    let status_tag = |ok: bool, color: bool| {
        if ok {
            paint(color, "32", "[  OK  ]")
        } else {
            paint(color, "31", "[ FAIL ]")
        }
    };

    if let Some(v) = kv.get("MANAGER_READY") {
        if *v == "1" {
            let mut line = format!("{} System A ready", status_tag(true, color));
            if let Some(status) = kv.get("STATUS") {
                line.push_str(&format!(" ({status})"));
            }
            lines.push(line);
        }
        return (lines, reached);
    }

    if let Some(worker) = kv.get("WORKER_READY") {
        lines.push(format!(
            "{} worker {} ready",
            status_tag(true, color),
            worker
        ));
        return (lines, reached);
    }

    if let Some(unit) = kv.get("UNIT_STARTED") {
        let failed = kv.get("RESULT").is_some_and(|r| *r != "success");
        if failed {
            lines.push(format!(
                "{} {} failed",
                status_tag(false, color),
                unit
            ));
        } else {
            lines.push(format!("{} started {}", status_tag(true, color), unit));
            if !wait_unit.is_empty() && *unit == wait_unit {
                reached = true;
            }
        }
        return (lines, reached);
    }

    if let Some(unit) = kv.get("UNIT_STARTING") {
        lines.push(format!(
            "{} starting {}",
            paint(color, "33", "[ .... ]"),
            unit
        ));
        return (lines, reached);
    }

    if let Some(unit) = kv.get("UNIT_STOPPING") {
        lines.push(format!(
            "{} stopping {}",
            paint(color, "33", "[ .... ]"),
            unit
        ));
        return (lines, reached);
    }

    if let Some(unit) = kv.get("UNIT_STOPPED") {
        lines.push(format!("{} stopped {}", status_tag(true, color), unit));
        return (lines, reached);
    }

    if let Some(status) = kv.get("STATUS") {
        lines.push(format!("{} {status}", paint(color, "36", "[ INFO ]")));
        return (lines, reached);
    }

    // Unknown event: show it verbatim so new System A event kinds are not
    // silently swallowed by the viewer.
    if !pairs.is_empty() {
        let text = pairs
            .iter()
            .map(|(k, v)| format!("{k}={v}"))
            .collect::<Vec<_>>()
            .join(" ");
        lines.push(format!("{} {text}", paint(color, "36", "[ INFO ]")));
    }
    (lines, reached)
}

/// The notify directory, matching `sysa::paths::Paths::notify_dir`:
/// `SYSTEMA_NOTIFY_DIR` overrides the FHS default.  Kept local so this
/// small frontend does not pull in the whole libsysa dependency tree.
fn notify_dir() -> PathBuf {
    PathBuf::from(
        std::env::var("SYSTEMA_NOTIFY_DIR").unwrap_or_else(|_| "/run/systema/notify".to_string()),
    )
}

fn resolve_socket(args: &Args) -> PathBuf {
    match &args.socket {
        Some(p) if p.is_absolute() => p.clone(),
        Some(p) => notify_dir().join(p),
        None => notify_dir().join("bootlog.sock"),
    }
}

fn bind_socket(path: &Path) -> Result<(UnixDatagram, SocketGuard)> {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent)
            .with_context(|| format!("cannot create notify directory {}", parent.display()))?;
    }
    if path.exists() {
        let meta = fs::symlink_metadata(path)?;
        if !meta.file_type().is_socket() {
            bail!("{} exists and is not a socket", path.display());
        }
        fs::remove_file(path)
            .with_context(|| format!("cannot remove stale socket {}", path.display()))?;
    }
    let sock = UnixDatagram::bind(path)
        .with_context(|| format!("cannot bind notify socket {}", path.display()))?;
    Ok((
        sock,
        SocketGuard {
            path: path.to_path_buf(),
        },
    ))
}

fn main() -> Result<()> {
    let args = Args::parse();
    let color = !args.no_color && io::stdout().is_terminal();
    let path = resolve_socket(&args);
    let (sock, _guard) = bind_socket(&path)?;
    sock.set_read_timeout(Some(Duration::from_millis(200)))
        .context("cannot set socket read timeout")?;

    let started = Instant::now();
    let deadline = if args.timeout == 0 {
        None
    } else {
        Some(started + Duration::from_secs(args.timeout))
    };
    let idle = if args.idle_exit == 0 {
        None
    } else {
        Some(Duration::from_secs(args.idle_exit))
    };
    let mut last_event = started;
    let mut stdout = io::stdout();
    let mut buf = [0u8; 4096];

    loop {
        match sock.recv(&mut buf) {
            Ok(n) => {
                let pairs = parse_event(&buf[..n]);
                let (lines, reached) = render_event(&pairs, &args.wait_unit, color);
                for line in lines {
                    writeln!(stdout, "{line}")?;
                }
                stdout.flush()?;
                last_event = Instant::now();
                if reached && !args.follow {
                    return Ok(());
                }
            }
            Err(e)
                if e.kind() == io::ErrorKind::WouldBlock
                    || e.kind() == io::ErrorKind::TimedOut =>
            {
                // Wake periodically so the timeout works without signals.
            }
            Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
            Err(e) => return Err(e).context("error receiving notify datagram"),
        }
        if let Some(idle) = idle {
            if !args.follow && last_event.elapsed() >= idle {
                return Ok(());
            }
        }
        if let Some(dl) = deadline {
            if !args.follow && Instant::now() >= dl {
                eprintln!(
                    "systema-bootlog: timed out waiting for {} after {}s",
                    args.wait_unit, args.timeout
                );
                return Ok(());
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_multiple_lines() {
        let p = parse_event(b"UNIT_STARTED=sshd.service\nRESULT=success\n");
        assert_eq!(
            p,
            vec![
                ("UNIT_STARTED".to_string(), "sshd.service".to_string()),
                ("RESULT".to_string(), "success".to_string()),
            ]
        );
    }

    #[test]
    fn unit_started_marks_wait_unit() {
        let p = parse_event(b"UNIT_STARTED=default.target\nRESULT=success\n");
        let (lines, reached) = render_event(&p, "default.target", false);
        assert!(reached);
        assert_eq!(lines, vec!["[  OK  ] started default.target"]);
    }

    #[test]
    fn failed_unit_is_not_reached() {
        let p = parse_event(b"UNIT_STARTED=default.target\nRESULT=failed\n");
        let (lines, reached) = render_event(&p, "default.target", false);
        assert!(!reached);
        assert_eq!(lines, vec!["[ FAIL ] default.target failed"]);
    }

    #[test]
    fn manager_ready_uses_status() {
        let p = parse_event(b"MANAGER_READY=1\nSTATUS=ipc-ready\n");
        let (lines, reached) = render_event(&p, "default.target", false);
        assert!(!reached);
        assert_eq!(lines, vec!["[  OK  ] System A ready (ipc-ready)"]);
    }

    #[test]
    fn unknown_event_is_preserved() {
        let p = parse_event(b"FOO=bar\n");
        let (lines, _) = render_event(&p, "default.target", false);
        assert_eq!(lines, vec!["[ INFO ] FOO=bar"]);
    }

    #[test]
    fn bind_replaces_stale_socket() {
        let dir = std::env::temp_dir().join(format!("sysa-bootlog-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let path = dir.join("bootlog.sock");
        let s1 = UnixDatagram::bind(&path).unwrap();
        drop(s1); // stale socket file stays on disk
        let (_sock, _guard) = bind_socket(&path).unwrap();
        assert!(path.exists());
        drop(_guard);
        assert!(!path.exists());
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn relative_socket_uses_notify_dir() {
        let args = Args {
            socket: Some(PathBuf::from("bootlog.sock")),
            wait_unit: "default.target".to_string(),
            timeout: 60,
            idle_exit: 0,
            follow: false,
            no_color: true,
        };
        assert_eq!(resolve_socket(&args), notify_dir().join("bootlog.sock"));
    }
}
