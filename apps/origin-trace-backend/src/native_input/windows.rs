//! The Windows layer: UI Automation and `SendInput`.
//!
//! The code that lists tabs, answers dialogs, takes snapshots and runs an
//! input is the macOS one (`mac/`), which names what it wants of an element
//! by the accessibility names of macOS. `Ax` answers those names from UI
//! Automation, so the same checks hold on both.
use super::steps::{Live, out_of_time, unsent};
use super::*;
use crate::browser_page::{History, PageState};
use std::{
    sync::OnceLock,
    thread::sleep,
    time::{Duration, Instant},
};
use windows::Win32::{
    Foundation::{HWND as ComHwnd, POINT as ComPoint},
    System::{
        Com::{CLSCTX_INPROC_SERVER, COINIT_MULTITHREADED, CoCreateInstance, CoInitializeEx},
        Ole::{SafeArrayDestroy, SafeArrayGetElement, SafeArrayGetLBound, SafeArrayGetUBound},
    },
    UI::Accessibility::*,
};
use windows::core::BSTR;
use windows_sys::Win32::{
    Foundation::{HWND, LPARAM, POINT},
    System::Threading::{AttachThreadInput, GetCurrentThreadId},
    UI::{
        HiDpi::{DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2, SetProcessDpiAwarenessContext},
        Input::KeyboardAndMouse::*,
        WindowsAndMessaging::*,
    },
};

#[path = "windows/desk.rs"]
mod desk;
#[cfg(test)]
#[path = "windows/desktop_tests.rs"]
mod desktop_tests;
#[path = "mac/dialog.rs"]
mod dialog;
#[path = "mac/input.rs"]
mod input;
#[path = "mac/snapshot.rs"]
mod snapshot;
#[path = "mac/tabs.rs"]
mod tabs;

pub use dialog::{dialog, refuse_under_dialog};
pub use input::act;
pub use snapshot::{screen_layout, snapshot};
pub use tabs::{
    act_watching_tabs, answer_dialog, close_tab, history, opened, opening, sight, switch_tab, tabs,
};

const AX_SUCCESS: i32 = 0;
const AX_FAILED: i32 = -1;
/// The most of one text that is read, in UTF-16 units.
const TEXT_UNITS: i32 = 1 << 22;

/// Text given to `Ax::set`, in the shape the shared code passes it.
struct Cf(String);
fn cfstr(text: &str) -> Cf {
    Cf(text.to_owned())
}

// ---- UI Automation --------------------------------------------------------

struct Uia {
    automation: IUIAutomation,
    walker: IUIAutomationTreeWalker,
}
// Interfaces of the multithreaded apartment are called from any of its
// threads, and every thread that calls joins it first.
unsafe impl Send for Uia {}
unsafe impl Sync for Uia {}

static UIA: OnceLock<Option<Uia>> = OnceLock::new();

fn join_apartment() {
    thread_local! {
        static JOINED: () = {
            // SAFETY: joins this thread; a thread that already joined another
            // apartment keeps it and the calls are marshalled.
            let _ = unsafe { CoInitializeEx(None, COINIT_MULTITHREADED) };
        };
    }
    JOINED.with(|_| ());
}

fn load() -> Option<Uia> {
    join_apartment();
    // SAFETY: documented COM activation of the system's automation object.
    unsafe {
        // Without it frames and the pointer are in scaled units that differ
        // from one screen to the next.
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        let automation: IUIAutomation =
            CoCreateInstance(&CUIAutomation8, None, CLSCTX_INPROC_SERVER).ok()?;
        let walker = automation.ControlViewWalker().ok()?;
        Some(Uia { automation, walker })
    }
}

/// Only called after `ready` has succeeded.
fn uia() -> &'static Uia {
    join_apartment();
    UIA.get()
        .and_then(Option::as_ref)
        .expect("UI Automation is loaded before use")
}

#[derive(Clone)]
struct El(IUIAutomationElement);
// See `Uia`.
unsafe impl Send for El {}

fn text_of(value: windows::core::Result<BSTR>) -> Option<String> {
    value.ok().map(|text| text.to_string())
}

/// The numbers of a one-dimensional array, which is freed.
unsafe fn array<T: Copy + Default>(
    array: *mut windows::Win32::System::Com::SAFEARRAY,
) -> Vec<T> {
    if array.is_null() {
        return Vec::new();
    }
    let mut values = Vec::new();
    // SAFETY: the caller hands over an array of `T`.
    unsafe {
        if let (Ok(low), Ok(high)) = (SafeArrayGetLBound(array, 1), SafeArrayGetUBound(array, 1)) {
            for index in low..=high.min(low.saturating_add(4095)) {
                let mut value = T::default();
                if SafeArrayGetElement(array, &index, (&mut value as *mut T).cast()).is_ok() {
                    values.push(value);
                }
            }
        }
        let _ = SafeArrayDestroy(array);
    }
    values
}

impl El {
    fn pattern<T: windows::core::Interface>(&self, id: UIA_PATTERN_ID) -> Option<T> {
        unsafe { self.0.GetCurrentPatternAs::<T>(id).ok() }
    }
    fn kind(&self) -> Option<UIA_CONTROLTYPE_ID> {
        unsafe { self.0.CurrentControlType().ok() }
    }
    fn name(&self) -> String {
        text_of(unsafe { self.0.CurrentName() }).unwrap_or_default()
    }
    fn class(&self) -> String {
        text_of(unsafe { self.0.CurrentClassName() }).unwrap_or_default()
    }
    fn id(&self) -> String {
        text_of(unsafe { self.0.CurrentAutomationId() }).unwrap_or_default()
    }
    fn aria_role(&self) -> String {
        text_of(unsafe { self.0.CurrentAriaRole() }).unwrap_or_default()
    }
    /// One `name=value` pair of the ARIA properties.
    fn aria(&self, name: &str) -> Option<String> {
        text_of(unsafe { self.0.CurrentAriaProperties() })?
            .split(';')
            .find_map(|pair| {
                let (key, value) = pair.split_once('=')?;
                (key == name).then(|| value.to_owned())
            })
    }
    fn password(&self) -> bool {
        unsafe { self.0.CurrentIsPassword() }.is_ok_and(|secret| secret.as_bool())
    }
    fn frame(&self) -> Option<Rect> {
        let place = unsafe { self.0.CurrentBoundingRectangle() }.ok()?;
        // An element that is not on screen has no place, or an empty one at
        // the origin.
        let width = f64::from(place.right) - f64::from(place.left);
        let height = f64::from(place.bottom) - f64::from(place.top);
        if width < 0.0 || height < 0.0 || (width == 0.0 && height == 0.0) || width > 1e7 {
            return None;
        }
        Some(Rect {
            x: f64::from(place.left),
            y: f64::from(place.top),
            width,
            height,
        })
    }
    fn value(&self) -> Option<String> {
        let pattern: IUIAutomationValuePattern = self.pattern(UIA_ValuePatternId)?;
        text_of(unsafe { pattern.CurrentValue() })
    }
    fn selected(&self) -> Option<bool> {
        let pattern: IUIAutomationSelectionItemPattern = self.pattern(UIA_SelectionItemPatternId)?;
        unsafe { pattern.CurrentIsSelected() }
            .ok()
            .map(|selected| selected.as_bool())
    }
    fn toggled(&self) -> Option<bool> {
        let pattern: IUIAutomationTogglePattern = self.pattern(UIA_TogglePatternId)?;
        unsafe { pattern.CurrentToggleState() }
            .ok()
            .map(|state| state == ToggleState_On)
    }
    fn first_child(&self) -> Option<El> {
        unsafe { uia().walker.GetFirstChildElement(&self.0) }.ok().map(El)
    }
    fn next(&self) -> Option<El> {
        unsafe { uia().walker.GetNextSiblingElement(&self.0) }.ok().map(El)
    }
    fn children(&self) -> Vec<El> {
        let mut children = Vec::new();
        let mut child = self.first_child();
        while let Some(one) = child
            && children.len() < 4096
        {
            child = one.next();
            children.push(one);
        }
        children
    }
    fn parent(&self) -> Option<El> {
        unsafe { uia().walker.GetParentElement(&self.0) }.ok().map(El)
    }
    fn runtime_id(&self) -> Vec<i32> {
        match unsafe { self.0.GetRuntimeId() } {
            // SAFETY: a runtime id is an array of integers that we own.
            Ok(id) => unsafe { array::<i32>(id) },
            Err(_) => Vec::new(),
        }
    }
    fn process(&self) -> Option<i32> {
        unsafe { self.0.CurrentProcessId() }.ok()
    }
}

// ---- windows ---------------------------------------------------------------

fn window_class(window: HWND) -> String {
    let mut buffer = [0u16; 128];
    let length = unsafe { GetClassNameW(window, buffer.as_mut_ptr(), buffer.len() as i32) };
    String::from_utf16_lossy(&buffer[..length.max(0) as usize])
}

fn process_of(window: HWND) -> i32 {
    let mut pid = 0;
    unsafe { GetWindowThreadProcessId(window, &mut pid) };
    pid as i32
}

unsafe extern "system" fn gather(window: HWND, list: LPARAM) -> i32 {
    // SAFETY: `list` is the vector of the caller, alive for the enumeration.
    unsafe { (*(list as *mut Vec<HWND>)).push(window) };
    1
}

/// The top-level windows on screen, the one in front first.
fn all_windows() -> Vec<HWND> {
    let mut found: Vec<HWND> = Vec::new();
    unsafe { EnumWindows(Some(gather), (&mut found as *mut Vec<HWND>) as LPARAM) };
    found
}

/// The browser's own windows, not its menus, tooltips and bubbles.
pub(crate) fn browser_windows(pid: i32) -> Vec<HWND> {
    all_windows()
        .into_iter()
        .filter(|&window| {
            // SAFETY: the calls only read what a window handle names.
            unsafe {
                IsWindowVisible(window) != 0
                    && GetWindowLongW(window, GWL_STYLE) as u32 & (WS_CAPTION | WS_THICKFRAME) != 0
            }
        })
        .filter(|&window| {
            process_of(window) == pid && window_class(window).starts_with("Chrome_WidgetWin_")
        })
        .collect()
}

/// Chromium builds the tree of a page only once something asks the window
/// that renders it.
fn ask_for_the_page(window: HWND) {
    let mut children: Vec<HWND> = Vec::new();
    unsafe {
        EnumChildWindows(
            window,
            Some(gather),
            (&mut children as *mut Vec<HWND>) as LPARAM,
        );
    }
    for child in children {
        if window_class(child) == "Chrome_RenderWidgetHostHWND" {
            // SAFETY: a window handle of this enumeration.
            let _ = unsafe { uia().automation.ElementFromHandle(ComHwnd(child)) }
                .map(|element| El(element).first_child().is_some());
        }
    }
}

/// The system's own file dialog that `window` waits on.
fn file_dialog(window: HWND) -> Option<HWND> {
    all_windows().into_iter().find(|&other| unsafe {
        IsWindowVisible(other) != 0
            && GetWindow(other, GW_OWNER) == window
            && window_class(other) == "#32770"
    })
}

fn element_of(window: HWND) -> Option<El> {
    unsafe { uia().automation.ElementFromHandle(ComHwnd(window)) }
        .ok()
        .map(El)
}

/// The boxes the browser draws inside `window`, which UI Automation lists as
/// windows of their own a few levels down.
fn boxes_in(window: &El) -> Vec<El> {
    let mut found = Vec::new();
    let mut queue = std::collections::VecDeque::from([(window.clone(), 0)]);
    let mut visited = 0;
    while let Some((node, depth)) = queue.pop_front() {
        for child in node.children() {
            visited += 1;
            if visited > 200 {
                return found;
            }
            if child.kind() == Some(UIA_WindowControlTypeId) {
                found.push(child);
            } else if depth < 2 && child.kind() != Some(UIA_DocumentControlTypeId) {
                queue.push_back((child, depth + 1));
            }
        }
    }
    found
}

/// Whether a box holds what a page's script asked.
fn asks_for_the_page_itself(root: &El) -> bool {
    let mut queue = std::collections::VecDeque::from([(root.clone(), 0)]);
    while let Some((node, depth)) = queue.pop_front() {
        for child in node.children() {
            if child.class().starts_with("JavaScriptTabModalDialog") {
                return true;
            }
            if depth < 4 {
                queue.push_back((child, depth + 1));
            }
        }
    }
    false
}

/// The title of a box a page's script opened. Chromium hides the page from
/// other programs while such a box is open, so there is no page to compare the
/// title with. The class of its content is the browser's own, and no page can
/// give it to anything: pages are not searched for boxes.
fn script_box_title(window: &Ax) -> Option<String> {
    let (element, part) = window.element_part()?;
    (part == Part::Box && asks_for_the_page_itself(element))
        .then(|| element.name())
        .filter(|title| !title.is_empty())
}

/// Whether a box is the question Chromium asks before a page is left.
fn asks_to_leave(title: &str) -> bool {
    ["Leave site?", "Leave app?", "Reload site?", "Leave page?"].contains(&title.trim())
}

// ---- elements --------------------------------------------------------------

/// What an element stands for beyond what UI Automation says of it.
#[derive(Clone, Copy, PartialEq)]
enum Part {
    Plain,
    /// A browser window.
    Top(usize),
    /// A box in a window, listed as a window of its own.
    Box,
    /// The same box as the content of that window.
    BoxRoot,
    /// The scroll area a script dialog's message is in.
    Scroll,
    /// The title a box repeats in itself.
    Heading,
    /// The system's file dialog.
    Sheet(usize),
}

/// The History and View menus, which the browser on Windows does not have as
/// a menu bar.
#[derive(Clone, Copy, PartialEq)]
enum Menu {
    Bar,
    Title(bool),
    List(bool),
    Item(History),
}

#[derive(Clone)]
enum Node_ {
    App,
    Element(El, Part),
    Menu(Menu),
}

pub(crate) struct Ax {
    pid: i32,
    node: Node_,
}
/// A kept element, for the tab a navigation replaces.
pub struct Handle(Ax);

impl Ax {
    fn new(pid: i32, element: El) -> Ax {
        Ax {
            pid,
            node: Node_::Element(element, Part::Plain),
        }
    }
    fn of(&self, element: El, part: Part) -> Ax {
        Ax {
            pid: self.pid,
            node: Node_::Element(element, part),
        }
    }
    fn menu(&self, menu: Menu) -> Ax {
        Ax {
            pid: self.pid,
            node: Node_::Menu(menu),
        }
    }
    fn retain(&self) -> Ax {
        Ax {
            pid: self.pid,
            node: self.node.clone(),
        }
    }
    fn element_part(&self) -> Option<(&El, Part)> {
        match &self.node {
            Node_::Element(element, part) => Some((element, *part)),
            _ => None,
        }
    }
    /// The browser window this is or belongs to.
    fn window_handle(&self) -> Option<HWND> {
        let (element, part) = self.element_part()?;
        if let Part::Top(window) = part {
            return Some(window as HWND);
        }
        let mut current = Some(element.clone());
        for _ in 0..96 {
            let one = current?;
            let window = unsafe { one.0.CurrentNativeWindowHandle() }.ok()?.0;
            if !window.is_null() {
                let top = unsafe { GetAncestor(window, GA_ROOT) };
                return (!top.is_null()).then_some(top);
            }
            current = one.parent();
        }
        None
    }
    fn windows(&self) -> Vec<Ax> {
        let mut list = Vec::new();
        for window in browser_windows(self.pid) {
            ask_for_the_page(window);
            let Some(element) = element_of(window) else {
                continue;
            };
            for one in boxes_in(&element) {
                list.push(self.of(one, Part::Box));
            }
            list.push(self.of(element, Part::Top(window as usize)));
        }
        list
    }
    fn element(&self, name: &str) -> Option<Ax> {
        match (name, &self.node) {
            ("AXMenuBar", Node_::App) => Some(self.menu(Menu::Bar)),
            ("AXFocusedWindow", Node_::App) => {
                let front = unsafe { GetForegroundWindow() };
                browser_windows(self.pid).contains(&front).then(|| {
                    element_of(front).map(|element| self.of(element, Part::Top(front as usize)))
                })?
            }
            ("AXMainWindow", Node_::App) => {
                let window = *browser_windows(self.pid).first()?;
                Some(self.of(element_of(window)?, Part::Top(window as usize)))
            }
            // A popup's own close button is the window's.
            ("AXCloseButton", Node_::Element(element, Part::Top(window))) => {
                Some(self.of(element.clone(), Part::Sheet(*window)))
            }
            _ => None,
        }
    }
    fn elements(&self, name: &str) -> Vec<Ax> {
        match (name, &self.node) {
            ("AXWindows", Node_::App) => self.windows(),
            _ => Vec::new(),
        }
    }
    fn boolean(&self, name: &str) -> Option<bool> {
        match name {
            "AXFrontmost" => Some(focused_app(self.pid)),
            "AXMinimized" => self
                .window_handle()
                .map(|window| unsafe { IsIconic(window) != 0 }),
            _ => None,
        }
    }
    fn set_true(&self, name: &str) -> bool {
        match name {
            "AXFrontmost" => browser_windows(self.pid)
                .first()
                .is_some_and(|&window| bring_forward(window)),
            "AXMain" => self.window_handle().is_some_and(bring_forward),
            "AXValue" => self.element_part().is_some_and(|(element, _)| {
                element
                    .pattern::<IUIAutomationSelectionItemPattern>(UIA_SelectionItemPatternId)
                    .is_some_and(|item| unsafe { item.Select() }.is_ok())
            }),
            _ => false,
        }
    }
    fn set(&self, name: &str, value: String) -> bool {
        name == "AXValue"
            && self.element_part().is_some_and(|(element, _)| {
                element
                    .pattern::<IUIAutomationValuePattern>(UIA_ValuePatternId)
                    .is_some_and(|field| unsafe { field.SetValue(&BSTR::from(value)) }.is_ok())
            })
    }
    fn perform(&self, action: &str) -> i32 {
        let done = match (action, &self.node) {
            ("AXRaise", _) => self.window_handle().is_some_and(bring_forward),
            ("AXPress", Node_::Menu(Menu::Item(command))) => {
                let key = match command {
                    History::Back => VK_BROWSER_BACK,
                    History::Forward => VK_BROWSER_FORWARD,
                    History::Reload => VK_BROWSER_REFRESH,
                };
                // Only ever to the window of this browser.
                focused_app(self.pid)
                    && send(&[keyboard(key, 0, false), keyboard(key, 0, true)])
            }
            ("AXPress", Node_::Element(_, Part::Sheet(window))) => unsafe {
                PostMessageW(*window as HWND, WM_CLOSE, 0, 0) != 0
            },
            ("AXPress", Node_::Element(element, _)) => press(element),
            _ => false,
        };
        if done { AX_SUCCESS } else { AX_FAILED }
    }
    fn hash(&self) -> u64 {
        use std::hash::{Hash, Hasher};
        let mut hasher = std::collections::hash_map::DefaultHasher::new();
        if let Some((element, _)) = self.element_part() {
            element.runtime_id().hash(&mut hasher);
        }
        hasher.finish()
    }
    fn pid(&self) -> Option<i32> {
        match &self.node {
            Node_::Element(element, _) => element.process(),
            _ => Some(self.pid),
        }
    }
    /// The back and forward buttons of the toolbar, which say whether there is
    /// a page to go to.
    fn can(&self, command: History) -> bool {
        let id = match command {
            History::Back => "Back",
            History::Forward => "Forward",
            History::Reload => return true,
        };
        let Some(&window) = browser_windows(self.pid).first() else {
            return true;
        };
        let Some(root) = element_of(window) else {
            return true;
        };
        let mut queue = std::collections::VecDeque::from([(root, 0)]);
        let mut visited = 0;
        while let Some((node, depth)) = queue.pop_front() {
            for child in node.children() {
                visited += 1;
                if visited > 600 {
                    return true;
                }
                if child.class() == "BackForwardButton" && child.name().starts_with(id) {
                    return unsafe { child.0.CurrentIsEnabled() }
                        .is_ok_and(|enabled| enabled.as_bool());
                }
                if depth < 8 && child.kind() != Some(UIA_DocumentControlTypeId) {
                    queue.push_back((child, depth + 1));
                }
            }
        }
        true
    }
}

fn press(element: &El) -> bool {
    unsafe {
        if let Some(invoke) = element.pattern::<IUIAutomationInvokePattern>(UIA_InvokePatternId) {
            return invoke.Invoke().is_ok();
        }
        if let Some(toggle) = element.pattern::<IUIAutomationTogglePattern>(UIA_TogglePatternId) {
            return toggle.Toggle().is_ok();
        }
        if let Some(item) =
            element.pattern::<IUIAutomationSelectionItemPattern>(UIA_SelectionItemPatternId)
        {
            return item.Select().is_ok();
        }
        if let Some(open) =
            element.pattern::<IUIAutomationExpandCollapsePattern>(UIA_ExpandCollapsePatternId)
        {
            return match open.CurrentExpandCollapseState() {
                Ok(state) if state == ExpandCollapseState_Expanded => open.Collapse().is_ok(),
                _ => open.Expand().is_ok(),
            };
        }
    }
    false
}

/// The parts of a box in its own order, except that its buttons are turned
/// round: Windows puts the accepting one first, and the shared code expects
/// it last.
fn box_parts(owner: &Ax, root: &El) -> Vec<Ax> {
    let mut texts = Vec::new();
    let mut fields = Vec::new();
    let mut buttons = Vec::new();
    let mut scrolls = None;
    let mut stack = root.children();
    stack.reverse();
    let mut visited = 0;
    while let Some(node) = stack.pop() {
        visited += 1;
        if visited > 200 {
            break;
        }
        match node.kind() {
            Some(kind) if kind == UIA_ButtonControlTypeId => buttons.push(node),
            Some(kind) if kind == UIA_EditControlTypeId => fields.push(node),
            Some(kind) if kind == UIA_CheckBoxControlTypeId => {}
            Some(kind) if kind == UIA_TextControlTypeId => {
                if !node.name().is_empty() {
                    texts.push(node);
                }
            }
            _ => {
                if node.class() == "ScrollView" && scrolls.is_none() && node.frame().is_some() {
                    scrolls = Some(node.clone());
                }
                let mut children = node.children();
                children.reverse();
                stack.extend(children);
            }
        }
    }
    buttons.reverse();
    // The title comes first. How deep it lies differs between browsers and
    // their versions, so its text tells it from the message.
    let title = root.name();
    let heading = texts
        .iter()
        .position(|node| !title.is_empty() && node.name() == title)
        .map(|at| texts.remove(at));
    scrolls
        .into_iter()
        .map(|node| owner.of(node, Part::Scroll))
        .chain(heading.map(|node| owner.of(node, Part::Heading)))
        .chain(
            texts
                .into_iter()
                .chain(fields)
                .chain(buttons)
                .map(|node| owner.of(node, Part::Plain)),
        )
        .collect()
}

impl Node for Ax {
    fn role(&self) -> Option<String> {
        let role = match &self.node {
            Node_::App => "AXApplication",
            Node_::Menu(Menu::Bar) => "AXMenuBar",
            Node_::Menu(Menu::Title(_)) => "AXMenuBarItem",
            Node_::Menu(Menu::List(_)) => "AXMenu",
            Node_::Menu(Menu::Item(_)) => "AXMenuItem",
            Node_::Element(element, part) => match part {
                Part::Top(_) | Part::Box => "AXWindow",
                Part::BoxRoot => "AXGroup",
                Part::Scroll => "AXScrollArea",
                Part::Heading => "AXHeading",
                Part::Sheet(_) => "AXSheet",
                Part::Plain => {
                    let kind = element.kind()?;
                    let aria = element.aria_role();
                    if aria == "heading" {
                        "AXHeading"
                    } else if aria == "option" {
                        "AXStaticText"
                    } else if kind == UIA_DocumentControlTypeId {
                        if element.id() == "RootWebArea" {
                            "AXWebArea"
                        } else {
                            "AXGroup"
                        }
                    } else if kind == UIA_TextControlTypeId {
                        // A dialog's title is a heading to the shared code.
                        if element.class() == "Label"
                            && element.parent().is_some_and(|parent| {
                                parent.class() == "BoxLayoutView"
                                    && parent.parent().is_some_and(|outer| {
                                        outer.class() == "BubbleFrameView"
                                    })
                            })
                        {
                            "AXHeading"
                        } else {
                            "AXStaticText"
                        }
                    } else if kind == UIA_HyperlinkControlTypeId {
                        "AXLink"
                    } else if kind == UIA_ButtonControlTypeId {
                        "AXButton"
                    } else if kind == UIA_CheckBoxControlTypeId {
                        "AXCheckBox"
                    } else if kind == UIA_RadioButtonControlTypeId
                        || kind == UIA_TabItemControlTypeId
                    {
                        "AXRadioButton"
                    } else if kind == UIA_EditControlTypeId {
                        if element.aria("multiline").as_deref() == Some("true") {
                            "AXTextArea"
                        } else {
                            "AXTextField"
                        }
                    } else if kind == UIA_ComboBoxControlTypeId {
                        // A select is read-only; a field with suggestions is not.
                        let editable = element
                            .pattern::<IUIAutomationTextPattern>(UIA_TextPatternId)
                            .is_some();
                        if editable {
                            "AXComboBox"
                        } else {
                            "AXPopUpButton"
                        }
                    } else if kind == UIA_ListControlTypeId {
                        "AXList"
                    } else if kind == UIA_MenuControlTypeId {
                        "AXMenu"
                    } else if kind == UIA_MenuItemControlTypeId {
                        "AXMenuItem"
                    } else if kind == UIA_SliderControlTypeId {
                        "AXSlider"
                    } else if kind == UIA_SpinnerControlTypeId {
                        "AXIncrementor"
                    } else if kind == UIA_ImageControlTypeId {
                        "AXImage"
                    } else if kind == UIA_TabControlTypeId {
                        "AXTabGroup"
                    } else if kind == UIA_ToolBarControlTypeId {
                        "AXToolbar"
                    } else {
                        "AXGroup"
                    }
                }
            },
        };
        Some(role.to_owned())
    }
    fn subrole(&self) -> Option<String> {
        let (element, part) = self.element_part()?;
        let subrole = match part {
            Part::Top(_) => "AXStandardWindow",
            Part::Box if asks_to_leave(&element.name()) => "AXDialog",
            Part::Box => "AXUnknown",
            // A script dialog says it is an alert dialog on Windows, and is
            // the one kind of those that is the page's.
            Part::BoxRoot
                if element.aria_role() == "alertdialog" && !asks_for_the_page_itself(element) =>
            {
                "AXApplicationAlertDialog"
            }
            Part::BoxRoot => "AXApplicationDialog",
            Part::Scroll | Part::Heading | Part::Sheet(_) => return None,
            Part::Plain => {
                let kind = element.kind()?;
                if kind == UIA_TabItemControlTypeId {
                    "AXTabButton"
                } else if kind == UIA_CheckBoxControlTypeId && element.aria_role() == "switch" {
                    "AXSwitch"
                } else if kind == UIA_EditControlTypeId && element.password() {
                    "AXSecureTextField"
                } else if kind == UIA_EditControlTypeId && element.aria_role() == "searchbox" {
                    "AXSearchField"
                } else if kind == UIA_ListControlTypeId && element.aria_role() != "listbox" {
                    "AXContentList"
                } else if element.class() == "LocationBarView" {
                    "AXApplicationGroup"
                } else {
                    return None;
                }
            }
        };
        Some(subrole.to_owned())
    }
    fn name(&self) -> String {
        match &self.node {
            Node_::Menu(Menu::Title(history)) => {
                if *history { "History" } else { "View" }.to_owned()
            }
            Node_::Element(element, _) => element.name(),
            _ => String::new(),
        }
    }
    fn frame(&self) -> Option<Rect> {
        self.element_part()?.0.frame()
    }
    fn checked(&self) -> Option<bool> {
        let element = self.element_part()?.0;
        element.toggled().or_else(|| element.selected())
    }
    fn url(&self) -> Option<String> {
        let element = self.element_part()?.0;
        let kind = element.kind()?;
        (kind == UIA_DocumentControlTypeId || kind == UIA_HyperlinkControlTypeId)
            .then(|| element.value())
            .flatten()
    }
    fn clone_handle(&self) -> Self {
        self.retain()
    }
    fn value_text(&self) -> Option<String> {
        let element = self.element_part()?.0;
        let kind = element.kind()?;
        if kind == UIA_TextControlTypeId || kind == UIA_ListItemControlTypeId {
            return Some(element.name());
        }
        element.value()
    }
    fn value_number(&self) -> Option<f64> {
        let element = self.element_part()?.0;
        if let Some(range) =
            element.pattern::<IUIAutomationRangeValuePattern>(UIA_RangeValuePatternId)
        {
            return unsafe { range.CurrentValue() }.ok();
        }
        element
            .selected()
            .map(|selected| if selected { 1.0 } else { 0.0 })
    }
    fn least(&self) -> Option<f64> {
        let range: IUIAutomationRangeValuePattern =
            self.element_part()?.0.pattern(UIA_RangeValuePatternId)?;
        unsafe { range.CurrentMinimum() }.ok()
    }
    fn limit(&self) -> Option<f64> {
        let range: IUIAutomationRangeValuePattern =
            self.element_part()?.0.pattern(UIA_RangeValuePatternId)?;
        unsafe { range.CurrentMaximum() }.ok()
    }
    fn value_shown(&self) -> Option<String> {
        self.element_part()?.0.aria("valuetext")
    }
    fn level(&self) -> Option<u32> {
        self.element_part()?
            .0
            .aria("level")?
            .parse()
            .ok()
            .filter(|level| (1..10).contains(level))
    }
    fn enabled(&self) -> Option<bool> {
        if let Node_::Menu(Menu::Item(command)) = &self.node {
            return Some(self.can(*command));
        }
        unsafe { self.element_part()?.0.0.CurrentIsEnabled() }
            .ok()
            .map(|enabled| enabled.as_bool())
    }
    fn focused(&self) -> Option<bool> {
        unsafe { self.element_part()?.0.0.CurrentHasKeyboardFocus() }
            .ok()
            .map(|focused| focused.as_bool())
    }
    fn loaded(&self) -> Option<bool> {
        let element = self.element_part()?.0;
        Some(element.aria("busy").as_deref() != Some("true"))
    }
    fn key_equivalent(&self) -> Option<(String, i64)> {
        let Node_::Menu(Menu::Item(command)) = &self.node else {
            return None;
        };
        let (key, modifiers) = command.key_equivalent();
        Some((key.to_owned(), modifiers))
    }
    fn identifier(&self) -> Option<String> {
        let (element, part) = self.element_part()?;
        if let Part::Sheet(_) = part {
            return element
                .name()
                .contains("Save")
                .then(|| "save-panel".to_owned());
        }
        Some(element.id()).filter(|id| !id.is_empty())
    }
    fn identity(&self) -> Option<u64> {
        Some(self.hash())
    }
    fn dom_id(&self) -> Option<String> {
        self.identifier()
    }
    fn classes(&self) -> Vec<String> {
        self.element_part().map_or_else(Vec::new, |(element, _)| {
            element
                .class()
                .split_whitespace()
                .map(str::to_owned)
                .collect()
        })
    }
    fn described(&self) -> Vec<String> {
        self.element_part().map_or_else(Vec::new, |(element, _)| {
            let help = text_of(unsafe { element.0.CurrentHelpText() }).unwrap_or_default();
            let mut name = element.name();
            // The tooltips of the reload button carry a shortcut on Windows
            // and differ between Chromium browsers.
            if element.class() == "ReloadButton" {
                let said = format!("{help} {name}");
                name = if said.contains("Stop") {
                    "Stop loading this page"
                } else {
                    "Reload this page"
                }
                .to_owned();
            }
            [help, name]
                .into_iter()
                .filter(|said| !said.is_empty())
                .collect()
        })
    }
    fn children(&self) -> Vec<Self> {
        match &self.node {
            Node_::App => self.windows(),
            Node_::Menu(Menu::Bar) => vec![
                self.menu(Menu::Title(true)),
                self.menu(Menu::Title(false)),
            ],
            Node_::Menu(Menu::Title(history)) => vec![self.menu(Menu::List(*history))],
            Node_::Menu(Menu::List(true)) => vec![
                self.menu(Menu::Item(History::Back)),
                self.menu(Menu::Item(History::Forward)),
            ],
            Node_::Menu(Menu::List(false)) => vec![self.menu(Menu::Item(History::Reload))],
            Node_::Menu(Menu::Item(_)) => Vec::new(),
            Node_::Element(element, part) => match part {
                Part::Top(window) => {
                    let mut children: Vec<Ax> = element
                        .children()
                        .into_iter()
                        .map(|child| self.of(child, Part::Plain))
                        .collect();
                    if let Some(other) = file_dialog(*window as HWND)
                        && let Some(sheet) = element_of(other)
                    {
                        children.insert(0, self.of(sheet, Part::Sheet(other as usize)));
                    }
                    children
                }
                Part::Box if asks_to_leave(&element.name()) => box_parts(self, element),
                Part::Box => vec![self.of(element.clone(), Part::BoxRoot)],
                Part::BoxRoot => box_parts(self, element),
                Part::Scroll | Part::Heading | Part::Sheet(_) => Vec::new(),
                Part::Plain => element
                    .children()
                    .into_iter()
                    .map(|child| self.of(child, Part::Plain))
                    .collect(),
            },
        }
    }
    fn selected(&self) -> Option<bool> {
        self.element_part()?.0.selected()
    }
    fn expanded(&self) -> Option<bool> {
        let open: IUIAutomationExpandCollapsePattern =
            self.element_part()?.0.pattern(UIA_ExpandCollapsePatternId)?;
        match unsafe { open.CurrentExpandCollapseState() }.ok()? {
            state if state == ExpandCollapseState_Expanded => Some(true),
            state if state == ExpandCollapseState_Collapsed => Some(false),
            _ => None,
        }
    }
    fn modal(&self) -> bool {
        matches!(self.element_part(), Some((element, Part::Box)) if asks_to_leave(&element.name()))
    }
    fn default_button(&self) -> Option<Self> {
        // Turned round by `box_parts`: the accepting button is the last.
        self.children()
            .into_iter()
            .filter(|part| part.role().as_deref() == Some("AXButton"))
            .next_back()
    }
    fn cancel_button(&self) -> Option<Self> {
        if let Some((element, Part::Sheet(_))) = self.element_part() {
            // IDCANCEL.
            return element
                .children()
                .into_iter()
                .find(|child| child.id() == "2")
                .map(|child| self.of(child, Part::Plain));
        }
        self.children()
            .into_iter()
            .find(|part| part.role().as_deref() == Some("AXButton"))
    }
}

// ---- what `mac.rs` has beside the elements ---------------------------------

/// What is left of `most` before an action's deadline.
fn left(until: Instant, most: Duration) -> Duration {
    most.min(until.saturating_duration_since(Instant::now()))
}

/// One input at a time on this machine: it moves the shared pointer.
struct InputLock(std::fs::File);
impl InputLock {
    fn acquire_until(deadline: Instant) -> Result<Self> {
        let path = std::env::temp_dir().join("origin-trace-input.lock");
        let file = crate::platform::open_nofollow(
            std::fs::OpenOptions::new()
                .create(true)
                .truncate(false)
                .read(true)
                .write(true),
            &path,
        )?;
        loop {
            if crate::platform::windows::lock(&file, true, false).is_ok() {
                return Ok(Self(file));
            }
            if Instant::now() >= deadline {
                return Err(Error::new(
                    503,
                    "Another session is sending input. Retry explicitly; no input was sent.",
                )
                .with_code(Code::ResourceLimit));
            }
            sleep(Duration::from_millis(100));
        }
    }
}
impl Drop for InputLock {
    fn drop(&mut self) {
        let _ = crate::platform::windows::unlock(&self.0);
    }
}

fn application(pid: i32) -> Ax {
    Ax {
        pid,
        node: Node_::App,
    }
}

fn browser(pid: i32) -> Result<(Ax, Ax)> {
    let app = application(pid);
    let window = app
        .element("AXFocusedWindow")
        .or_else(|| app.element("AXMainWindow"))
        .or_else(|| tabs::elsewhere(pid))
        .ok_or_else(|| lost("The capture browser has no open window."))?;
    if let Some(handle) = window.window_handle() {
        ask_for_the_page(handle);
    }
    Ok((app, window))
}

/// Chromium fills in a control's state with the tree itself.
fn await_state(_: i32, _: &Ax, _: Option<Instant>) {}

/// The tab's web page, waited for as on macOS.
fn page(app: &Ax, window: &Ax, until: Option<Instant>) -> Result<Ax> {
    let limit = Instant::now() + Duration::from_secs(3);
    let deadline = until.map_or(limit, |until| until.min(limit));
    let other = Instant::now() + Duration::from_millis(1500);
    let mut state = PageState::Unknown;
    loop {
        if let Some(page) = find_page(window.retain(), Some(deadline)) {
            return Ok(page);
        }
        if until.is_some_and(|until| Instant::now() >= until) {
            return Err(out_of_time(""));
        }
        if let Some(sight) = tabs::look(app, window, deadline) {
            state = sight.state;
        }
        let waits = matches!(state, PageState::Loading | PageState::Unknown);
        if Instant::now() >= if waits { deadline } else { other.min(deadline) } {
            return Err(lost(state.explained()));
        }
        sleep(Duration::from_millis(200).min(deadline.saturating_duration_since(Instant::now())));
    }
}

/// Whether the window in front is one of this browser's.
fn focused_app(pid: i32) -> bool {
    let front = unsafe { GetForegroundWindow() };
    !front.is_null() && process_of(front) == pid
}

/// Asks Windows to put `window` in front, which it grants only to a process
/// that shares the input of the one in front.
fn bring_forward(window: HWND) -> bool {
    unsafe {
        if IsIconic(window) != 0 {
            ShowWindow(window, SW_RESTORE);
        }
        if GetForegroundWindow() == window {
            return true;
        }
        // A pointer move of nothing makes this process the last to send input.
        send(&[mouse(0, 0, MOUSEEVENTF_MOVE, 0)]);
        let own = GetCurrentThreadId();
        let front = GetWindowThreadProcessId(GetForegroundWindow(), std::ptr::null_mut());
        let attached = front != 0 && front != own && AttachThreadInput(own, front, 1) != 0;
        BringWindowToTop(window);
        let done = SetForegroundWindow(window) != 0;
        if attached {
            AttachThreadInput(own, front, 0);
        }
        done
    }
}

fn activate(_: &Ax, window: &Ax, pid: i32, until: Instant) -> Result<()> {
    for _ in 0..3 {
        if Instant::now() >= until {
            return Err(out_of_time(""));
        }
        if let Some(handle) = window.window_handle() {
            bring_forward(handle);
        }
        sleep(left(until, Duration::from_millis(250)));
        if focused_app(pid) {
            return Ok(());
        }
    }
    Err(lost(
        "The capture browser could not be brought to the front: another app keeps the focus, or the screen is locked. Ask the researcher to leave that app, then try again.",
    ))
}

/// Whether this process may look at and drive windows of the desktop. A test
/// run may only when it is asked to, and `REB_NO_DESKTOP` refuses it to any
/// process, for a machine someone is working on.
pub(crate) fn desktop_allowed() -> bool {
    std::env::var_os("REB_NO_DESKTOP").is_none()
        && (!cfg!(test) || std::env::var_os("REB_DESKTOP_TESTS").is_some_and(|value| value == "1"))
}

fn ready() -> Result<()> {
    if !desktop_allowed() {
        return Err(Error::conflict(
            "Desktop control is turned off for this process (REB_NO_DESKTOP, or a test run without REB_DESKTOP_TESTS=1). Nothing was sent to the browser.",
        )
        .with_code(Code::DependencyUnavailable));
    }
    if UIA.get_or_init(load).is_none() {
        return Err(Error::conflict(
            "Windows UI Automation could not be started. Nothing was sent to the browser.",
        )
        .with_code(Code::DependencyUnavailable));
    }
    join_apartment();
    Ok(())
}

// ---- input -----------------------------------------------------------------

fn keyboard(key: u16, unit: u16, up: bool) -> INPUT {
    let mut flags = if up { KEYEVENTF_KEYUP } else { 0 };
    if key == 0 {
        flags |= KEYEVENTF_UNICODE;
    } else if [
        VK_LEFT, VK_RIGHT, VK_UP, VK_DOWN, VK_PRIOR, VK_NEXT, VK_HOME, VK_END,
    ]
    .contains(&key)
    {
        flags |= KEYEVENTF_EXTENDEDKEY;
    }
    INPUT {
        r#type: INPUT_KEYBOARD,
        Anonymous: INPUT_0 {
            ki: KEYBDINPUT {
                wVk: key,
                wScan: unit,
                dwFlags: flags,
                time: 0,
                dwExtraInfo: 0,
            },
        },
    }
}

fn mouse(x: i32, y: i32, flags: u32, data: i32) -> INPUT {
    INPUT {
        r#type: INPUT_MOUSE,
        Anonymous: INPUT_0 {
            mi: MOUSEINPUT {
                dx: x,
                dy: y,
                mouseData: data as u32,
                dwFlags: flags,
                time: 0,
                dwExtraInfo: 0,
            },
        },
    }
}

/// Whether Windows took every event. It takes none for a window that runs
/// with more rights than this process, or while the screen is locked.
fn send(events: &[INPUT]) -> bool {
    let sent = unsafe {
        SendInput(
            events.len() as u32,
            events.as_ptr(),
            size_of::<INPUT>() as i32,
        )
    };
    sent as usize == events.len()
}

/// The pointer moved to a point of the virtual screen.
fn move_pointer((x, y): (f64, f64)) {
    let metric = |index| unsafe { GetSystemMetrics(index) };
    let (left, top) = (metric(SM_XVIRTUALSCREEN), metric(SM_YVIRTUALSCREEN));
    let (width, height) = (
        metric(SM_CXVIRTUALSCREEN).max(2),
        metric(SM_CYVIRTUALSCREEN).max(2),
    );
    let scale = |at: f64, from: i32, size: i32| {
        (((at - f64::from(from)) * 65535.0) / f64::from(size - 1)).round() as i32
    };
    send(&[mouse(
        scale(x, left, width),
        scale(y, top, height),
        MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK,
        0,
    )]);
}

/// The virtual key of one of the macOS key codes the shared code names.
fn virtual_key(code: u16) -> Option<u16> {
    Some(match code {
        36 => VK_RETURN,
        48 => VK_TAB,
        49 => VK_SPACE,
        51 => VK_BACK,
        53 => VK_ESCAPE,
        115 => VK_HOME,
        116 => VK_PRIOR,
        119 => VK_END,
        121 => VK_NEXT,
        123 => VK_LEFT,
        124 => VK_RIGHT,
        125 => VK_DOWN,
        126 => VK_UP,
        _ => return None,
    })
}

/// The system, which takes an action's events.
struct Quartz;
impl hands::Screen for Quartz {
    fn post(&mut self, event: &hands::Event) {
        use hands::What;
        match &event.what {
            What::Key { code, down, text } => {
                if text.is_empty() {
                    if let Some(key) = virtual_key(*code) {
                        send(&[keyboard(key, 0, !*down)]);
                    }
                    return;
                }
                for &unit in text {
                    // A field takes a new line only from the Enter key.
                    if unit == u16::from(b'\n') {
                        send(&[keyboard(VK_RETURN, 0, !*down)]);
                    } else {
                        send(&[keyboard(0, unit, !*down)]);
                    }
                }
            }
            What::Button { down, point, .. } => {
                move_pointer(*point);
                let swapped = unsafe { GetSystemMetrics(SM_SWAPBUTTON) } != 0;
                let flag = match (swapped, *down) {
                    (false, true) => MOUSEEVENTF_LEFTDOWN,
                    (false, false) => MOUSEEVENTF_LEFTUP,
                    (true, true) => MOUSEEVENTF_RIGHTDOWN,
                    (true, false) => MOUSEEVENTF_RIGHTUP,
                };
                send(&[mouse(0, 0, flag, 0)]);
            }
            What::Move { point } => move_pointer(*point),
            What::Wheel { dx, dy } => {
                // One notch is 120 and scrolls a page by about 100 pixels.
                if *dy != 0 {
                    send(&[mouse(0, 0, MOUSEEVENTF_WHEEL, -dy.saturating_mul(6) / 5)]);
                }
                if *dx != 0 {
                    send(&[mouse(0, 0, MOUSEEVENTF_HWHEEL, dx.saturating_mul(6) / 5)]);
                }
            }
        }
    }
    /// No action holds a modifier, so none can be left on.
    fn flags(&self) -> u64 {
        0
    }
    fn pause(&mut self, milliseconds: u64) {
        sleep(Duration::from_millis(milliseconds));
    }
}
