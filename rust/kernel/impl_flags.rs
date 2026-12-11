// SPDX-License-Identifier: GPL-2.0

//! Bitflag type generator.

use crate::error::{
    code::EINVAL,
    Error, //
};

/// Error returned when an integer has bits set that are not declared flags.
///
/// This is the error type of the [`TryFrom`] implementation that
/// [`impl_flags!`] generates for converting the underlying integer type to the
/// bitmask type.
///
/// It converts to [`EINVAL`], so it can be propagated with the `?` operator in
/// functions that return [`Result`](crate::error::Result).
///
/// [`impl_flags!`]: crate::impl_flags!
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct UnknownFlags;

impl From<UnknownFlags> for Error {
    #[inline]
    fn from(_: UnknownFlags) -> Self {
        EINVAL
    }
}

/// Common helper for declaring bitflag and bitmask types.
///
/// This macro takes as input:
/// - A struct declaration representing a bitmask type
///   (e.g., `pub struct Permissions(u32)`).
/// - An enumeration declaration representing individual bit flags
///   (e.g., `pub enum Permission { ... }`).
///
/// And generates:
/// - The struct and enum types with appropriate `#[repr]` attributes.
/// - Implementations of common bitflag operators
///   ([`::core::ops::BitOr`], [`::core::ops::BitAnd`], etc.).
/// - Conversions between the types and the underlying integer type
///   ([`From`] for the enum, [`TryFrom`] for the struct).
/// - The bitwise OR operators (`|` and `|=`) between the underlying integer
///   type and the enum.
/// - Utility methods such as `.contains()` to check flags.
///
/// # Examples
///
/// ```
/// use kernel::{
///     bits::bit_u32,
///     impl_flags,
///     impl_flags::UnknownFlags, //
/// };
///
/// impl_flags!(
///     /// Represents multiple permissions.
///     #[derive(Debug, Clone, Default, Copy, PartialEq, Eq)]
///     pub struct Permissions(u32);
///
///     /// Represents a single permission.
///     #[derive(Debug, Clone, Copy, PartialEq, Eq)]
///     pub enum Permission {
///         /// Read permission.
///         Read = bit_u32(0),
///
///         /// Write permission.
///         Write = bit_u32(1),
///
///         /// Execute permission.
///         Execute = bit_u32(2),
///     }
/// );
///
/// // Combine multiple permissions using the bitwise OR (`|`) operator.
/// let mut read_write: Permissions = Permission::Read | Permission::Write;
/// assert!(read_write.contains(Permission::Read));
/// assert!(read_write.contains(Permission::Write));
/// assert!(!read_write.contains(Permission::Execute));
/// assert!(read_write.contains_any(Permission::Read | Permission::Execute));
/// assert!(read_write.contains_all(Permission::Read | Permission::Write));
///
/// // Using the bitwise OR assignment (`|=`) operator.
/// read_write |= Permission::Execute;
/// assert!(read_write.contains(Permission::Execute));
///
/// // Masking a permission with the bitwise AND (`&`) operator.
/// let read_only: Permissions = read_write & Permission::Read;
/// assert!(read_only.contains(Permission::Read));
/// assert!(!read_only.contains(Permission::Write));
///
/// // Toggling permissions with the bitwise XOR (`^`) operator.
/// let toggled: Permissions = read_only ^ Permission::Read;
/// assert!(!toggled.contains(Permission::Read));
///
/// // Inverting permissions with the bitwise NOT (`!`) operator.
/// let negated = !read_only;
/// assert!(negated.contains(Permission::Write));
/// assert!(!negated.contains(Permission::Read));
///
/// // Obtain the raw integer representation with `bits()`, which is
/// // useful for passing the value to a C API.
/// let raw: u32 = read_only.bits();
/// assert_eq!(raw, Permission::Read as u32);
///
/// // Convert a single flag value to its underlying integer representation.
/// let raw_read: u32 = Permission::Read.into();
/// assert_eq!(raw_read, Permission::Read as u32);
///
/// // Construct a `Permissions` value from a raw integer. `TryFrom` rejects
/// // integers whose set bits do not all correspond to declared flags.
/// let parsed = Permissions::try_from(raw_read | Permission::Write as u32)?;
/// assert!(parsed.contains(Permission::Read));
/// assert!(parsed.contains(Permission::Write));
/// assert_eq!(Permissions::try_from(1 << 7), Err(UnknownFlags));
///
/// // `UnknownFlags` converts to `EINVAL`, so the `?` operator works in
/// // functions that return `Result`.
/// fn parse(raw: u32) -> Result<Permissions> {
///     Ok(Permissions::try_from(raw)?)
/// }
/// assert_eq!(parse(1 << 7), Err(EINVAL));
///
/// // Combine flag values directly into a raw integer, such as a field of a C
/// // struct, with the bitwise OR (`|` and `|=`) operators.
/// let mut raw_flags: u32 = Permission::Read.into();
/// raw_flags |= Permission::Write;
/// assert_eq!(raw_flags, (Permission::Read | Permission::Write).bits());
/// assert_eq!(raw_flags | Permission::Execute, 0b111);
/// # Ok::<(), Error>(())
/// ```
#[macro_export]
macro_rules! impl_flags {
    (
        $(#[$outer_flags:meta])*
        $vis_flags:vis struct $flags:ident($ty:ty);

        $(#[$outer_flag:meta])*
        $vis_flag:vis enum $flag:ident {
            $(
                $(#[$inner_flag:meta])*
                $name:ident = $value:expr
            ),+ $( , )?
        }
    ) => {
        $(#[$outer_flags])*
        #[repr(transparent)]
        $vis_flags struct $flags($ty);

        $(#[$outer_flag])*
        #[repr($ty)]
        $vis_flag enum $flag {
            $(
                $(#[$inner_flag])*
                $name = $value
            ),+
        }

        impl ::core::convert::From<$flag> for $flags {
            #[inline]
            fn from(value: $flag) -> Self {
                Self(value as $ty)
            }
        }

        impl ::core::convert::From<$flags> for $ty {
            #[inline]
            fn from(value: $flags) -> Self {
                value.0
            }
        }

        impl ::core::convert::From<$flag> for $ty {
            #[inline]
            fn from(value: $flag) -> Self {
                value as Self
            }
        }

        impl ::core::convert::TryFrom<$ty> for $flags {
            type Error = ::kernel::impl_flags::UnknownFlags;

            #[inline]
            fn try_from(value: $ty) -> ::core::result::Result<Self, Self::Error> {
                if value & !Self::all_bits() != 0 {
                    return ::core::result::Result::Err(::kernel::impl_flags::UnknownFlags);
                }

                ::core::result::Result::Ok(Self(value))
            }
        }

        impl ::core::ops::BitOr for $flags {
            type Output = Self;
            #[inline]
            fn bitor(self, rhs: Self) -> Self::Output {
                Self(self.0 | rhs.0)
            }
        }

        impl ::core::ops::BitOrAssign for $flags {
            #[inline]
            fn bitor_assign(&mut self, rhs: Self) {
                *self = *self | rhs;
            }
        }

        impl ::core::ops::BitOr<$flag> for $flags {
            type Output = Self;
            #[inline]
            fn bitor(self, rhs: $flag) -> Self::Output {
                self | Self::from(rhs)
            }
        }

        impl ::core::ops::BitOrAssign<$flag> for $flags {
            #[inline]
            fn bitor_assign(&mut self, rhs: $flag) {
                *self = *self | rhs;
            }
        }

        impl ::core::ops::BitAnd for $flags {
            type Output = Self;
            #[inline]
            fn bitand(self, rhs: Self) -> Self::Output {
                Self(self.0 & rhs.0)
            }
        }

        impl ::core::ops::BitAndAssign for $flags {
            #[inline]
            fn bitand_assign(&mut self, rhs: Self) {
                *self = *self & rhs;
            }
        }

        impl ::core::ops::BitAnd<$flag> for $flags {
            type Output = Self;
            #[inline]
            fn bitand(self, rhs: $flag) -> Self::Output {
                self & Self::from(rhs)
            }
        }

        impl ::core::ops::BitAndAssign<$flag> for $flags {
            #[inline]
            fn bitand_assign(&mut self, rhs: $flag) {
                *self = *self & rhs;
            }
        }

        impl ::core::ops::BitXor for $flags {
            type Output = Self;
            #[inline]
            fn bitxor(self, rhs: Self) -> Self::Output {
                Self((self.0 ^ rhs.0) & Self::all_bits())
            }
        }

        impl ::core::ops::BitXorAssign for $flags {
            #[inline]
            fn bitxor_assign(&mut self, rhs: Self) {
                *self = *self ^ rhs;
            }
        }

        impl ::core::ops::BitXor<$flag> for $flags {
            type Output = Self;
            #[inline]
            fn bitxor(self, rhs: $flag) -> Self::Output {
                self ^ Self::from(rhs)
            }
        }

        impl ::core::ops::BitXorAssign<$flag> for $flags {
            #[inline]
            fn bitxor_assign(&mut self, rhs: $flag) {
                *self = *self ^ rhs;
            }
        }

        impl ::core::ops::Not for $flags {
            type Output = Self;
            #[inline]
            fn not(self) -> Self::Output {
                Self((!self.0) & Self::all_bits())
            }
        }

        impl ::core::ops::BitOr for $flag {
            type Output = $flags;
            #[inline]
            fn bitor(self, rhs: Self) -> Self::Output {
                $flags(self as $ty | rhs as $ty)
            }
        }

        impl ::core::ops::BitAnd for $flag {
            type Output = $flags;
            #[inline]
            fn bitand(self, rhs: Self) -> Self::Output {
                $flags(self as $ty & rhs as $ty)
            }
        }

        impl ::core::ops::BitXor for $flag {
            type Output = $flags;
            #[inline]
            fn bitxor(self, rhs: Self) -> Self::Output {
                $flags((self as $ty ^ rhs as $ty) & $flags::all_bits())
            }
        }

        impl ::core::ops::Not for $flag {
            type Output = $flags;
            #[inline]
            fn not(self) -> Self::Output {
                $flags((!(self as $ty)) & $flags::all_bits())
            }
        }

        impl ::core::ops::BitOr<$flag> for $ty {
            type Output = Self;

            #[inline]
            fn bitor(self, rhs: $flag) -> Self::Output {
                self | <$flag as ::core::convert::Into<Self>>::into(rhs)
            }
        }

        impl ::core::ops::BitOrAssign<$flag> for $ty {
            #[inline]
            fn bitor_assign(&mut self, rhs: $flag) {
                *self = *self | rhs;
            }
        }

        impl $flags {
            /// Returns an empty instance where no flags are set.
            #[inline]
            pub const fn empty() -> Self {
                Self(0)
            }

            /// Returns a mask containing all valid flag bits.
            #[inline]
            pub const fn all_bits() -> $ty {
                0 $( | $value )+
            }

            /// Checks if a specific flag is set.
            #[inline]
            pub fn contains(self, flag: $flag) -> bool {
                (self.0 & flag as $ty) == flag as $ty
            }

            /// Checks if at least one of the provided flags is set.
            #[inline]
            pub fn contains_any(self, flags: $flags) -> bool {
                (self.0 & flags.0) != 0
            }

            /// Checks if all of the provided flags are set.
            #[inline]
            pub fn contains_all(self, flags: $flags) -> bool {
                (self.0 & flags.0) == flags.0
            }

            /// Return a copy of the inner representation of the flags.
            #[inline]
            pub fn bits(self) -> $ty {
                self.0
            }
        }
    };
}
