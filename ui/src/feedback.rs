//! «Сообщить о проблеме»: a screenshot made ready to send, and the body of `POST /v1/feedback`.
//!
//! Nothing here knows Mic Noize, so another app can take this file with `screenshot.ps1`; it adds
//! its own signed POST (here `telemetry::feedback`) and form. The protocol is described in the
//! Worker's `src/feedback.ts`.
use base64::{Engine as _, engine::general_purpose::STANDARD};
use std::{os::windows::process::CommandExt, path::PathBuf, process::Command};
use uuid::Uuid;

/// The Worker's limit, in UTF-16 units as JavaScript counts them.
pub const MESSAGE_MAX: usize = 4000;

pub enum Source {
    File(PathBuf),
    Clipboard,
    /// Ctrl+V in the message: a picture if that is what was copied, otherwise nothing at all.
    Paste,
}
/// A screenshot of at most 1920×1200 and 1 MB, whatever the picture was.
#[derive(Clone, Debug)]
pub struct Shot {
    /// Base64 JPEG, as it travels.
    pub jpeg: String,
    /// PNG of at most 256×144.
    pub preview: Vec<u8>,
}

/// `None`: the clipboard holds no picture. Takes about half a second: run it off the UI thread.
pub fn shot(source: &Source) -> Result<Option<Shot>, String> {
    // By full path: `PATH` does not always hold it, and must not choose what runs here.
    let root = std::env::var_os("SystemRoot").unwrap_or_else(|| r"C:\Windows".into());
    let mut command = Command::new(PathBuf::from(root).join(r"System32\WindowsPowerShell\v1.0\powershell.exe"));
    command.args(["-NoProfile", "-NonInteractive", "-STA", "-Command", include_str!("screenshot.ps1")])
        .env_remove("MNR_SHOT_SOURCE").env_remove("MNR_SHOT_PASTE")
        .creation_flags(0x0800_0000); // CREATE_NO_WINDOW
    match source {
        Source::File(path) => { command.env("MNR_SHOT_SOURCE", path); }
        Source::Clipboard => {}
        Source::Paste => { command.env("MNR_SHOT_PASTE", "1"); }
    }
    let output = command.output().map_err(|e| format!("Не удалось подготовить скриншот: {e}"))?;
    if output.status.code() == Some(3) { return Ok(None); }
    let text = String::from_utf8_lossy(&output.stdout);
    let mut lines = text.lines();
    match (output.status.success(), lines.next(), lines.next().map(|line| STANDARD.decode(line))) {
        (true, Some(jpeg), Some(Ok(preview))) => Ok(Some(Shot { jpeg: jpeg.to_owned(), preview })),
        _ => Err("Не удалось открыть картинку. Подойдут PNG, JPG, BMP и GIF.".into()),
    }
}

/// One line of JSON, a line feed, the picture. `id` belongs to the draft: a repeated send with the
/// same id is stored once.
pub fn body(id: Uuid, message: &str, support_label: Option<&str>, shot: Option<&Shot>) -> Vec<u8> {
    let head = serde_json::json!({"id": id.to_string(), "message": message, "support_label": support_label});
    format!("{head}\n{}", shot.map_or("", |shot| &shot.jpeg)).into_bytes()
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn body_is_one_json_line_then_the_picture() {
        let shot = Shot { jpeg: "/9j/AA==".into(), preview: vec![] };
        let text = String::from_utf8(body(Uuid::nil(), "треск\n\"в игре\"", Some("User@PC"), Some(&shot))).unwrap();
        let (head, picture) = text.split_once('\n').unwrap();
        let head: serde_json::Value = serde_json::from_str(head).unwrap();
        assert_eq!((head["message"].as_str(), picture), (Some("треск\n\"в игре\""), "/9j/AA=="));
        assert!(body(Uuid::nil(), "x", None, None).ends_with(b"\n"));
    }
    #[test]
    fn a_large_picture_is_shrunk_and_another_file_is_refused() {
        let dir = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../.tmp").join(format!("shot-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        // Noise is the worst case for JPEG: only a lower quality fits it into 1 MB.
        let (w, h) = (2600u32, 1500u32);
        let mut seed = 1u32;
        let noise: Vec<u8> = (0..w * h * 3).map(|_| { seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223); (seed >> 24) as u8 }).collect();
        let file = dir.join("снимок 1.png");
        let mut encoder = png::Encoder::new(std::fs::File::create(&file).unwrap(), w, h);
        encoder.set_color(png::ColorType::Rgb);
        encoder.set_compression(png::Compression::Fastest);
        encoder.write_header().unwrap().write_image_data(&noise).unwrap();
        let text = dir.join("text.png");
        std::fs::write(&text, "not a picture").unwrap();
        let made = shot(&Source::File(file)).unwrap().unwrap();
        assert!(made.jpeg.starts_with("/9j/") && made.jpeg.len() <= 1_400_000, "{}", made.jpeg.len());
        let preview = png::Decoder::new(std::io::Cursor::new(&made.preview)).read_info().unwrap();
        assert!(preview.info().width <= 256 && preview.info().height == 144);
        assert!(shot(&Source::File(text)).is_err());
        std::fs::remove_dir_all(dir).unwrap();
    }
}
