//! lnome: linked shader programs kept on disk.
//!
//! Compiling takes the driver long (about 0.4 s for all of lnome's with NVIDIA's), and its
//! compiler's memory (30 to 60 MB) then stays with the program for good. Drivers have caches of
//! their own, but NVIDIA's has one file per running copy of a program: what one copy compiles
//! while another runs isn't found by the next.
//!
//! A file holds one program: a checksum, the driver's format and the driver's data. Its name comes
//! from the driver, its version and the sources, so nothing in here is ever out of date. Whatever
//! is wrong with a file, the program is compiled as if there was none.

use std::collections::HashSet;
use std::ffi::CStr;
use std::path::{Path, PathBuf};
use std::sync::Mutex;
use std::time::Duration;
use std::{fs, process};

use super::ffi;

/// What's done about the first program that isn't there, before this process compiles it itself.
pub type OnMissing = Box<dyn FnOnce(&Path) + Send>;

struct Store {
    dir: PathBuf,
    /// Needed since the store was set.
    used: HashSet<PathBuf>,
    on_missing: Option<OnMissing>,
}

static STORE: Mutex<Option<Store>> = Mutex::new(None);

/// Keeps every program linked from now on in this folder. The first time one is missing,
/// `on_missing` can have another process add it.
pub fn keep_programs_in(dir: PathBuf, on_missing: Option<OnMissing>) {
    *STORE.lock().unwrap() = Some(Store {
        dir,
        used: HashSet::new(),
        on_missing,
    });
}

/// Deletes the programs this process didn't need, if they're older than `age`.
pub fn forget_unused_programs(age: Duration) {
    let store = STORE.lock().unwrap();
    let Some(store) = &*store else { return };
    for entry in fs::read_dir(&store.dir).into_iter().flatten().flatten() {
        let path = entry.path();
        let ours = path.extension().is_some_and(|ext| ext == "program");
        let old = || {
            let modified = entry.metadata().and_then(|meta| meta.modified()).ok()?;
            Some(modified.elapsed().ok()? >= age)
        };
        if ours && !store.used.contains(&path) && old() == Some(true) {
            let _ = fs::remove_file(path);
        }
    }
}

/// FNV-1a: the same everywhere and always, unlike the standard library's.
fn hash(seed: u64, parts: &[&[u8]]) -> u64 {
    let mut h = 0xcbf2_9ce4_8422_2325 ^ seed;
    let mut add = |byte: u8| h = (h ^ u64::from(byte)).wrapping_mul(0x0000_0100_0000_01b3);
    for part in parts {
        part.len().to_le_bytes().into_iter().for_each(&mut add);
        part.iter().copied().for_each(&mut add);
    }
    h
}

const HEADER: usize = 12;

/// File contents -> the driver's format and data, if they're whole.
fn unpack(file: &[u8]) -> Option<(u32, &[u8])> {
    let (sum, rest) = file.split_at_checked(8)?;
    let (format, data) = rest.split_at_checked(HEADER - 8)?;
    if data.is_empty() || u64::from_le_bytes(sum.try_into().ok()?) != hash(0, &[rest]) {
        return None;
    }
    Some((u32::from_le_bytes(format.try_into().ok()?), data))
}

fn pack(format: u32, data: &[u8]) -> Vec<u8> {
    let mut rest = format.to_le_bytes().to_vec();
    rest.extend_from_slice(data);
    let mut file = hash(0, &[&rest]).to_le_bytes().to_vec();
    file.append(&mut rest);
    file
}

/// A program's place in the store.
pub(super) struct Entry(PathBuf);

impl Entry {
    /// None: nothing is kept, or this driver can't hand programs out.
    pub(super) unsafe fn new(gl: &ffi::Gles2, vert: &str, frag: &str) -> Option<Self> {
        let mut store = STORE.lock().unwrap();
        let store = store.as_mut()?;
        if !gl.GetProgramBinary.is_loaded() || !gl.ProgramBinary.is_loaded() {
            return None;
        }
        let mut formats = 0;
        gl.GetIntegerv(ffi::NUM_PROGRAM_BINARY_FORMATS, &mut formats);
        if formats < 1 {
            while gl.GetError() != ffi::NO_ERROR {} // OpenGL ES 2 doesn't know the question
            return None;
        }
        let driver = [ffi::VENDOR, ffi::RENDERER, ffi::VERSION].map(|what| {
            let s = gl.GetString(what);
            if s.is_null() {
                &[][..]
            } else {
                CStr::from_ptr(s.cast()).to_bytes()
            }
        });
        let parts = [driver[0], driver[1], driver[2], vert.as_bytes(), frag.as_bytes()];
        let name = format!("{:016x}{:016x}.program", hash(0, &parts), hash(1, &parts));
        let path = store.dir.join(name);
        store.used.insert(path.clone());
        Some(Self(path))
    }

    pub(super) unsafe fn load(&self, gl: &ffi::Gles2) -> Option<ffi::types::GLuint> {
        if let Some(program) = self.read(gl) {
            return Some(program);
        }
        let (on_missing, dir) = {
            let mut store = STORE.lock().unwrap();
            let store = store.as_mut()?;
            (store.on_missing.take()?, store.dir.clone())
        };
        on_missing(&dir);
        self.read(gl)
    }

    unsafe fn read(&self, gl: &ffi::Gles2) -> Option<ffi::types::GLuint> {
        let file = fs::read(&self.0).ok()?;
        let (format, data) = unpack(&file)?;
        let program = gl.CreateProgram();
        gl.ProgramBinary(program, format, data.as_ptr().cast(), data.len() as i32);
        let mut status = ffi::FALSE as i32;
        gl.GetProgramiv(program, ffi::LINK_STATUS, &mut status);
        if status == ffi::FALSE as i32 {
            // The driver may have changed without its version changing.
            while gl.GetError() != ffi::NO_ERROR {}
            gl.DeleteProgram(program);
            return None;
        }
        Some(program)
    }

    pub(super) unsafe fn save(&self, gl: &ffi::Gles2, program: ffi::types::GLuint) {
        let mut len = 0;
        gl.GetProgramiv(program, ffi::PROGRAM_BINARY_LENGTH, &mut len);
        if len < 1 {
            return;
        }
        let mut data = vec![0u8; len as usize];
        let (mut written, mut format) = (0, 0);
        gl.GetProgramBinary(program, len, &mut written, &mut format, data.as_mut_ptr().cast());
        if written < 1 {
            while gl.GetError() != ffi::NO_ERROR {}
            return;
        }
        data.truncate(written as usize);
        // Not worth a warning: it's compiled again next time.
        let _ = write(&self.0, &pack(format, &data));
    }
}

/// All of it or nothing: another process may be reading, or the power may go.
fn write(path: &Path, file: &[u8]) -> std::io::Result<()> {
    fs::create_dir_all(path.parent().unwrap())?;
    let tmp = path.with_extension(format!("{}.tmp", process::id()));
    fs::write(&tmp, file)
        .and_then(|()| fs::rename(&tmp, path))
        .inspect_err(|_| {
            let _ = fs::remove_file(&tmp);
        })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn damaged_files_are_not_used() {
        let file = pack(7, b"program");
        assert_eq!(unpack(&file), Some((7, &b"program"[..])));
        for len in 0..file.len() {
            assert_eq!(unpack(&file[..len]), None);
        }
        for i in 0..file.len() {
            let mut bad = file.clone();
            bad[i] ^= 1;
            assert_eq!(unpack(&bad), None);
        }
    }

    #[test]
    fn sources_do_not_run_into_each_other() {
        assert_ne!(hash(0, &[b"ab", b"c"]), hash(0, &[b"a", b"bc"]));
        assert_ne!(hash(0, &[b"ab"]), hash(1, &[b"ab"]));
    }
}
