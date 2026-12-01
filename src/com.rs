//! Minimal COM objects for host implementations of Xbox interfaces.
//!
//! Each object starts with a vtable pointer and a reference count, like any
//! COM object the game's code calls through. A vtable has a fixed number of
//! slots: the methods the host implements, and a named trap in every other
//! slot (`IDStorageQueueX::slot 7`), so a call to a method nobody has
//! reverse-engineered yet reports exactly which one it was.

use crate::traps;
use std::{
    ffi::c_void,
    sync::atomic::{AtomicU32, Ordering},
};

pub const S_OK: i32 = 0;
pub const E_NOTIMPL: i32 = 0x8000_4001_u32 as i32;
pub const E_POINTER: i32 = 0x8000_4003_u32 as i32;
pub const E_NOINTERFACE: i32 = 0x8000_4002_u32 as i32;
pub const E_INVALIDARG: i32 = 0x8007_0057_u32 as i32;

/// `HRESULT_FROM_WIN32`.
pub fn from_win32(code: u32) -> i32 {
    if code == 0 {
        S_OK
    } else {
        ((code & 0xffff) | 0x8007_0000) as i32
    }
}

/// COM vtable followed by optional ABI fields, the host header and state.
#[repr(C)]
pub struct Object<T, Prefix = ()> {
    vtable: *const usize,
    pub(crate) prefix: Prefix,
    refs: AtomicU32,
    /// The IID the object was created for, if known. QueryInterface then
    /// answers only that and IUnknown; without one it answers anything.
    iid: Option<[u8; 16]>,
    interface: &'static str,
    pub value: T,
}

const IID_IUNKNOWN: [u8; 16] = [0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46];

/// Formats a GUID stored in memory.
pub fn guid_text(bytes: &[u8; 16]) -> String {
    let d1 = u32::from_le_bytes(bytes[..4].try_into().unwrap());
    let d2 = u16::from_le_bytes(bytes[4..6].try_into().unwrap());
    let d3 = u16::from_le_bytes(bytes[6..8].try_into().unwrap());
    let tail: String = bytes[10..].iter().map(|b| format!("{b:02x}")).collect();
    format!(
        "{d1:08x}-{d2:04x}-{d3:04x}-{:02x}{:02x}-{tail}",
        bytes[8], bytes[9]
    )
}

/// Reads a GUID the caller passed by pointer.
///
/// # Safety
/// `iid` must be null or point to 16 readable bytes.
pub unsafe fn read_iid(iid: *const c_void) -> Option<[u8; 16]> {
    // SAFETY: The caller's contract.
    (!iid.is_null()).then(|| unsafe { *iid.cast::<[u8; 16]>() })
}

impl<T> Object<T> {
    /// A new object with one reference, as `*mut c_void` for the caller.
    pub fn create(vtable: &'static [usize], value: T) -> *mut c_void {
        Self::create_for(vtable, "object", None, value)
    }

    /// A new object that answers QueryInterface only for `iid` and IUnknown.
    pub fn create_for(
        vtable: &'static [usize],
        interface: &'static str,
        iid: Option<[u8; 16]>,
        value: T,
    ) -> *mut c_void {
        Self::create_with_prefix(vtable, interface, iid, value, ())
    }
}

impl<T, Prefix> Object<T, Prefix> {
    pub fn create_with_prefix(
        vtable: &'static [usize],
        interface: &'static str,
        iid: Option<[u8; 16]>,
        value: T,
        prefix: Prefix,
    ) -> *mut c_void {
        Box::into_raw(Box::new(Object {
            vtable: vtable.as_ptr(),
            prefix,
            refs: AtomicU32::new(1),
            iid,
            interface,
            value,
        }))
        .cast()
    }

    /// # Safety
    /// `this` must point to a live object of this layout.
    pub unsafe fn get<'a>(this: *mut c_void) -> &'a Self {
        // SAFETY: The caller's contract.
        unsafe { &*this.cast::<Self>() }
    }
}

/// IUnknown::QueryInterface. An object created for a known IID answers
/// that IID and IUnknown and refuses (and logs once) anything else, so the
/// game never treats it as an interface it does not implement.
pub unsafe extern "system" fn query_interface<T>(
    this: *mut c_void,
    iid: *const c_void,
    out: *mut *mut c_void,
) -> i32 {
    // SAFETY: The object uses the default layout.
    unsafe { query_interface_with_prefix::<T, ()>(this, iid, out) }
}

unsafe extern "system" fn query_interface_with_prefix<T, Prefix>(
    this: *mut c_void,
    iid: *const c_void,
    out: *mut *mut c_void,
) -> i32 {
    if out.is_null() {
        return E_POINTER;
    }
    // SAFETY: `this` is a live Object<T>; `iid` is 16 bytes or null.
    let (object, requested) = unsafe { (Object::<T, Prefix>::get(this), read_iid(iid)) };
    if let (Some(own), Some(requested)) = (object.iid, requested) {
        if requested != own && requested != IID_IUNKNOWN {
            static LOGGED: std::sync::Mutex<std::collections::BTreeSet<[u8; 16]>> =
                std::sync::Mutex::new(std::collections::BTreeSet::new());
            if LOGGED
                .lock()
                .unwrap_or_else(|p| p.into_inner())
                .insert(requested)
            {
                let callers = crate::crash::callers(0, 2);
                eprintln!(
                    "COM: {} refused QueryInterface {{{}}}; called from {}",
                    object.interface,
                    guid_text(&requested),
                    callers.join(" <- ")
                );
            }
            // SAFETY: `out` is writable.
            unsafe { *out = std::ptr::null_mut() };
            return E_NOINTERFACE;
        }
    }
    // SAFETY: `this` is a live Object<T> and `out` is writable.
    unsafe {
        add_ref_with_prefix::<T, Prefix>(this);
        *out = this;
    }
    S_OK
}

pub unsafe extern "system" fn add_ref<T>(this: *mut c_void) -> u32 {
    // SAFETY: The object uses the default layout.
    unsafe { add_ref_with_prefix::<T, ()>(this) }
}

unsafe extern "system" fn add_ref_with_prefix<T, Prefix>(this: *mut c_void) -> u32 {
    // SAFETY: `this` is a live Object<T>.
    unsafe { Object::<T, Prefix>::get(this) }
        .refs
        .fetch_add(1, Ordering::AcqRel)
        + 1
}

pub unsafe extern "system" fn release<T>(this: *mut c_void) -> u32 {
    // SAFETY: The object uses the default layout.
    unsafe { release_with_prefix::<T, ()>(this) }
}

pub(crate) unsafe extern "system" fn release_with_prefix<T, Prefix>(this: *mut c_void) -> u32 {
    // SAFETY: `this` is a live Object<T>.
    let left = unsafe { Object::<T, Prefix>::get(this) }
        .refs
        .fetch_sub(1, Ordering::AcqRel)
        - 1;
    if left == 0 {
        // SAFETY: The last reference is gone; `create` boxed this object.
        drop(unsafe { Box::from_raw(this.cast::<Object<T, Prefix>>()) });
    }
    left
}

/// A vtable of `slots` entries for `interface`: IUnknown in slots 0-2,
/// `methods` at their slot numbers, and a named trap everywhere else. The
/// table lives for the rest of the process.
pub fn vtable<T>(interface: &str, slots: usize, methods: &[(usize, usize)]) -> &'static [usize] {
    vtable_with_prefix::<T, ()>(interface, slots, methods)
}

pub(crate) fn vtable_with_prefix<T, Prefix>(
    interface: &str,
    slots: usize,
    methods: &[(usize, usize)],
) -> &'static [usize] {
    let mut table = vec![0usize; slots];
    table[0] = query_interface_with_prefix::<T, Prefix> as *const () as usize;
    table[1] = add_ref_with_prefix::<T, Prefix> as *const () as usize;
    table[2] = release_with_prefix::<T, Prefix> as *const () as usize;
    for &(slot, address) in methods {
        table[slot] = address;
    }
    let empty: Vec<usize> = (0..slots).filter(|&slot| table[slot] == 0).collect();
    if !empty.is_empty() {
        let names = empty
            .iter()
            .map(|slot| format!("{interface}::slot {slot}"))
            .collect();
        let image = crate::crash::image_info();
        let (stubs, addresses) = traps::build(names, &image).expect("trap stubs");
        for (slot, address) in empty.into_iter().zip(addresses) {
            table[slot] = address;
        }
        std::mem::forget(stubs);
    }
    table.leak()
}
