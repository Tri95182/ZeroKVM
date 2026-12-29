//! Our files, in $HOME/.config/zerokvm/web, for this user only.

use std::fs::{self, DirBuilder, OpenOptions, Permissions};
use std::io::{self, Write};
use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt, PermissionsExt};
use std::path::{Path, PathBuf};

pub struct Files(PathBuf);

impl Files {
    pub fn open(dir: PathBuf) -> io::Result<Files> {
        DirBuilder::new().recursive(true).mode(0o700).create(&dir)?;
        fs::set_permissions(&dir, Permissions::from_mode(0o700))?;
        Ok(Files(dir))
    }

    pub fn home() -> io::Result<Files> {
        let home = std::env::var_os("HOME").filter(|h| Path::new(h).is_absolute());
        let home = home.ok_or_else(|| io::Error::other("HOME isn't set"))?;
        Files::open(Path::new(&home).join(".config/zerokvm/web"))
    }

    /// None if it isn't there or isn't text.
    pub fn read(&self, name: &str) -> Option<String> {
        fs::read_to_string(self.0.join(name)).ok()
    }

    /// All or nothing, even if the power goes.
    pub fn write(&self, name: &str, text: &str) -> io::Result<()> {
        let new = self.0.join(format!("{name}.new"));
        let _ = fs::remove_file(&new);
        let mut f = OpenOptions::new().write(true).create_new(true).mode(0o600).open(&new)?;
        f.write_all(text.as_bytes())?;
        f.sync_all()?;
        fs::rename(&new, self.0.join(name))
    }
}

pub fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

pub fn unhex(text: &str) -> Option<Vec<u8>> {
    if !text.len().is_multiple_of(2) || !text.is_ascii() {
        return None;
    }
    (0..text.len()).step_by(2).map(|i| u8::from_str_radix(&text[i..i + 2], 16).ok()).collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn private() {
        let dir = std::env::temp_dir().join(format!("zerokvm-web-test-{}", std::process::id()));
        let f = Files::open(dir.clone()).unwrap();
        f.write("a", "one").unwrap();
        f.write("a", "two").unwrap();
        assert_eq!(f.read("a").as_deref(), Some("two"));
        let mode = |p: &Path| fs::metadata(p).unwrap().permissions().mode() & 0o777;
        assert_eq!((mode(&dir), mode(&dir.join("a"))), (0o700, 0o600));
        fs::remove_dir_all(dir).unwrap();
        assert_eq!(unhex(&hex(&[0, 171, 255])), Some(vec![0, 171, 255]));
        assert_eq!(unhex("abc"), None);
    }
}
