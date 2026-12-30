//! The Windows capture: `PrintWindow` of the browser window that holds the
//! page, cropped to the page, so that nothing of another program that lies
//! over it is in the picture.
use super::*;
use image::{ImageEncoder, RgbImage, imageops};
use windows_sys::Win32::{
    Foundation::{HWND, RECT},
    Graphics::Gdi::{
        BI_RGB, BITMAPINFO, BITMAPINFOHEADER, CreateCompatibleDC, CreateDIBSection,
        DIB_RGB_COLORS, DeleteDC, DeleteObject, GdiFlush, SelectObject,
    },
    Storage::Xps::PrintWindow,
    UI::WindowsAndMessaging::{GetWindowRect, IsIconic},
};

/// `PW_RENDERFULLCONTENT`: the content drawn by the graphics card as well.
const FULL_CONTENT: u32 = 2;
const PINK: [u8; 3] = [235, 112, 145];

pub fn granted() -> Result<()> {
    Ok(())
}

fn unavailable(message: &str) -> Error {
    Error::conflict(message.to_owned()).with_code(Code::TargetUnavailable)
}

fn rect_of(window: HWND) -> Option<RECT> {
    let mut place = RECT {
        left: 0,
        top: 0,
        right: 0,
        bottom: 0,
    };
    (unsafe { GetWindowRect(window, &mut place) } != 0).then_some(place)
}

/// The window's own picture, as RGB.
fn print(window: HWND, width: i32, height: i32) -> Option<RgbImage> {
    // SAFETY: the bitmap is `width` by `height` of four bytes, and every
    // object made here is released before the return.
    unsafe {
        let context = CreateCompatibleDC(std::ptr::null_mut());
        if context.is_null() {
            return None;
        }
        let mut info: BITMAPINFO = std::mem::zeroed();
        info.bmiHeader = BITMAPINFOHEADER {
            biSize: size_of::<BITMAPINFOHEADER>() as u32,
            biWidth: width,
            // Rows from the top down.
            biHeight: -height,
            biPlanes: 1,
            biBitCount: 32,
            biCompression: BI_RGB,
            ..std::mem::zeroed()
        };
        let mut bits: *mut std::ffi::c_void = std::ptr::null_mut();
        let bitmap = CreateDIBSection(
            context,
            &info,
            DIB_RGB_COLORS,
            &mut bits,
            std::ptr::null_mut(),
            0,
        );
        if bitmap.is_null() || bits.is_null() {
            DeleteDC(context);
            return None;
        }
        let before = SelectObject(context, bitmap);
        let printed = PrintWindow(window, context, FULL_CONTENT) != 0;
        GdiFlush();
        let picture = printed.then(|| {
            let source =
                std::slice::from_raw_parts(bits.cast::<u8>(), width as usize * height as usize * 4);
            let mut rgb = Vec::with_capacity(width as usize * height as usize * 3);
            for pixel in source.chunks_exact(4) {
                rgb.extend([pixel[2], pixel[1], pixel[0]]);
            }
            RgbImage::from_raw(width as u32, height as u32, rgb)
        });
        SelectObject(context, before);
        DeleteObject(bitmap);
        DeleteDC(context);
        picture.flatten()
    }
}

fn fill(image: &mut RgbImage, x: f64, y: f64, width: f64, height: f64, color: [u8; 3]) {
    let span = |from: f64, size: f64, most: u32| {
        let low = from.round().max(0.0) as u32;
        let high = (from + size).round().max(0.0) as u32;
        low.min(most)..high.min(most)
    };
    for row in span(y, height, image.height()) {
        for column in span(x, width, image.width()) {
            image.put_pixel(column, row, image::Rgb(color));
        }
    }
}

fn draw(image: &mut RgbImage, layout: &ScreenLayout) {
    let scale = f64::from(image.width()) / layout.viewport.width.max(1.0);
    let cell = if image.width() >= 1024 { 2.0 } else { 1.5 };
    let scaled = |frame: &Rect| Rect {
        x: frame.x * scale,
        y: frame.y * scale,
        width: frame.width * scale,
        height: frame.height * scale,
    };
    let boxes = layout
        .refs
        .iter()
        .map(|(number, frame)| {
            let (_, columns, rows) = label_cells(*number);
            (
                scaled(frame),
                (f64::from(columns) + 2.0) * cell,
                (f64::from(rows) + 2.0) * cell,
            )
        })
        .collect::<Vec<_>>();
    let texts = layout.texts.iter().map(scaled).collect::<Vec<_>>();
    let labels = place_labels(
        &boxes,
        &texts,
        f64::from(image.width()),
        f64::from(image.height()),
    );
    for (((number, _), (frame, ..)), label) in layout.refs.iter().zip(&boxes).zip(&labels) {
        let Rect {
            x,
            y,
            width,
            height,
        } = *frame;
        fill(image, x, y - 1.0, width, 2.0, PINK);
        fill(image, x, y + height - 1.0, width, 2.0, PINK);
        fill(image, x - 1.0, y, 2.0, height, PINK);
        fill(image, x + width - 1.0, y, 2.0, height, PINK);
        fill(image, label.x, label.y, label.width, label.height, PINK);
        for (column, row) in label_cells(*number).0 {
            fill(
                image,
                label.x + (f64::from(column) + 1.0) * cell,
                label.y + (f64::from(row) + 1.0) * cell,
                cell,
                cell,
                [255, 255, 255],
            );
        }
    }
}

fn encode(image: &RgbImage, format: Format, quality: f64) -> Option<Vec<u8>> {
    let mut bytes = Vec::new();
    let (width, height) = image.dimensions();
    let kind = image::ExtendedColorType::Rgb8;
    match format {
        Format::Jpeg => image::codecs::jpeg::JpegEncoder::new_with_quality(
            &mut bytes,
            (quality * 100.0) as u8,
        )
        .write_image(image, width, height, kind),
        Format::Png => image::codecs::png::PngEncoder::new(&mut bytes)
            .write_image(image, width, height, kind),
    }
    .ok()?;
    Some(bytes)
}

pub fn capture(pid: i32, layout: &ScreenLayout, request: &ShotRequest) -> Result<Shot> {
    let viewport = layout.viewport;
    let center = (
        viewport.x + viewport.width / 2.0,
        viewport.y + viewport.height / 2.0,
    );
    let (window, place) = crate::native_input::browser_windows(pid)
        .into_iter()
        .filter(|&window| unsafe { IsIconic(window) } == 0)
        .filter_map(|window| Some((window, rect_of(window)?)))
        .find(|(_, place)| {
            center.0 >= f64::from(place.left)
                && center.1 >= f64::from(place.top)
                && center.0 < f64::from(place.right)
                && center.1 < f64::from(place.bottom)
        })
        .ok_or_else(|| {
            unavailable(
                "The capture browser's window is not on screen, so no screenshot was taken. Restore it and retry.",
            )
        })?;
    let whole = print(window, place.right - place.left, place.bottom - place.top)
        .ok_or_else(|| unavailable("Windows did not capture the browser's window."))?;
    let left = (viewport.x - f64::from(place.left)).max(0.0) as u32;
    let top = (viewport.y - f64::from(place.top)).max(0.0) as u32;
    let width = (viewport.width as u32).min(whole.width().saturating_sub(left));
    let height = (viewport.height as u32).min(whole.height().saturating_sub(top));
    if width == 0 || height == 0 {
        return Err(unavailable("The page has no visible area to capture."));
    }
    let source = imageops::crop_imm(&whole, left, top, width, height).to_image();
    let mut max_width = request.max_width;
    loop {
        let (width, height) = fit(source.width(), source.height(), max_width);
        let mut image = if width == source.width() {
            source.clone()
        } else {
            imageops::resize(&source, width, height, imageops::FilterType::Triangle)
        };
        draw(&mut image, layout);
        let qualities: &[f64] = match request.format {
            Format::Jpeg => &JPEG_QUALITIES,
            Format::Png => &[1.0],
        };
        for quality in qualities {
            let bytes = encode(&image, request.format, *quality)
                .ok_or_else(|| Error::new(500, "The screenshot could not be encoded"))?;
            if bytes.len() <= MAX_BYTES {
                return Ok(Shot {
                    media_type: request.format.media_type(),
                    bytes,
                    width,
                    height,
                });
            }
        }
        if width <= WIDTH_MIN {
            return Err(Error::conflict(format!(
                "The screenshot stays above {MAX_BYTES} bytes even at {WIDTH_MIN} pixels wide. Use format jpeg."
            ))
            .with_code(Code::ResourceLimit));
        }
        max_width = (width * 3 / 4).max(WIDTH_MIN);
    }
}
