//! A local path as an agent is shown it, with the home folder, which names the
//! user, as `~`, and the same path as it comes back. Only a shell expands `~`,
//! and an agent that quotes the path has none.
use std::path::PathBuf;

/// The path that `path` stands for: `~/evidence` is in the home folder.
pub fn home_path(path: impl Into<PathBuf>) -> PathBuf {
    let path = path.into();
    if let Some(home) = crate::platform::home_dir()
        && let Ok(rest) = path.strip_prefix("~")
    {
        return PathBuf::from(home).join(rest);
    }
    path
}

/// `text` with the home folder of each path in it as `~`.
pub fn shown(text: &str) -> String {
    match crate::platform::home_dir().and_then(|home| home.into_string().ok()) {
        Some(home) if home.len() > 1 => text.replace(&home, "~"),
        _ => text.to_owned(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_path_comes_back_as_it_was_shown() {
        let home = PathBuf::from(crate::platform::home_dir().expect("home folder"));
        let session = home.join("sessions").join("7 a");
        let separator = std::path::MAIN_SEPARATOR;
        assert_eq!(
            shown(&session.display().to_string()),
            format!("~{separator}sessions{separator}7 a")
        );
        assert_eq!(home_path("~/sessions/7 a"), session);
        assert_eq!(home_path("~"), home);
        for other in ["~someone/a", "/tmp/~/a", "a/~", ""] {
            assert_eq!(home_path(other), PathBuf::from(other));
        }
    }
}
