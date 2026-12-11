// SPDX-License-Identifier: GPL-3.0-or-later
//! The only unsafe boundary: the existing native chess engine's C ABI.

use std::{
    ffi::{CString, c_char, c_int, c_void},
    fs,
    path::{Component, Path},
    ptr::{self, NonNull},
};

use libloading::Library;
use serde::Deserialize;
use sha2::{Digest, Sha256};

pub const MAX_DEPTH: i32 = 95;

type Stop = Option<extern "C" fn() -> c_int>;
type Info = Option<extern "C" fn(*const c_char)>;
type SearchFn = unsafe extern "C" fn(
    *mut c_void,
    *const c_char,
    *const c_char,
    *const c_char,
    *const c_char,
    f64,
    f64,
    c_int,
    u64,
    Stop,
    Info,
    c_int,
    *mut c_char,
    usize,
) -> c_int;

pub struct Engine {
    create: unsafe extern "C" fn(c_int) -> *mut c_void,
    destroy: unsafe extern "C" fn(*mut c_void),
    evaluate: unsafe extern "C" fn(*const c_char) -> c_int,
    search: SearchFn,
    _library: Library,
}

#[derive(Deserialize)]
struct Manifest {
    abi: u32,
    binary: String,
    binary_sha256: String,
}

pub struct Search {
    pub score: i32,
    pub depth: u32,
    pub nodes: u64,
    pub elapsed_ms: f64,
    pub stopped: bool,
    pub variation: Vec<String>,
}

impl Engine {
    pub fn load(directory: &Path) -> Result<Self, Box<dyn std::error::Error>> {
        let directory = directory.canonicalize()?;
        let manifest: Manifest = serde_json::from_slice(&fs::read(directory.join("build.json"))?)?;
        let filename = Path::new(&manifest.binary);
        if manifest.abi != 1
            || !matches!(
                filename.components().collect::<Vec<_>>().as_slice(),
                [Component::Normal(_)]
            )
            || filename.extension().and_then(|ext| ext.to_str())
                != Some(std::env::consts::DLL_EXTENSION)
        {
            return Err("invalid native engine manifest".into());
        }
        let path = directory.join(filename).canonicalize()?;
        if path.parent() != Some(directory.as_path())
            || format!("{:x}", Sha256::digest(fs::read(&path)?)) != manifest.binary_sha256
        {
            return Err("native engine path or checksum does not match the manifest".into());
        }
        // The build directory is trusted local deployment input. The manifest checks
        // for accidental mismatches, and the library stays alive while symbols are used.
        unsafe {
            #[cfg(windows)]
            let library: Library = libloading::os::windows::Library::load_with_flags(
                path,
                libloading::os::windows::LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR
                    | libloading::os::windows::LOAD_LIBRARY_SEARCH_SYSTEM32,
            )?
            .into();
            #[cfg(not(windows))]
            let library = Library::new(path)?;
            let abi = library.get::<unsafe extern "C" fn() -> c_int>(b"sc_abi_version\0")?;
            if abi() != 1 {
                return Err("unsupported native engine ABI".into());
            }
            Ok(Self {
                create: *library.get(b"sc_create\0")?,
                destroy: *library.get(b"sc_destroy\0")?,
                evaluate: *library.get(b"sc_evaluate\0")?,
                search: *library.get(b"sc_search\0")?,
                _library: library,
            })
        }
    }

    pub fn evaluate(&self, fen: &str) -> Option<i32> {
        let fen = CString::new(fen).ok()?;
        // The engine borrows a NUL-terminated string for this call.
        let value = unsafe { (self.evaluate)(fen.as_ptr()) };
        (-29_000..29_000).contains(&value).then_some(value)
    }

    pub fn search(
        &self,
        fen: &str,
        moves: &str,
        hints: &str,
        cap: f64,
        soft: f64,
        depth: i32,
    ) -> Option<Search> {
        let fen = CString::new(fen).ok()?;
        let moves = CString::new(moves).ok()?;
        let hints = CString::new(hints).ok()?;
        // Each request owns its handle exclusively. All strings and the writable
        // result buffer outlive the call. The native ABI never keeps their pointers.
        let handle = NativeHandle {
            engine: self,
            raw: NonNull::new(unsafe { (self.create)(8) })?,
        };
        let mut output = [0u8; 8192];
        let status = unsafe {
            (self.search)(
                handle.raw.as_ptr(),
                fen.as_ptr(),
                moves.as_ptr(),
                ptr::null(),
                hints.as_ptr(),
                cap,
                soft,
                depth,
                0,
                None,
                None,
                1,
                output.as_mut_ptr().cast(),
                output.len(),
            )
        };
        if status != 0 {
            return None;
        }
        let end = output.iter().position(|byte| *byte == 0)?;
        let mut fields = std::str::from_utf8(&output[..end])
            .ok()?
            .split_ascii_whitespace();
        let score = fields.next()?.parse::<i32>().ok()?;
        let depth = fields.next()?.parse::<u32>().ok()?;
        let nodes = fields.next()?.parse().ok()?;
        let seconds = fields.next()?.parse::<f64>().ok()?;
        let stopped = match fields.next()? {
            "0" => false,
            "1" => true,
            _ => return None,
        };
        if !(-30_000..=30_000).contains(&score)
            || depth > 64
            || !seconds.is_finite()
            || seconds < 0.0
        {
            return None;
        }
        Some(Search {
            score,
            depth,
            nodes,
            elapsed_ms: (seconds * 100_000.0).round() / 100.0,
            stopped,
            variation: fields.map(str::to_owned).collect(),
        })
    }
}

struct NativeHandle<'a> {
    engine: &'a Engine,
    raw: NonNull<c_void>,
}

impl Drop for NativeHandle<'_> {
    fn drop(&mut self) {
        // This is the unique owner of the handle returned by sc_create.
        unsafe { (self.engine.destroy)(self.raw.as_ptr()) };
    }
}
