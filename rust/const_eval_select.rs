// SPDX-License-Identifier: GPL-2.0

//! Functions that behave differently between const evaluation and runtime.
//!
//! This crate serves the same purpose as the `const_eval_select` Rust compiler intrinsic, but
//! implemented using linking tricks.
//!
//! For details on constant evaluation in Rust, please see the [Reference][const-eval].
//!
//! [const-eval]: https://doc.rust-lang.org/reference/const_eval.html

#![no_std]

/// Panics if executed in [const context][const-context], or triggers a build error if not.
///
/// This will trigger a build error if the optimizer does not optimise away the call.
///
/// It is used by `build_assert!` in the kernel crate, allowing checking of
/// conditions that could be checked statically, but could not be enforced in
/// Rust yet (e.g. perform some checks in [const functions][const-functions], but those
/// functions could still be called in the runtime).
///
/// [const-context]: https://doc.rust-lang.org/reference/const_eval.html#const-context
/// [const-functions]: https://doc.rust-lang.org/reference/const_eval.html#const-functions
#[cfg(any(const_eval, CONFIG_RUST_BUILD_ASSERT_ALLOW))]
#[inline(never)]
#[cold]
#[export_name = "rust_build_error"]
#[track_caller]
pub const fn build_error(msg: &'static str) -> ! {
    panic!("{}", msg);
}

/// Assert that the code is in const evaluation.
///
/// Triggers a build error if called at runtime.
#[cfg(any(const_eval, CONFIG_RUST_BUILD_ASSERT_ALLOW))]
#[inline(never)]
#[export_name = "rust_const_eval_called_at_runtime"]
#[track_caller]
pub const fn assert_in_const_eval() {
    #[cfg(not(const_eval))]
    panic!("#[const_only] function called at runtime");
}
