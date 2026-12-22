// SPDX-License-Identifier: GPL-2.0

//! Builtins that `core` needs.
//!
//! At the moment, some builtins are required that should not be. For instance,
//! [`core`] has 128-bit integers functionality which we should not be compiling
//! in. We will work with upstream [`core`] to provide feature flags to disable
//! the parts we do not need. For the moment, we define them to [`panic!`] at
//! runtime for simplicity to catch mistakes, instead of performing surgery
//! on `core.o`.
//!
//! Some builtins need to be implemented instead of panicking. For instance,
//! on ARM, `core` uses `u64` division to format integers, so
//! `__aeabi_uldivmod` is implemented here.
//!
//! The stubs are here and not in `compiler_builtins`, because the compiler
//! would otherwise decide to convert calls to [`panic!`] into
//! `core::intrinsics::abort`, i.e. a trap that would print no message -- please
//! see <https://github.com/rust-lang/rust/pull/122580> and
//! <https://github.com/rust-lang/rust/issues/165399>.
//!
//! The stubs are weakened in `rust/Makefile`. Otherwise, when `objtool` checks
//! `vmlinux.o` (e.g. with `CONFIG_X86_KERNEL_IBT`), it finds that the stubs do
//! not return and warns that they are not marked as noreturn. `objtool` does
//! not do this check for weak functions.

#![no_std]
//
// Stable since Rust 1.88.0.
#![feature(naked_functions)]

macro_rules! define_panicking_intrinsics(
    ($reason: tt, { $($ident: ident, )* }) => {
        $(
            #[export_name = concat!("__rust", stringify!($ident))]
            extern "C" fn $ident() {
                panic!(concat!(stringify!($ident), " called: ", $reason));
            }
        )*
    }
);

define_panicking_intrinsics!("`f32` should not be used", {
    __addsf3,
    __eqsf2,
    __extendsfdf2,
    __gesf2,
    __lesf2,
    __ltsf2,
    __mulsf3,
    __nesf2,
    __truncdfsf2,
    __unordsf2,
});

define_panicking_intrinsics!("`f64` should not be used", {
    __adddf3,
    __eqdf2,
    __ledf2,
    __ltdf2,
    __muldf3,
    __unorddf2,
});

define_panicking_intrinsics!("`i128` should not be used", {
    __ashrti3,
    __muloti4,
    __multi3,
});

define_panicking_intrinsics!("`u128` should not be used", {
    __ashlti3,
    __lshrti3,
    __udivmodti4,
    __udivti3,
    __umodti3,
});

#[cfg(target_arch = "arm")]
define_panicking_intrinsics!("`f32` should not be used", {
    __aeabi_fadd,
    __aeabi_fmul,
    __aeabi_fcmpeq,
    __aeabi_fcmple,
    __aeabi_fcmplt,
    __aeabi_fcmpun,
});

#[cfg(target_arch = "arm")]
define_panicking_intrinsics!("`f64` should not be used", {
    __aeabi_dadd,
    __aeabi_dmul,
    __aeabi_dcmple,
    __aeabi_dcmplt,
    __aeabi_dcmpun,
});

// `core` uses `u64` division, for example to format integers, and the kernel
// does not provide `__aeabi_uldivmod`. Only calls from `core` are redirected
// here (see `redirect-intrinsics` in `rust/Makefile`), so other code that uses
// `u64` division still fails to link.
//
// `__aeabi_uldivmod` returns the quotient in r0:r1 and the remainder in r2:r3.
// A normal `extern "C"` function cannot return a value this way, so it is a
// naked function written in assembly. It calls `div64_u64_rem()`.
//
// The `extern "C"` signature does not describe the real arguments and return
// values. It is there because a naked function cannot use the Rust ABI.
//
// TODO: Use `extern "custom"` once the minimum Rust version supports it.

/// # Safety
///
/// Callers must use the calling convention of `__aeabi_uldivmod`: the dividend
/// in r0:r1 and the divisor in r2:r3.
#[cfg(target_arch = "arm")]
#[cfg_attr(CONFIG_RUSTC_HAS_UNSAFE_NAKED, unsafe(naked))]
#[cfg_attr(not(CONFIG_RUSTC_HAS_UNSAFE_NAKED), naked)]
#[export_name = "__rust__aeabi_uldivmod"]
// `naked_asm!` needs an `unsafe` block before Rust 1.88.
#[allow(unused_unsafe)]
unsafe extern "C" fn __aeabi_uldivmod() {
    extern "C" {
        fn div64_u64_rem(dividend: u64, divisor: u64, remainder: *mut u64) -> u64;
    }

    // SAFETY:
    // - The assembly follows the calling convention of `__aeabi_uldivmod`:
    //   the arguments are in r0-r3, and the quotient and the remainder are
    //   returned in r0:r1 and r2:r3.
    // - It only clobbers caller-saved registers. It saves and restores r4 and
    //   lr, and keeps sp 8-byte aligned.
    // - `div64_u64_rem()` gets a pointer to a valid stack slot for the
    //   remainder.
    unsafe {
        core::arch::naked_asm!(
            ".fnstart",
            ".save {{r4, lr}}",
            "push {{r4, lr}}",
            ".pad #16",
            // div64_u64_rem() takes the pointer to the remainder as the third
            // argument. r0-r3 hold the two u64 arguments, so it is passed on the
            // stack at [sp]. The remainder is stored at [sp, #8].
            "sub sp, sp, #16",
            "add r4, sp, #8",
            "str r4, [sp]",
            "bl {div64_u64_rem}",
            "ldr r2, [sp, #8]",
            "ldr r3, [sp, #12]",
            "add sp, sp, #16",
            "pop {{r4, pc}}",
            ".fnend",
            div64_u64_rem = sym div64_u64_rem,
        )
    }
}

#[cfg(target_arch = "powerpc")]
define_panicking_intrinsics!("`u64` division/modulo should not be used", {
    __udivdi3,
    __umoddi3,
});

// NOTE: if you are adding a new intrinsic here, you should also add it to
// `redirect-intrinsics` in `rust/Makefile`.
