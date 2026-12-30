//! Finds the launcher and helper set that belong with this `reb-api` build:
//! an operator override, the packaged app, or a checkout build.

use std::path::{Path, PathBuf};

/// The launcher and helper set that belong with this `reb-api` build.
pub(super) struct Kit {
    pub(super) script: PathBuf,
    pub(super) env: Vec<(&'static str, PathBuf)>,
    /// The session root of this build, used when the caller names none.
    pub(super) own_root: Option<PathBuf>,
    /// Where browser profiles of this build's own root keep their cache.
    pub(super) browser_cache: Option<PathBuf>,
    pub(super) brave: Option<PathBuf>,
}

impl Kit {
    /// The path the launcher would be given under this name: the kit's own, else
    /// the environment's.
    pub(super) fn named(&self, name: &str) -> Option<PathBuf> {
        let own = self.env.iter().find(|(known, _)| *known == name);
        own.map(|(_, path)| path.clone()).or_else(|| {
            std::env::var_os(name)
                .filter(|path| !path.is_empty())
                .map(PathBuf::from)
        })
    }

    /// The backend the launcher runs, with its default from `options.sh`.
    pub(super) fn backend(&self) -> PathBuf {
        self.named("REB_ORIGIN_TRACE_BACKEND").unwrap_or_else(|| {
            #[cfg(windows)]
            {
                // The backend this program was built or packaged with.
                let beside = std::env::current_exe()
                    .ok()
                    .map(|program| program.with_file_name("origin-trace-backend.exe"))
                    .filter(|path| path.is_file());
                if let Some(path) = beside {
                    return path;
                }
            }
            let root = self.script.parent().and_then(Path::parent);
            root.unwrap_or(Path::new(""))
                .join("apps/origin-trace-backend/target/debug/origin-trace-backend")
        })
    }
}

pub(super) fn home() -> Result<PathBuf, String> {
    crate::platform::home_dir()
        .map(PathBuf::from)
        .ok_or_else(|| "HOME is required to start a live session".into())
}

/// The session root of the packaged app.
pub(super) fn app_root(home: &Path) -> PathBuf {
    // As run-live-session.ps1 names it.
    #[cfg(windows)]
    if let Some(data) = std::env::var_os("LOCALAPPDATA") {
        return PathBuf::from(data).join(r"Origin Trace\sessions\live");
    }
    home.join("Library/Application Support/Origin Trace/sessions/live")
}

pub(super) fn kit() -> Result<Kit, String> {
    let executable = std::env::current_exe()
        .and_then(|path| path.canonicalize())
        .map_err(|error| format!("Cannot locate this reb-api build: {error}"))?;
    let directory = executable
        .parent()
        .ok_or("Cannot locate this reb-api build")?;
    if let Some(script) = std::env::var_os("REB_LIVE_SESSION_SCRIPT") {
        return Ok(Kit {
            script: PathBuf::from(script),
            env: Vec::new(),
            own_root: None,
            browser_cache: None,
            brave: None,
        });
    }
    #[cfg(windows)]
    if let Some(kit) = windows_kit(directory) {
        return Ok(kit);
    }
    // Packaged: <App>.app/Contents/MacOS/OriginTraceAPI beside the helpers.
    let resources = directory.join("../Resources/run-live-session.sh");
    if directory.ends_with("Contents/MacOS") && resources.is_file() {
        let bundle = directory
            .parent()
            .and_then(Path::parent)
            .ok_or("Cannot locate the Origin Trace app bundle")?
            .to_path_buf();
        let home = home()?;
        let helper = |name: &str| directory.join(name);
        let sibling = bundle
            .parent()
            .map(|parent| {
                parent
                    .join("Brave Browser Development.app/Contents/MacOS/Brave Browser Development")
            })
            .filter(|path| path.is_file());
        return Ok(Kit {
            script: resources,
            env: vec![
                ("REB_BROKER_BINARY", helper("OriginTraceEventBroker")),
                (
                    "REB_ARTIFACT_RECEIVER_BINARY",
                    helper("OriginTraceArtifactReceiver"),
                ),
                ("REB_RECORDER_BINARY", helper("OriginTraceRecorder")),
                (
                    "REB_RECORDING_VERIFY_BINARY",
                    helper("OriginTraceRecordingVerify"),
                ),
                ("REB_DECODER_BINARY", helper("OriginTraceDecoder")),
                ("REB_DEOBFUSCATOR_WORKER", helper("OriginTraceDeobfuscator")),
                ("REB_ORIGIN_TRACE_BACKEND", helper("OriginTraceBackend")),
                ("REB_VM_ANALYZER", helper("OriginTraceVMAnalyzer")),
                ("REB_ORIGIN_TRACE_APP", bundle),
            ],
            own_root: Some(app_root(&home)),
            browser_cache: Some(home.join("Library/Caches/Origin Trace/sessions/live")),
            brave: sibling,
        });
    }
    // Checkout: apps/origin-trace-backend/target/<profile>/reb-api.
    for ancestor in directory.ancestors().take(6) {
        let script = ancestor.join("scripts/run-live-session.sh");
        if script.is_file() && ancestor.join("AGENTS.md").is_file() {
            return Ok(Kit {
                script,
                env: Vec::new(),
                own_root: Some(ancestor.join("build/sessions/live")),
                browser_cache: None,
                brave: None,
            });
        }
    }
    Err("No run-live-session.sh belongs with this reb-api build. Use the reb-api inside Origin Trace.app or a checkout build, or set REB_LIVE_SESSION_SCRIPT to a launcher with its live-session folder beside it.".into())
}

/// The Windows package (`bin` beside the launcher) or a checkout build.
#[cfg(windows)]
fn windows_kit(directory: &Path) -> Option<Kit> {
    const PACKAGED: &str = "run-live-session.ps1";
    const CHECKOUT: &str = "scripts/windows/run-live-session.ps1";
    let data = std::env::var_os("LOCALAPPDATA").map(PathBuf::from);
    if let Some(root) = crate::config::windows_package_root()
        && root.join(PACKAGED).is_file()
    {
        let home = home().ok()?;
        return Some(Kit {
            script: root.join(PACKAGED),
            env: Vec::new(),
            own_root: Some(app_root(&home)),
            browser_cache: data.map(|data| data.join(r"Origin Trace\cache\sessions\live")),
            brave: Some(root.join(r"browser\brave.exe")).filter(|path| path.is_file()),
        });
    }
    let root = directory.ancestors().take(6).find(|ancestor| {
        ancestor.join(CHECKOUT).is_file() && ancestor.join("AGENTS.md").is_file()
    })?;
    Some(Kit {
        script: root.join(CHECKOUT),
        env: Vec::new(),
        own_root: Some(root.join(r"build\sessions\live")),
        browser_cache: None,
        brave: None,
    })
}
