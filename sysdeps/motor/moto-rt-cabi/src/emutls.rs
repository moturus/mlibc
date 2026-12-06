//! Emulated-TLS runtime: `__emutls_get_address`, implemented directly over the
//! VDSO's key-based TLS (instead of compiler-rt's pthread-based emutls.c).
//!
//! Design: one VDSO TLS key holds a per-thread growable slot array; each
//! `_Thread_local` variable lazily gets a process-wide 1-based index and
//! per-thread storage.
//!
//! The storage has the lifetime of its thread: it is released when every
//! destructor on the thread is done. The VDSO gives that turn to the key a
//! thread names in key 0, which is never created (rt.vdso/src/rt_tls.rs,
//! LAST_KEY_SLOT): that key's destructor is left out of the destructor rounds
//! and runs when they are over. libc's own per-thread state takes its turn in
//! the same call, before the storage goes (`__moto_rt_thread_libc`).
//!
//! The control-struct layout must match clang's `__emutls_v.*` lowering
//! (llvm/lib/CodeGen/LowerEmuTLS.cpp): { size, align, index, default_value },
//! all pointer-sized. The compiler-rt copy of `__emutls_get_address` must NOT
//! be linked (delete emutls.c.o from libclang_rt.builtins*.a).

use alloc::boxed::Box;
use alloc::vec::Vec;
use core::alloc::Layout;
use core::sync::atomic::{AtomicUsize, Ordering};

/// Must match clang's __emutls_v.<name> layout exactly.
#[repr(C)]
pub struct EmutlsControl {
    size: usize,
    align: usize,
    /// 0 = no index assigned yet; written only via atomics (we are the only accessor).
    index: AtomicUsize,
    /// Initial-value template, or null for zero-init.
    default_value: *const u8,
}

static NEXT_INDEX: AtomicUsize = AtomicUsize::new(1);
static EMUTLS_KEY: AtomicUsize = AtomicUsize::new(0); // 0 = key not created yet

/// Where a thread tells the VDSO which of its keys comes last.
const LAST_KEY_SLOT: moto_rt::tls::Key = 0;

/// libc's part of the end of a thread: called with its argument when every
/// destructor on the thread is done. It returns nonzero if it ran destructors
/// of its own, to be called again after another turn of everything else, and
/// zero once it has released its state.
type LibcHook = unsafe extern "C" fn(*mut u8) -> i32;

/// A thread's storage, kept under EMUTLS_KEY.
struct ThreadSlots {
    slots: Vec<Option<(usize /* ptr */, Layout)>>,
    /// Set by the first call of the exit destructor, which only puts the
    /// storage back. A VDSO that does not know of last keys calls in every
    /// round of destructors: the storage then waits for the second round,
    /// and for the C++ `thread_local` destructors (cxa.rs).
    waited: bool,
    libc: Option<(LibcHook, usize)>,
}

unsafe extern "C" fn slots_dtor(p: *mut u8) {
    if p.is_null() {
        return;
    }
    let thread = p as *mut ThreadSlots;
    // The VDSO takes a value out of its key before the destructor runs. Put
    // it back: what libc's hook runs finds the storage, and a value still
    // there on return asks for another call, after the rounds that follow.
    let key = emutls_key();
    unsafe { moto_rt::tls::set(key, p) };
    if !unsafe { (*thread).waited } || crate::cxa::pending() {
        unsafe { (*thread).waited = true };
        return;
    }
    // Every other destructor on the thread is done.
    if let Some((hook, arg)) = unsafe { (*thread).libc } {
        if unsafe { hook(arg as *mut u8) } != 0 {
            return;
        }
        unsafe { (*thread).libc = None };
    }
    unsafe { moto_rt::tls::set(key, core::ptr::null_mut()) };
    let thread = unsafe { Box::from_raw(thread) };
    for (ptr, layout) in thread.slots.iter().flatten() {
        unsafe { alloc::alloc::dealloc(*ptr as *mut u8, *layout) };
    }
}

fn emutls_key() -> usize {
    let key = EMUTLS_KEY.load(Ordering::Acquire);
    if key != 0 {
        return key;
    }
    let new_key = moto_rt::tls::create(Some(slots_dtor));
    match EMUTLS_KEY.compare_exchange(0, new_key, Ordering::AcqRel, Ordering::Acquire) {
        Ok(_) => new_key,
        Err(winner) => {
            unsafe { moto_rt::tls::destroy(new_key) };
            winner
        }
    }
}

/// The calling thread's storage, made on first use.
fn thread_slots() -> &'static mut ThreadSlots {
    let key = emutls_key();
    let mut thread = unsafe { moto_rt::tls::get(key) } as *mut ThreadSlots;
    if thread.is_null() {
        thread = Box::into_raw(Box::new(ThreadSlots {
            slots: Vec::new(),
            waited: false,
            libc: None,
        }));
        unsafe {
            moto_rt::tls::set(key, thread as *mut u8);
            moto_rt::tls::set(LAST_KEY_SLOT, key as *mut u8);
        }
    }
    unsafe { &mut *thread }
}

/// For libc: registers its hook for the end of the calling thread.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn __moto_rt_thread_libc(hook: LibcHook, arg: *mut u8) {
    thread_slots().libc = Some((hook, arg as usize));
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn __emutls_get_address(control: *mut EmutlsControl) -> *mut u8 {
    let control = unsafe { &*control };

    let mut index = control.index.load(Ordering::Acquire);
    if index == 0 {
        let candidate = NEXT_INDEX.fetch_add(1, Ordering::Relaxed);
        index =
            match control
                .index
                .compare_exchange(0, candidate, Ordering::AcqRel, Ordering::Acquire)
            {
                Ok(_) => candidate,
                Err(winner) => winner, // lost the race; `candidate` becomes an unused gap
            };
    }

    let slots = &mut thread_slots().slots;
    if slots.len() < index {
        slots.resize(index, None);
    }
    let slot = &mut slots[index - 1];
    if slot.is_none() {
        let layout = Layout::from_size_align(control.size.max(1), control.align.max(1)).unwrap();
        let p = if control.default_value.is_null() {
            unsafe { alloc::alloc::alloc_zeroed(layout) }
        } else {
            let p = unsafe { alloc::alloc::alloc(layout) };
            unsafe { core::ptr::copy_nonoverlapping(control.default_value, p, control.size) };
            p
        };
        assert!(!p.is_null());
        *slot = Some((p as usize, layout));
    }
    slot.as_ref().unwrap().0 as *mut u8
}
