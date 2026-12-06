//! C++ `thread_local` destructors: `__cxa_thread_atexit` (clang emits calls to it
//! under emulated TLS too).
//!
//! A per-thread LIFO dtor list lives under a VDSO TLS key; the key's destructor
//! runs the list at thread exit, together with the dtors registered while it
//! runs. The emulated-TLS storage that the objects live in outlasts every
//! destructor on the thread (emutls.rs).
//!
//! Known limitation (see docs/libc.md, "Known limitations"): dtors run on
//! *thread* exit; `main` returning ends the process via proc_exit without
//! draining the main thread's keys. Revisit when mlibc's exit() lands (M2).

use alloc::boxed::Box;
use alloc::vec::Vec;
use core::sync::atomic::{AtomicUsize, Ordering};

type CxaDtor = unsafe extern "C" fn(*mut u8);
type DtorList = Vec<(CxaDtor, usize)>;

static CXA_KEY: AtomicUsize = AtomicUsize::new(0); // 0 = key not created yet

unsafe extern "C" fn run_dtors(p: *mut u8) {
    if p.is_null() {
        return;
    }
    let list = p as *mut DtorList;
    // The VDSO takes a value out of its key before the destructor runs. Put the
    // list back: a dtor that registers another one adds it to this list.
    let key = CXA_KEY.load(Ordering::Acquire);
    unsafe { moto_rt::tls::set(key, p) };
    // Borrowed anew for each entry: the dtor it runs can push.
    while let Some((dtor, obj)) = unsafe { (&mut *list).pop() } {
        unsafe { dtor(obj as *mut u8) };
    }
    unsafe {
        moto_rt::tls::set(key, core::ptr::null_mut());
        drop(Box::from_raw(list));
    }
}

/// Whether the calling thread has registered dtors that have yet to run.
pub(crate) fn pending() -> bool {
    let key = CXA_KEY.load(Ordering::Acquire);
    key != 0 && !unsafe { moto_rt::tls::get(key) }.is_null()
}

fn cxa_key() -> usize {
    let key = CXA_KEY.load(Ordering::Acquire);
    if key != 0 {
        return key;
    }
    let new_key = moto_rt::tls::create(Some(run_dtors));
    match CXA_KEY.compare_exchange(0, new_key, Ordering::AcqRel, Ordering::Acquire) {
        Ok(_) => new_key,
        Err(winner) => {
            unsafe { moto_rt::tls::destroy(new_key) };
            winner
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn __cxa_thread_atexit(
    dtor: CxaDtor,
    obj: *mut u8,
    _dso_symbol: *mut u8,
) -> i32 {
    let key = cxa_key();
    let mut list_ptr = unsafe { moto_rt::tls::get(key) } as *mut DtorList;
    if list_ptr.is_null() {
        list_ptr = Box::into_raw(Box::new(DtorList::new()));
        unsafe { moto_rt::tls::set(key, list_ptr as *mut u8) };
    }
    unsafe { &mut *list_ptr }.push((dtor, obj as usize));
    0
}
