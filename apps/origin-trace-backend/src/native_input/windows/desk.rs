//! What the steps of an input ask of the browser, answered through Windows.
use super::dialog::{covers, open_dialogs};
use super::*;
use crate::browser_page::{Dialog, Own, read_dialog};
use crate::native_input::steps::{Desk, Showing, refs::Kept};

fn text_pattern(node: &Ax) -> Option<IUIAutomationTextPattern> {
    node.element_part()?.0.pattern(UIA_TextPatternId)
}

impl Live for Ax {
    fn same(&self, other: &Self) -> bool {
        match (self.element_part(), other.element_part()) {
            (Some((one, part)), Some((two, other))) => {
                part == other
                    && unsafe { uia().automation.CompareElements(&one.0, &two.0) }
                        .is_ok_and(|same| same.as_bool())
            }
            _ => false,
        }
    }
    fn parent(&self) -> Option<Self> {
        let element = self.element_part()?.0.parent()?;
        Some(Ax::new(self.pid, element))
    }
    fn selection(&self) -> Option<(usize, usize)> {
        let pattern = text_pattern(self)?;
        // SAFETY: calls on interfaces this function owns.
        unsafe {
            let chosen = pattern.GetSelection().ok()?;
            if chosen.Length().ok()? == 0 {
                return None;
            }
            let chosen = chosen.GetElement(0).ok()?;
            let before = pattern.DocumentRange().ok()?;
            before
                .MoveEndpointByRange(
                    TextPatternRangeEndpoint_End,
                    &chosen,
                    TextPatternRangeEndpoint_Start,
                )
                .ok()?;
            let units = |range: &IUIAutomationTextRange| {
                range
                    .GetText(TEXT_UNITS)
                    .ok()
                    .map(|text| text.to_string().encode_utf16().count())
            };
            Some((units(&before)?, units(&chosen)?))
        }
    }
    /// The shared code selects the whole of a field before it types over it.
    fn select(&self, _: usize) {
        if let Some(pattern) = text_pattern(self) {
            unsafe {
                if let Ok(whole) = pattern.DocumentRange() {
                    let _ = whole.Select();
                }
            }
        }
    }
    fn character(&self, at: usize) -> Option<Rect> {
        let pattern = text_pattern(self)?;
        unsafe {
            let range = pattern.DocumentRange().ok()?;
            range
                .MoveEndpointByRange(
                    TextPatternRangeEndpoint_End,
                    &range,
                    TextPatternRangeEndpoint_Start,
                )
                .ok()?;
            range.Move(TextUnit_Character, i32::try_from(at).ok()?).ok()?;
            range.ExpandToEnclosingUnit(TextUnit_Character).ok()?;
            let places = array::<f64>(range.GetBoundingRectangles().ok()?);
            match places[..] {
                [x, y, width, height, ..] => Some(Rect {
                    x,
                    y,
                    width,
                    height,
                }),
                _ => None,
            }
        }
    }
    fn reveal(&self) -> bool {
        self.element_part().is_some_and(|(element, _)| {
            element
                .pattern::<IUIAutomationScrollItemPattern>(UIA_ScrollItemPatternId)
                .is_some_and(|item| unsafe { item.ScrollIntoView() }.is_ok())
        })
    }
    fn press(&self) -> bool {
        self.perform("AXPress") == AX_SUCCESS
    }
    fn take_focus(&self) {
        if let Some((element, _)) = self.element_part() {
            let _ = unsafe { element.0.SetFocus() };
        }
    }
}

/// The capture browser and the window an input is for.
pub(super) struct Mac {
    pub pid: i32,
    pub app: Ax,
    pub window: Ax,
}

impl Desk for Mac {
    type Node = Ax;
    type Screen = Quartz;

    fn now(&self) -> Instant {
        Instant::now()
    }
    fn sleep(&self, time: Duration) {
        sleep(time);
    }
    fn pointer(&self) -> (f64, f64) {
        let mut point = POINT { x: 0, y: 0 };
        unsafe { GetCursorPos(&mut point) };
        (f64::from(point.x), f64::from(point.y))
    }
    fn owns(&self, node: &Ax) -> bool {
        node.pid() == Some(self.pid)
    }
    fn hit(&self, point: (f64, f64)) -> Option<Ax> {
        let at = ComPoint {
            x: point.0.floor() as i32,
            y: point.1.floor() as i32,
        };
        let element = unsafe { uia().automation.ElementFromPoint(at) }.ok()?;
        Some(Ax::new(self.pid, El(element)))
    }
    fn in_front(&self) -> bool {
        focused_app(self.pid)
    }
    fn focused(&self) -> Option<Ax> {
        let element = unsafe { uia().automation.GetFocusedElement() }.ok()?;
        Some(Ax::new(self.pid, El(element)))
    }
    fn busy(&self) -> Option<bool> {
        let deadline = Instant::now() + Duration::from_secs(1);
        tabs::busy(&self.app, &self.window, true, deadline)
    }
    fn dialogs(&self) -> Vec<(Dialog<Ax>, Ax)> {
        open_dialogs(&self.app, &self.window)
    }
    fn dialog_in(&self, window: &Ax) -> Option<Dialog<Ax>> {
        read_dialog(window, &[]).filter(|dialog| {
            matches!(dialog.own, Some(Own::Sheet { .. }))
                || self
                    .app
                    .elements("AXWindows")
                    .iter()
                    .any(|open| open.same(window))
        })
    }
    fn raise(&self, window: &Ax, until: Instant) -> Result<()> {
        activate(&self.app, window, self.pid, until)
    }
    fn covers(&self, dialog: &Dialog<Ax>, on: &Ax) -> bool {
        covers(dialog, on, &self.window)
    }
    fn kept(&self, number: u64) -> Result<Kept<Ax>> {
        super::snapshot::kept(self.pid, number)
    }
    fn again(
        &self,
        number: u64,
        page: &Ax,
        place: Option<Rect>,
        until: Instant,
    ) -> Result<Kept<Ax>> {
        super::snapshot::again(self.pid, number, page, place, until)
    }
    fn ref_of(&self, node: &Ax) -> Option<u64> {
        super::snapshot::ref_of(self.pid, node)
    }
    fn showing(&self, page: &Ax, until: Instant) -> Result<Showing> {
        super::snapshot::showing(self, page, until)
    }
}
