//! Drives a real browser through this layer. It opens a window, takes the
//! focus and moves the pointer, so it is ignored and also does nothing unless
//! `REB_DESKTOP_TESTS=1`. Run it on a machine nobody is using, such as a CI
//! runner. `REB_DESKTOP_BROWSER` names another Chromium than Edge.
use super::*;
use crate::browser_page::{History, PageRequest};
use crate::native_screen::{Format, ShotRequest};
use serde_json::{Value, json};
use std::{
    io::{Read, Write},
    net::TcpListener,
    process::{Child, Command},
};

const PAGE: &str = r#"<!doctype html><title>Probe Page</title><h1>Probe heading</h1>
<p><button>Press me</button> <label><input type=checkbox> Check box</label>
<input aria-label="Name field" value="abc"></p>
<p><button onclick="confirm('Are you sure?')">Ask</button>
<a href="two.html">Go to two</a></p>"#;
const SECOND: &str = "<!doctype html><title>Second</title><h1>Second page</h1>";

struct Browser(Child);
impl Drop for Browser {
    fn drop(&mut self) {
        let _ = self.0.kill();
        let _ = self.0.wait();
    }
}

fn serve() -> u16 {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    std::thread::spawn(move || {
        for stream in listener.incoming().flatten() {
            std::thread::spawn(move || {
                let mut stream = stream;
                let mut request = [0; 4096];
                let length = stream.read(&mut request).unwrap_or(0);
                let body = if request[..length].starts_with(b"GET /two.html") {
                    SECOND
                } else {
                    PAGE
                };
                let _ = write!(
                    stream,
                    "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
                    body.len()
                );
            });
        }
    });
    port
}

fn until() -> Instant {
    Instant::now() + Duration::from_secs(20)
}

/// Asks again until the answer is the wanted one.
fn wait_for(
    pid: i32,
    what: &str,
    mut ask: impl FnMut() -> Result<Value>,
    wanted: impl Fn(&Value) -> bool,
) {
    // The first start of a browser on a new machine takes the longest.
    let deadline = Instant::now() + Duration::from_secs(120);
    loop {
        let last = match ask() {
            Ok(value) if wanted(&value) => return,
            Ok(value) => value.to_string(),
            Err(error) => error.to_string(),
        };
        if Instant::now() >= deadline {
            print_boxes(pid);
            panic!("{what}: {last}");
        }
        sleep(Duration::from_millis(500));
    }
}

/// What the browser shows outside its pages, for a failure on a machine nobody
/// can look at.
fn print_boxes(pid: i32) {
    fn walk(node: &El, depth: usize) {
        eprintln!(
            "{:indent$}{:?} class={:?} role={:?} id={:?} name={:?}",
            "",
            node.kind().map(|kind| kind.0),
            node.class(),
            node.aria_role(),
            node.id(),
            node.name(),
            indent = depth * 2
        );
        if depth < 14 && node.kind() != Some(UIA_DocumentControlTypeId) {
            for child in node.children() {
                walk(&child, depth + 1);
            }
        }
    }
    for window in browser_windows(pid) {
        if let Some(element) = element_of(window) {
            walk(&element, 0);
        }
    }
    if let Ok((_, window)) = browser(pid) {
        let hosts = find_page(window, None).map(|page| crate::browser_page::page_hosts(page, None));
        eprintln!("hosts of the page: {hosts:?}");
    }
}

#[test]
#[ignore = "opens a browser and moves the pointer; needs REB_DESKTOP_TESTS=1"]
fn drives_a_real_browser() {
    if !desktop_allowed() {
        eprintln!("skipped: set REB_DESKTOP_TESTS=1 on a machine nobody is using");
        return;
    }
    let binary = std::env::var("REB_DESKTOP_BROWSER").unwrap_or_else(|_| {
        r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe".to_owned()
    });
    let url = format!("http://127.0.0.1:{}/", serve());
    let profile = tempfile::tempdir().unwrap();
    let browser = Browser(
        Command::new(binary)
            .arg(format!("--user-data-dir={}", profile.path().display()))
            .args([
                "--no-first-run",
                "--no-default-browser-check",
                "--disable-sync",
                "--disable-features=CalculateNativeWinOcclusion",
            ])
            .arg(&url)
            .spawn()
            .unwrap(),
    );
    let pid = browser.0.id() as i32;
    wait_for(
        pid,
        "the page",
        || tabs(pid),
        |tabs| tabs["active_title"] == "Probe Page",
    );

    let request = PageRequest {
        snapshot_id: None,
        offset: 0,
        limit: 60,
        page_text: true,
    };
    let page = snapshot(pid, &request).unwrap();
    let nodes = page["nodes"].as_array().unwrap();
    let field = nodes
        .iter()
        .find(|node| node["name"] == "Name field")
        .expect("the text field is listed");
    let act = |action: Value| {
        crate::native_input::act(pid, &action, Surface::Browser, until())
            .unwrap_or_else(|error| panic!("{action}: {error}"))
    };
    let ticked = act(json!({"action":"click","name":"Check box","role":"checkbox"}));
    assert_eq!(ticked["checked"], true, "{ticked}");
    let typed = act(json!({"action":"type","ref":field["ref"],"text":"hello world","clear":true}));
    assert_eq!(typed["field_characters"], 11, "{typed}");
    act(json!({"action":"press","key":"Tab"}));

    let layout = screen_layout(pid, true).unwrap();
    let shot = crate::native_screen::capture(
        pid,
        &layout,
        &ShotRequest {
            max_width: 1024,
            format: Format::Png,
            refs: true,
        },
    )
    .unwrap();
    assert!(shot.bytes.starts_with(b"\x89PNG"));

    act(json!({"action":"click","name":"Ask"}));
    wait_for(
        pid,
        "the confirm dialog",
        || Ok(json!(dialog(pid)?)),
        |dialog| dialog["kind"] == "confirm",
    );
    answer_dialog(pid, false, None, until()).unwrap();

    act(json!({"action":"click","name":"Go to two"}));
    let titled = |title: &'static str| move |tabs: &Value| tabs["active_title"] == title;
    wait_for(pid, "the second page", || tabs(pid), titled("Second"));
    history(pid, History::Back, until()).unwrap();
    wait_for(pid, "back", || tabs(pid), titled("Probe Page"));
    history(pid, History::Forward, until()).unwrap();
    wait_for(pid, "forward", || tabs(pid), titled("Second"));
    history(pid, History::Reload, until()).unwrap();
    wait_for(pid, "reload", || tabs(pid), titled("Second"));
}
