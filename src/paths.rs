//! Console drive letters to host folders.
//!
//! An Xbox title's package is mounted at `G:\`. GTA VI opens its archives
//! there (`G:\appdata0.rpf`, seen with XBOX_COMPAT_TRACE_FILES), and its
//! install folder holds exactly those files, so `G:\` maps to the folder the
//! executable was loaded from. Writes there still meet the install-folder
//! guard (`src/guard.rs`), as the package is read-only on the console too.

use crate::process::game_folder;

/// `path` with a console drive replaced by its host folder, NUL-terminated,
/// or `None` if it names no console drive.
pub fn translate(path: &[u16]) -> Option<Vec<u16>> {
    let drive = match path {
        [letter, colon, separator, ..]
            if *colon == u16::from(b':')
                && (*separator == u16::from(b'\\') || *separator == u16::from(b'/')) =>
        {
            char::from_u32(u32::from(*letter))?.to_ascii_uppercase()
        }
        _ => return None,
    };
    let root = match drive {
        'G' => game_folder()?,
        _ => return None,
    };
    let mut out = root;
    out.push(u16::from(b'\\'));
    out.extend(path[3..].iter().map(|&c| {
        if c == u16::from(b'/') {
            u16::from(b'\\')
        } else {
            c
        }
    }));
    out.push(0);
    Some(out)
}

/// Translates a NUL-terminated wide path in place of the caller's pointer.
/// The returned buffer must outlive any use of the pointer.
///
/// # Safety
/// `path` must be null or NUL-terminated.
pub unsafe fn translate_ptr(path: *const u16) -> (Option<Vec<u16>>, *const u16) {
    // SAFETY: The caller's contract.
    let translated = unsafe { crate::process::wide(path) }.and_then(|p| translate(&p));
    let pointer = translated.as_ref().map_or(path, |p| p.as_ptr());
    (translated, pointer)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn leaves_host_paths_alone() {
        let w = |s: &str| s.encode_utf16().collect::<Vec<_>>();
        assert_eq!(translate(&w("C:\\Windows\\notepad.exe")), None);
        assert_eq!(translate(&w("common:\\data\\version.txt")), None);
        assert_eq!(translate(&w("relative\\path")), None);
    }
}
