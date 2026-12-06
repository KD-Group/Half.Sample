use crate::SamplingError;
use std::path::{Path, PathBuf};

pub(crate) fn resolve(explicit: Option<&Path>) -> Result<PathBuf, SamplingError> {
    if let Some(path) = explicit {
        if !path.is_absolute() {
            return Err(SamplingError::Configuration(format!(
                "Half.Sample executable must be an absolute path: '{}'",
                path.display()
            )));
        }
        let metadata = path.metadata().map_err(|e| {
            SamplingError::transport("open executable", format!("{}: {e}", path.display()))
        })?;
        if !metadata.is_file() {
            return Err(SamplingError::Configuration(format!(
                "Half.Sample executable is not a regular file: {}",
                path.display()
            )));
        }
        return Ok(path.to_owned());
    }
    #[cfg(all(windows, target_arch = "x86_64"))]
    {
        bundled::resolve()
    }
    #[cfg(not(all(windows, target_arch = "x86_64")))]
    {
        Err(SamplingError::Configuration(
        "The bundled Half.Sample runtime requires Windows x64. Configure an absolute path to a compatible local runtime.".into()
    ))
    }
}

#[cfg(all(windows, target_arch = "x86_64"))]
mod bundled {
    use super::*;
    use sha2::{Digest, Sha256};
    use std::{
        env,
        fs::{self, File, OpenOptions},
        io::{self, Write},
    };

    const IMAGE: &[u8] = include_bytes!("../runtime/windows-x86_64/sample.exe");

    pub(super) fn resolve() -> Result<PathBuf, SamplingError> {
        let root = env::var_os("LOCALAPPDATA").map(PathBuf::from).filter(|p| p.is_absolute())
            .ok_or_else(|| SamplingError::Configuration(
                "LOCALAPPDATA must name an absolute per-user directory for the Half.Sample runtime".into()
            ))?;
        let hash = Sha256::digest(IMAGE);
        let digest: String = hash.iter().map(|b| format!("{b:02x}")).collect();
        let dir = root
            .join("Half.Sample/runtime")
            .join(env!("CARGO_PKG_VERSION"))
            .join(digest);
        let executable = dir.join("sample.exe");
        install(&dir, &executable, &hash).map_err(|error| {
            SamplingError::transport(
                "prepare bundled runtime",
                format!("{}: {error}", executable.display()),
            )
        })?;
        Ok(executable)
    }

    fn verified(path: &Path, hash: &[u8]) -> io::Result<bool> {
        let metadata = match fs::symlink_metadata(path) {
            Ok(metadata) => metadata,
            Err(error) if error.kind() == io::ErrorKind::NotFound => return Ok(false),
            Err(error) => return Err(error),
        };
        if !metadata.is_file() || metadata.len() != IMAGE.len() as u64 {
            return Ok(false);
        }
        Ok(Sha256::digest(fs::read(path)?).as_slice() == hash)
    }

    fn install(dir: &Path, executable: &Path, hash: &[u8]) -> io::Result<()> {
        fs::create_dir_all(dir)?;
        // An OS lock serializes installers and releases automatically if a process exits.
        let lock = OpenOptions::new()
            .read(true)
            .write(true)
            .create(true)
            .truncate(false)
            .open(dir.join("install.lock"))?;
        lock.lock()?;
        if verified(executable, hash)? {
            return Ok(());
        }

        // All writers hold the same lock, so any staging file here is from an interrupted install.
        let staging = dir.join("sample.tmp");
        match fs::remove_file(&staging) {
            Ok(()) => (),
            Err(error) if error.kind() == io::ErrorKind::NotFound => (),
            Err(error) => return Err(error),
        }
        let mut file = File::create_new(&staging)?;
        file.write_all(IMAGE)?;
        file.sync_all()?;
        drop(file);
        if !verified(&staging, hash)? {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "staged runtime SHA-256 verification failed",
            ));
        }
        fs::rename(staging, executable)
    }
}
