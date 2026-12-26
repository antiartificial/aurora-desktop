//! Read-only adapter for freedesktop application entries. Host applications run as ordinary
//! session processes and are intentionally kept separate from registry/domain-backed Aurora apps.

use std::{
    collections::{BTreeMap, HashSet},
    fs,
    io::Read,
    path::{Path, PathBuf},
    sync::{Mutex, OnceLock},
};

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HostApp {
    pub id: String,
    pub name: String,
    pub category: String,
    pub argv: Vec<String>,
    /// Desktop-entry `Path`, resolved during background discovery. Apps without a valid
    /// working directory inherit the compositor's session directory.
    pub working_dir: Option<PathBuf>,
    /// Desktop-entry `Terminal` requests a PTY-backed launch.
    pub terminal: bool,
}

#[derive(Clone, Debug)]
pub enum Catalog {
    Loading,
    Ready(Vec<HostApp>),
    Failed,
}

#[derive(Default)]
struct CatalogState {
    started: bool,
    result: Option<Catalog>,
}

static CATALOG: OnceLock<Mutex<CatalogState>> = OnceLock::new();

fn catalog_state() -> &'static Mutex<CatalogState> {
    CATALOG.get_or_init(|| Mutex::new(CatalogState::default()))
}

/// Start XDG application discovery once, away from the compositor's input and frame threads.
pub fn start_discovery() {
    begin_discovery(false);
}

/// Refresh the host-app catalog on a worker. An in-flight scan already observes the same XDG
/// roots, so a second request while loading is coalesced instead of starting redundant workers.
pub fn refresh_discovery() {
    begin_discovery(true);
}

fn begin_discovery(force: bool) {
    let state = catalog_state();
    {
        let mut state = state.lock().unwrap_or_else(|p| p.into_inner());
        if !force && state.started {
            return;
        }
        if force && matches!(state.result.as_ref(), Some(Catalog::Loading)) {
            return;
        }
        state.started = true;
        state.result = Some(Catalog::Loading);
    }
    let state = CATALOG.get().expect("catalog initialized");
    if std::thread::Builder::new()
        .name("host-app-catalog".into())
        .spawn(move || {
            let apps = discover();
            let mut state = state.lock().unwrap_or_else(|p| p.into_inner());
            state.result = Some(Catalog::Ready(apps));
        })
        .is_err()
    {
        let mut state = catalog_state().lock().unwrap_or_else(|p| p.into_inner());
        state.result = Some(Catalog::Failed);
    }
}

/// A cheap snapshot for the menu. Catalog discovery never runs on the calling thread.
pub fn snapshot() -> Catalog {
    let mut state = catalog_state().lock().unwrap_or_else(|p| p.into_inner());
    match state.result.clone() {
        Some(catalog) => catalog,
        None => {
            state.result = Some(Catalog::Loading);
            Catalog::Loading
        }
    }
}

pub fn discovery_finished() -> bool {
    let state = catalog_state().lock().unwrap_or_else(|p| p.into_inner());
    matches!(
        state.result.as_ref(),
        Some(Catalog::Ready(_) | Catalog::Failed)
    )
}

const MAX_ENTRIES: usize = 1024;
const MAX_DEPTH: usize = 8;
const MAX_DESKTOP_BYTES: u64 = 1024 * 1024;

fn data_dirs() -> Vec<PathBuf> {
    let mut out = Vec::new();
    if let Some(home) = std::env::var_os("XDG_DATA_HOME").filter(|v| !v.is_empty()) {
        out.push(PathBuf::from(home).join("applications"));
    } else if let Some(home) = std::env::var_os("HOME") {
        out.push(PathBuf::from(home).join(".local/share/applications"));
    }
    let dirs =
        std::env::var_os("XDG_DATA_DIRS").unwrap_or_else(|| "/usr/local/share:/usr/share".into());
    for dir in std::env::split_paths(&dirs) {
        out.push(dir.join("applications"));
    }
    out
}

fn desktop_files(root: &Path, dir: &Path, depth: usize, out: &mut Vec<PathBuf>) {
    if depth > MAX_DEPTH || out.len() >= MAX_ENTRIES {
        return;
    }
    let Ok(entries) = fs::read_dir(dir) else {
        return;
    };
    for entry in entries.flatten() {
        if out.len() >= MAX_ENTRIES {
            break;
        }
        let path = entry.path();
        let Ok(kind) = entry.file_type() else {
            continue;
        };
        if kind.is_dir() {
            desktop_files(root, &path, depth + 1, out);
        } else if kind.is_file() && path.extension().is_some_and(|ext| ext == "desktop") {
            if let Ok(relative) = path.strip_prefix(root) {
                out.push(relative.to_path_buf());
            }
        }
    }
}

fn bool_key(keys: &BTreeMap<String, String>, key: &str) -> bool {
    keys.get(key)
        .is_some_and(|v| v.eq_ignore_ascii_case("true"))
}

fn decode_desktop_string(value: &str) -> Option<String> {
    let mut out = String::with_capacity(value.len());
    let mut chars = value.chars();
    while let Some(c) = chars.next() {
        if c != '\\' {
            out.push(c);
            continue;
        }
        out.push(match chars.next()? {
            's' => ' ',
            'n' => '\n',
            't' => '\t',
            'r' => '\r',
            '\\' => '\\',
            _ => return None,
        });
    }
    Some(out)
}

fn visible_on_desktop(keys: &BTreeMap<String, String>) -> bool {
    let current: HashSet<String> = std::env::var("XDG_CURRENT_DESKTOP")
        .unwrap_or_default()
        .split(':')
        .filter(|s| !s.is_empty())
        .map(str::to_ascii_lowercase)
        .collect();
    let list = |key: &str| {
        keys.get(key)
            .map(|v| {
                v.split(';')
                    .filter(|s| !s.is_empty())
                    .map(str::to_ascii_lowercase)
                    .collect::<HashSet<_>>()
            })
            .unwrap_or_default()
    };
    let only = list("OnlyShowIn");
    let denied = list("NotShowIn");
    (only.is_empty() || !current.is_disjoint(&only)) && current.is_disjoint(&denied)
}

fn executable_exists(command: &str) -> bool {
    let path = Path::new(command);
    use std::os::unix::fs::PermissionsExt;
    let executable = |p: &Path| {
        fs::metadata(p).is_ok_and(|m| m.is_file() && m.permissions().mode() & 0o111 != 0)
    };
    if path.components().count() > 1 {
        return executable(path);
    }
    std::env::var_os("PATH")
        .is_some_and(|paths| std::env::split_paths(&paths).any(|p| executable(&p.join(command))))
}

/// Tokenize the desktop-entry Exec grammar (quotes and escapes, never a shell). Field codes that
/// need a file/URL selection are removed because this action launches the app without a document.
fn exec_argv(exec: &str, name: &str, icon: &str, desktop_file: &str) -> Option<Vec<String>> {
    let mut words = Vec::<String>::new();
    let mut word = String::new();
    let mut quoted = false;
    let mut started = false;
    let mut drop_word = false;
    let mut chars = exec.chars().peekable();
    while let Some(c) = chars.next() {
        // File/URL fields are intentionally omitted for a no-document launch. They must be a
        // complete, unquoted argument; silently dropping a surrounding option changes the command.
        if drop_word {
            if c.is_whitespace() && !quoted {
                word.clear();
                started = false;
                drop_word = false;
                continue;
            }
            return None;
        }
        match c {
            '"' => {
                quoted = !quoted;
                started = true;
            }
            '\\' => {
                let next = chars.next()?;
                if quoted && !matches!(next, '"' | '\\' | '`' | '$') {
                    return None;
                }
                word.push(next);
                started = true;
            }
            c if c.is_whitespace() && !quoted => {
                if started && !drop_word {
                    words.push(std::mem::take(&mut word));
                }
                word.clear();
                started = false;
                drop_word = false;
            }
            '%' => {
                let code = chars.next()?;
                match code {
                    '%' => {
                        word.push('%');
                        started = true;
                    }
                    'c' => {
                        word.push_str(name);
                        started = true;
                    }
                    'k' => {
                        word.push_str(desktop_file);
                        started = true;
                    }
                    'i' => {
                        if started
                            || quoted
                            || chars.peek().is_some_and(|next| !next.is_whitespace())
                        {
                            return None;
                        }
                        if !icon.is_empty() {
                            words.push("--icon".into());
                            words.push(icon.into());
                        }
                    }
                    'f' | 'F' | 'u' | 'U' => {
                        if started
                            || quoted
                            || !word.is_empty()
                            || chars.peek().is_some_and(|next| !next.is_whitespace())
                        {
                            return None;
                        }
                        started = true;
                        drop_word = true;
                    }
                    _ => return None,
                }
            }
            _ => {
                word.push(c);
                started = true;
            }
        }
    }
    if quoted {
        return None;
    }
    if started && !drop_word {
        words.push(word);
    }
    if words.is_empty() || words[0].is_empty() {
        return None;
    }
    Some(words)
}

fn desktop_keys(path: &Path) -> Option<BTreeMap<String, String>> {
    let mut file = fs::File::open(path).ok()?;
    if file.metadata().ok()?.len() > MAX_DESKTOP_BYTES {
        return None;
    }
    let mut contents = String::new();
    file.by_ref()
        .take(MAX_DESKTOP_BYTES + 1)
        .read_to_string(&mut contents)
        .ok()?;
    if contents.len() as u64 > MAX_DESKTOP_BYTES {
        return None;
    }
    let mut in_app = false;
    let mut saw_app = false;
    let mut keys = BTreeMap::<String, String>::new();
    for line in contents.lines().map(str::trim) {
        if line.starts_with('#') || line.is_empty() {
            continue;
        }
        if line.starts_with('[') && line.ends_with(']') {
            in_app = line == "[Desktop Entry]";
            saw_app |= in_app;
            continue;
        }
        if !in_app {
            continue;
        }
        if let Some((key, value)) = line.split_once('=') {
            // Locale-specific names are deliberately ignored for stable inventory ordering.
            let key = key.trim();
            if !key.contains('[') {
                // Exec has its own quoting and backslash grammar; other string keys use the
                // desktop-entry escapes (notably `\s` in names with spaces).
                let value = if key == "Exec" {
                    value.trim().to_owned()
                } else {
                    decode_desktop_string(value.trim())?
                };
                keys.insert(key.into(), value);
            }
        }
    }
    saw_app.then_some(keys)
}

fn parse_desktop_keys(keys: &BTreeMap<String, String>, path: &Path, id: &str) -> Option<HostApp> {
    if keys.get("Type").is_some_and(|v| v != "Application")
        || bool_key(&keys, "Hidden")
        || bool_key(&keys, "NoDisplay")
        || !visible_on_desktop(&keys)
    {
        return None;
    }
    let name = keys.get("Name")?.clone();
    let exec = keys.get("Exec")?;
    if name.is_empty() {
        return None;
    }
    if let Some(try_exec) = keys.get("TryExec") {
        if !try_exec.is_empty() && !executable_exists(try_exec) {
            return None;
        }
    }
    let argv = exec_argv(
        exec,
        &name,
        keys.get("Icon").map(String::as_str).unwrap_or(""),
        &path.to_string_lossy(),
    )?;
    if !executable_exists(&argv[0]) {
        return None;
    }
    // Desktop entries may depend on their declared working directory for relative assets or
    // configuration. Resolve it off the compositor thread and ignore stale/non-directory values.
    let working_dir = keys
        .get("Path")
        .filter(|value| Path::new(value).is_absolute())
        .and_then(|value| fs::canonicalize(value).ok())
        .filter(|value| value.is_dir());
    let categories = keys
        .get("Categories")
        .map(|v| v.split(';').collect::<HashSet<_>>())
        .unwrap_or_default();
    // Prefer one predictable top-level category even when an entry declares several. The order
    // follows the desktop menu taxonomy, and unknown/vendor categories remain available as Other.
    let category = [
        ("AudioVideo", "Audio & Video"),
        ("Development", "Development"),
        ("Education", "Education"),
        ("Game", "Games"),
        ("Graphics", "Graphics"),
        ("Network", "Internet"),
        ("Office", "Office"),
        ("Science", "Science"),
        ("Settings", "Settings"),
        ("System", "System"),
        ("Utility", "Utilities"),
    ]
    .into_iter()
    .find(|(key, _)| categories.contains(key))
    .map(|(_, label)| label)
    .unwrap_or("Other");
    Some(HostApp {
        id: id.into(),
        name,
        category: category.into(),
        argv,
        working_dir,
        terminal: bool_key(keys, "Terminal"),
    })
}

/// Discover the user's effective host-app set. Higher-priority XDG directories override lower
/// entries by desktop-file ID, including Hidden=true tombstones.
pub fn discover() -> Vec<HostApp> {
    let mut chosen = BTreeMap::<String, Option<HostApp>>::new();
    for root in data_dirs() {
        let mut files = Vec::new();
        desktop_files(&root, &root, 0, &mut files);
        files.sort();
        for relative in files {
            let id = relative.to_string_lossy().replace('/', "-");
            if chosen.contains_key(&id) {
                continue;
            }
            let path = root.join(&relative);
            let Some(keys) = desktop_keys(&path) else {
                continue;
            };
            // Any valid higher-priority desktop entry overrides the same ID below, including
            // Hidden, NoDisplay, and entries whose command is unavailable or unsupported.
            let app = parse_desktop_keys(&keys, &path, &id);
            chosen.insert(id, app);
        }
    }
    let mut apps: Vec<_> = chosen.into_values().flatten().collect();
    apps.sort_by(|a, b| {
        a.name
            .to_lowercase()
            .cmp(&b.name.to_lowercase())
            .then(a.id.cmp(&b.id))
    });
    apps
}

/// Launch a parsed argv directly. Desktop-entry text never passes through a shell.
pub fn launch(
    argv: &[String],
    working_dir: Option<&Path>,
    terminal: Option<&str>,
) -> std::io::Result<std::process::Child> {
    let (program, args) = argv.split_first().ok_or_else(|| {
        std::io::Error::new(std::io::ErrorKind::InvalidInput, "empty desktop command")
    })?;
    let mut command = if let Some(terminal) = terminal {
        let mut command = std::process::Command::new(terminal);
        command.arg("-e").arg(program).args(args);
        command
    } else {
        let mut command = std::process::Command::new(program);
        command.args(args);
        command
    };
    command.stdin(std::process::Stdio::null());
    // The compositor's process environment comes from its parent desktop. Host-app children
    // should still open inside this Aurora session: its WAYLAND_DISPLAY already names our
    // nested socket, while DISPLAY must name our own XWayland (when enabled), never outer KDE's
    // X server. Advertise Wayland when Aurora has no XWayland server.
    command.env("XDG_SESSION_TYPE", "wayland");
    if let Some(display) = std::env::var_os("AURORA_NESTED_X11_DISPLAY") {
        command.env("DISPLAY", display);
    } else {
        command.env_remove("DISPLAY");
        // A KDE/X11 parent can force toolkit backends even after DISPLAY is removed. Clear
        // those overrides so GTK, Qt, SDL, and EGL select the nested Wayland session instead
        // of failing to connect to the host's X server or opening outside Aurora.
        command.env_remove("GDK_BACKEND");
        command.env_remove("QT_QPA_PLATFORM");
        command.env_remove("SDL_VIDEODRIVER");
        command.env_remove("EGL_PLATFORM");
    }
    if let Some(directory) = working_dir {
        command.current_dir(directory);
    }
    command.spawn()
}
