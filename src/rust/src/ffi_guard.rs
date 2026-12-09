//! Catches Rust panics at the bridge to C++ (decision D-16).
//!
//! zcashd-compat used to build Rust with `panic = "abort"`, so a panic in Common or in
//! this crate on one block crashed the node, and the crash repeated on every restart.
//! Zakura unwinds instead. The release profile now unwinds too, and every consensus and
//! mempool entry point runs its body under [`guard`]. A caught panic becomes an error
//! that names the entry point. The C++ caller maps it to `CValidationState::Error`, which
//! leaves the block retryable and adds no DoS score.

use std::any::Any;
use std::panic::{self, AssertUnwindSafe};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;

/// The prefix of every error that [`guard`] returns for a caught panic.
pub(crate) const PANIC_PREFIX: &str = "Rust panic in ";

/// Whether a test armed a panic at an entry point. Production never sets it, so the
/// guard reads one atomic flag and skips the lock.
static TEST_PANIC_ARMED: AtomicBool = AtomicBool::new(false);
/// The entry point at which a test armed a panic.
static TEST_PANIC_ENTRY: Mutex<String> = Mutex::new(String::new());

/// Runs `f`, and returns an error that names `entry` if `f` panics.
///
/// The error message starts with [`PANIC_PREFIX`]. The panic is logged through
/// `tracing`, with its message when the payload is a string.
pub(crate) fn guard<T>(entry: &'static str, f: impl FnOnce() -> T) -> Result<T, String> {
    panic::catch_unwind(AssertUnwindSafe(|| {
        panic_if_armed(entry);
        f()
    }))
    .map_err(|payload| {
        let message = payload_message(payload.as_ref());
        tracing::error!(entry, message, "Caught a Rust panic at the bridge");
        format!("{}{}: {}", PANIC_PREFIX, entry, message)
    })
}

/// Runs `f`, which can fail, and returns its error or an error for a caught panic.
pub(crate) fn guard_result<T, E: ToString>(
    entry: &'static str,
    f: impl FnOnce() -> Result<T, E>,
) -> Result<T, String> {
    guard(entry, f)?.map_err(|e| e.to_string())
}

fn payload_message(payload: &(dyn Any + Send)) -> &str {
    if let Some(message) = payload.downcast_ref::<&'static str>() {
        message
    } else if let Some(message) = payload.downcast_ref::<String>() {
        message
    } else {
        "non-string panic payload"
    }
}

fn panic_if_armed(entry: &'static str) {
    if TEST_PANIC_ARMED.load(Ordering::Acquire) {
        let armed = TEST_PANIC_ENTRY
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        if *armed == entry {
            panic!("test-only panic at {}", entry);
        }
    }
}

/// Makes the next calls to the entry point `entry` panic inside the guard, until
/// [`test_only_disarm_panic`] runs. Tests use it to check that every entry point
/// returns an error instead of aborting.
pub(crate) fn test_only_arm_panic(entry: &str) {
    *TEST_PANIC_ENTRY
        .lock()
        .unwrap_or_else(|e| e.into_inner()) = entry.to_owned();
    TEST_PANIC_ARMED.store(true, Ordering::Release);
}

/// Undoes [`test_only_arm_panic`].
pub(crate) fn test_only_disarm_panic() {
    TEST_PANIC_ARMED.store(false, Ordering::Release);
    TEST_PANIC_ENTRY
        .lock()
        .unwrap_or_else(|e| e.into_inner())
        .clear();
}

/// Panics inside the guard, as a test of the guard itself.
pub(crate) fn test_only_panic_in_guard() -> Result<(), String> {
    guard("test_only_panic_in_guard", || {
        panic!("test-only panic");
    })
}

#[cfg(test)]
mod tests {
    use super::{guard, guard_result, test_only_arm_panic, test_only_disarm_panic, PANIC_PREFIX};

    #[test]
    fn a_panic_becomes_an_error_that_names_the_entry_point() {
        let err = guard("entry", || -> u32 { panic!("boom") }).unwrap_err();
        assert_eq!(err, format!("{}entry: boom", PANIC_PREFIX));

        let err = guard("entry", || -> u32 { panic!("{}", 7) }).unwrap_err();
        assert_eq!(err, format!("{}entry: 7", PANIC_PREFIX));
    }

    #[test]
    fn results_pass_through() {
        assert_eq!(guard("entry", || 3), Ok(3));
        assert_eq!(guard_result("entry", || Ok::<_, String>(3)), Ok(3));
        assert_eq!(
            guard_result("entry", || Err::<u32, _>("bad")),
            Err("bad".to_owned())
        );
    }

    #[test]
    fn an_armed_entry_point_panics() {
        test_only_arm_panic("armed");
        assert!(guard("armed", || ()).unwrap_err().starts_with(PANIC_PREFIX));
        assert_eq!(guard("other", || 1), Ok(1));
        test_only_disarm_panic();
        assert_eq!(guard("armed", || 1), Ok(1));
    }
}
