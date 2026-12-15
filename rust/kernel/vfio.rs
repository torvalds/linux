// SPDX-License-Identifier: GPL-2.0

//! Virtual Function I/O (VFIO) devices and callback data.
//!
//! A [`Device`] wraps a C `struct vfio_device` together with the data its driver's callbacks
//! use. Bus-specific devices, such as
#![cfg_attr(
    CONFIG_RUST_VFIO_PCI_ABSTRACTIONS,
    doc = "[`vfio::pci::Device`](kernel::vfio::pci::Device),"
)]
#![cfg_attr(not(CONFIG_RUST_VFIO_PCI_ABSTRACTIONS), doc = "`vfio::pci::Device`,")]
//! wrap their bus's C device structure in the same way.
//!
//! C header: [`include/linux/vfio.h`](srctree/include/linux/vfio.h)

// The PCI abstraction is currently the only user of these helpers.
#![cfg_attr(not(CONFIG_RUST_VFIO_PCI_ABSTRACTIONS), expect(dead_code))]

use crate::{
    bindings,
    prelude::*,
    sync::aref::AlwaysRefCounted,
    types::{
        ForeignOwnable,
        NotThreadSafe,
        Opaque, //
    }, //
};
use core::{
    cell::UnsafeCell,
    marker::PhantomData,
    ptr::NonNull, //
};

#[cfg(CONFIG_RUST_VFIO_PCI_ABSTRACTIONS)]
pub mod pci;

/// Reset the VFIO device.
pub const DEVICE_RESET: u32 = bindings::VFIO_DEVICE_RESET;

/// The context in which a VFIO device reference is valid.
///
/// Callback views can only be borrowed from the corresponding VFIO trampoline.
/// They cannot be refcounted or shared across threads.
pub trait DeviceContext: private::Sealed {}

/// A callback context in which VFIO keeps the device open.
///
/// Registration data and open data are available throughout such a callback.
pub trait IoContext: DeviceContext {}

/// An ordinary device reference, without callback-specific operations.
pub struct Normal;

/// The device is undergoing its exclusive first-open callback.
pub struct Open;

/// The device is borrowed for a VFIO ioctl callback on the current thread.
pub struct Ioctl;

/// The device is borrowed for a VFIO read callback on the current thread.
pub struct Read;

/// The device is borrowed for a VFIO write callback on the current thread.
pub struct Write;

/// The device is borrowed for a VFIO mmap callback on the current thread.
pub struct Mmap;

/// The device is borrowed for a VFIO region-info callback on the current thread.
pub struct GetRegionInfo;

mod private {
    pub trait Sealed {}

    impl Sealed for super::Normal {}
    impl Sealed for super::Open {}
    impl Sealed for super::Write {}
    impl Sealed for super::Mmap {}
    impl Sealed for super::Ioctl {}
    impl Sealed for super::Read {}
    impl Sealed for super::GetRegionInfo {}
}

impl DeviceContext for Normal {}
impl DeviceContext for Open {}
impl DeviceContext for Write {}
impl DeviceContext for Mmap {}
impl DeviceContext for Ioctl {}
impl DeviceContext for Read {}
impl DeviceContext for GetRegionInfo {}

impl IoContext for Write {}
impl IoContext for Mmap {}
impl IoContext for Ioctl {}
impl IoContext for Read {}
impl IoContext for GetRegionInfo {}

/// The data the driver of a [`Device`] shares with its callbacks.
///
/// Bus-specific operations traits, such as `vfio::pci::Operations`, extend this trait.
pub trait Operations: Sized + Send + Sync + 'static {
    /// Data owned by the registration and passed to VFIO callbacks.
    ///
    /// It can borrow resources of the driver's binding for `'res`. Per-device state lives here.
    type RegistrationData<'res>: Send + Sync + 'res;

    /// Data shared by callbacks from the first successful open until the last close.
    ///
    /// It can borrow the registration data for `'reg`.
    type OpenData<'reg, 'res: 'reg>: Send + Sync + 'reg;
}

/// Callback data stored after the C device structure.
///
/// The registration data and the open data of `T` are both written with the placeholder
/// lifetime `'static`, because the device has no lifetime to name.
///
/// # Invariants
///
/// `reg_data` is `None` until a registration publishes its data, and is not changed again. The
/// data is pinned and remains valid while the device is registered. After unregistration or a
/// failed registration attempt, the pointer may dangle; its pointee must never again be
/// accessed through this device.
/// `open_data` is `None` outside a successful first open, otherwise it owns a pinned allocation
/// until the last close. The bus-specific layer drains callbacks before either is released.
struct CallbackData<T: Operations> {
    reg_data: UnsafeCell<Option<NonNull<T::RegistrationData<'static>>>>,
    open_data: UnsafeCell<Option<NonNull<T::OpenData<'static, 'static>>>>,
}

/// A C VFIO device structure `Raw`, followed by the callback data of the driver `T`.
///
/// `raw` is the first field, so the `vfio_device` at the beginning of `Raw` is also at the
/// beginning of `Self`, as `vfio_alloc_device()` requires.
///
/// Use the aliases [`Device`] and `vfio::pci::Device`.
///
/// # Invariants
///
/// - `Raw` is a C structure that begins with its `struct vfio_device`.
/// - The data stored is only valid as described for `CallbackData`.
/// - `raw` is initialized and remains alive while borrowed. The reference count of its embedded
///   `vfio_device` owns the allocation.
/// - For [`Open`] and [`IoContext`] references, registration data is published and remains
///   valid for the reference's lifetime.
#[doc(hidden)]
#[repr(C)]
pub struct DeviceBase<Raw, T: Operations, Ctx: DeviceContext = Normal> {
    raw: Opaque<Raw>,
    data: CallbackData<T>,
    _context: PhantomData<(T, Ctx, NotThreadSafe)>,
}

/// A VFIO device, wrapping `struct vfio_device`.
pub type Device<T, Ctx = Normal> = DeviceBase<bindings::vfio_device, T, Ctx>;

impl<Raw, T: Operations, Ctx: DeviceContext> DeviceBase<Raw, T, Ctx> {
    /// Initializes the Rust fields of a newly allocated device.
    ///
    /// # Safety
    ///
    /// `this` must point to an allocation with the size and alignment of `Self`, whose `raw`
    /// has been initialized. `Raw` must be a C structure that begins with its
    /// `struct vfio_device`. Nothing else may access the allocation during this call.
    #[inline]
    unsafe fn init(this: *mut Self) {
        // SAFETY: The caller provides exclusive access to a suitable allocation.
        // INVARIANT: No data is published, and no open data exists.
        unsafe {
            (&raw mut (*this).data).write(CallbackData {
                reg_data: UnsafeCell::new(None),
                open_data: UnsafeCell::new(None),
            })
        };
        // SAFETY: By the same reasoning above, `_context` can be written.
        unsafe { (&raw mut (*this)._context).write(PhantomData) };
    }

    /// Recovers `&Self` from the `vfio_device` VFIO passes to a callback.
    ///
    /// # Safety
    ///
    /// `vdev` must point to the `vfio_device` at the beginning of a `Self` that remains alive
    /// for `'a`. The caller must provide the guarantees of `Ctx` throughout the borrow.
    #[inline]
    unsafe fn from_raw_vfio<'a>(vdev: *mut bindings::vfio_device) -> &'a Self {
        // SAFETY: By the type invariants, `Raw` begins with its `vfio_device`, and `raw` is the
        // first field of `Self`. The caller guarantees validity.
        // INVARIANT: The caller provides the guarantees of `Ctx`.
        unsafe { &*vdev.cast() }
    }

    #[inline]
    fn as_raw(&self) -> *mut Raw {
        self.raw.get()
    }

    #[inline]
    fn as_raw_vfio(&self) -> *mut bindings::vfio_device {
        // By the type invariants, `Raw` begins with its `vfio_device`.
        self.as_raw().cast()
    }
}

impl<Raw, T: Operations> DeviceBase<Raw, T> {
    /// Publishes the registration data passed to callbacks.
    ///
    /// # Safety
    ///
    /// The device must not have been registered, and this must be the only call for it.
    /// `data` must point to pinned data that remains valid until the device has been
    /// unregistered or, if registration fails, is not accessed through this device.
    #[inline]
    unsafe fn publish_registration_data<'res>(&self, data: NonNull<T::RegistrationData<'res>>) {
        // SAFETY: The device has not been registered, so no callback can read the slot, and
        // this is the only call that writes it.
        // INVARIANT: The slot is written once; the caller keeps `data` valid.
        unsafe { *self.data.reg_data.get() = Some(data.cast()) };
    }

    /// Destroys the open data.
    ///
    /// # Safety
    ///
    /// Call once after a successful [`DeviceBase::open`], with all I/O callbacks drained and
    /// the next first open excluded. Registration data and the resources the open data borrows
    /// must remain alive.
    unsafe fn close(&self) {
        // SAFETY: The last close exclusively takes the allocation published by `open()`.
        let raw = unsafe { &mut *self.data.open_data.get() }
            .take()
            .expect("VFIO OpenData is expected to be populated.");
        // SAFETY: `raw` came from `into_foreign()` in `open()` and is not used again. The
        // allocation is destroyed without moving it.
        drop(unsafe {
            <Pin<KBox<T::OpenData<'static, 'static>>>>::from_foreign(raw.as_ptr().cast())
        });
    }
}

impl<Raw, T: Operations> DeviceBase<Raw, T, Open> {
    /// Creates the open data from the registration data.
    ///
    /// The [`Open`] context guarantees an exclusive first open of a registered device, whose
    /// registration data remains valid until the last close.
    ///
    /// # Safety
    ///
    /// - No open data may exist.
    /// - The caller chooses `'a` and `'res`; this function cannot tie either to the time the
    ///   data is valid. `init` must therefore use the registration data parametrically, as a
    ///   function generic over its lifetimes does: nothing borrowed from it may escape, other
    ///   than into the returned open data.
    /// - `init` must not capture references that are only valid for the callback and store
    ///   them in the open data, which outlives the callback.
    /// - The open data must be destroyed with [`DeviceBase::close`] at the last close.
    unsafe fn open<'a, 'res: 'a, I>(
        &'a self,
        init: impl FnOnce(&'a T::RegistrationData<'res>) -> I,
    ) -> Result
    where
        I: PinInit<T::OpenData<'a, 'res>, Error>,
    {
        // SAFETY: By the type invariants, an `Open` reference only exists for a registered
        // device, which has published registration data that nothing changes anymore. The
        // data remains valid until the last close.
        let reg_data = unsafe { *self.data.reg_data.get() }
            .expect("VFIO registration data is expected to be published.");
        // SAFETY: By the same reasoning above, the registration data is valid; only its
        // lifetime is named here.
        let reg_data = unsafe { reg_data.cast::<T::RegistrationData<'res>>().as_ref() };

        // Allocate before calling the driver so allocation failure cannot follow open.
        let data = KBox::pin_init(pin_init::pin_init_scope(|| Ok(init(reg_data))), GFP_KERNEL)?;
        // The stored type only differs in lifetimes, which do not affect the layout.
        let raw = data.into_foreign().cast::<T::OpenData<'static, 'static>>();
        // SAFETY: The first open is exclusive, and no I/O callback runs before it returns.
        // INVARIANT: The allocation is pinned and owned by the slot until `close()`.
        unsafe { *self.data.open_data.get() = NonNull::new(raw) };
        Ok(())
    }
}

impl<Raw, T: Operations, Ctx: IoContext> DeviceBase<Raw, T, Ctx> {
    /// Returns the registration data and the open data, for an I/O callback.
    ///
    /// # Safety
    ///
    /// The data is named with the placeholder lifetime `'static`, which is not the time the
    /// data is valid. The caller must use both parametrically, as a function generic over
    /// their lifetimes does: nothing borrowed from them may outlive the callback, and nothing
    /// borrowed for the callback may be stored in them.
    #[inline]
    unsafe fn callback_data(
        &self,
    ) -> (
        &T::RegistrationData<'static>,
        Pin<&T::OpenData<'static, 'static>>,
    ) {
        // SAFETY: By the type invariants, an `IoContext` reference only exists during an I/O
        // callback on an open, registered device. VFIO excludes the last close and
        // unregistration for its duration, so by the type invariants of `CallbackData` both
        // slots hold valid data that nothing changes, and the open data is pinned.
        let reg_data = unsafe { *self.data.reg_data.get() }
            .expect("VFIO registration data is expected to be published.");
        // SAFETY: By the same reasoning above, nothing changes the open data slot.
        let open_data = unsafe { *self.data.open_data.get() }
            .expect("VFIO OpenData is expected to be populated.");
        // SAFETY: By the same reasoning above, the registration data is valid for this callback.
        let reg_data = unsafe { reg_data.as_ref() };
        // SAFETY: `open_data` came from `into_foreign()` in `open()`. By the same reasoning
        // above, `close()` cannot pass it to `from_foreign()` during this callback.
        let open_data = unsafe {
            <Pin<KBox<T::OpenData<'static, 'static>>>>::borrow(open_data.as_ptr().cast())
        };
        (reg_data, open_data)
    }
}

// SAFETY: VFIO uses the embedded class device's refcount to own the full allocation.
unsafe impl<Raw, T: Operations> AlwaysRefCounted for DeviceBase<Raw, T> {
    #[inline]
    fn inc_ref(&self) {
        // SAFETY: A shared reference keeps the initialized VFIO device alive.
        unsafe { bindings::get_device(&raw mut (*self.as_raw_vfio()).device) };
    }

    #[inline]
    unsafe fn dec_ref(obj: NonNull<Self>) {
        // By the type invariants, `Raw` begins with its `vfio_device`, and `raw` is the first
        // field of `Self`.
        let vdev = obj.as_ptr().cast::<bindings::vfio_device>();
        // SAFETY: The caller owns the VFIO reference being released.
        unsafe { bindings::vfio_put_device(vdev) };
    }
}

// SAFETY: VFIO serializes open/close transitions, and callback data is `Send + Sync`.
unsafe impl<Raw, T: Operations> Send for DeviceBase<Raw, T> {}

// SAFETY: Shared access only changes the embedded class device's reference count. I/O callbacks
// share `Sync` data; VFIO excludes them from mutations of `open_data` during first open and
// last close, and registration data follows the registration lifetime. Mutable C state is
// managed by the VFIO core.
unsafe impl<Raw, T: Operations> Sync for DeviceBase<Raw, T> {}

/// Capability buffer supplied by VFIO for a region-info callback.
#[repr(transparent)]
pub struct InfoCap(Opaque<bindings::vfio_info_cap>);

impl InfoCap {
    /// Creates a reference to an [`InfoCap`] from a raw pointer.
    ///
    /// # Safety
    ///
    /// `ptr` must point to a `struct vfio_info_cap` that satisfies the VFIO core's invariants,
    /// remains valid for `'a` and is not accessed in any other way for the duration of `'a`.
    #[inline]
    pub(crate) unsafe fn from_raw<'a>(ptr: *mut bindings::vfio_info_cap) -> &'a mut Self {
        // SAFETY: `Self` is a transparent wrapper around `struct vfio_info_cap`. The caller
        // guarantees that `ptr` is valid and exclusively accessible for `'a`.
        unsafe { &mut *ptr.cast() }
    }

    /// Returns a raw pointer to the `struct vfio_info_cap`.
    #[inline]
    pub(crate) fn as_raw(&self) -> *mut bindings::vfio_info_cap {
        self.0.get()
    }
}
