// SPDX-License-Identifier: GPL-2.0

//! VFIO PCI variant driver abstractions.
//!
//! Provides Rust abstractions for writing VFIO PCI variant drivers (also known
//! as "VFIO PCI core" drivers). A [`Registration`] struct allocates and registers
//! the VFIO device and owns its registration data, tying resource lifetimes to the
//! PCI driver's binding scope.
//!
//! C header: [`include/linux/vfio_pci_core.h`](srctree/include/linux/vfio_pci_core.h)

use super::{
    DeviceBase,
    InfoCap, //
};
pub use super::{
    DeviceContext,
    GetRegionInfo,
    IoContext,
    Ioctl,
    Mmap,
    Normal,
    Open,
    Read,
    Write, //
};

use crate::{
    alloc::allocator::Kmalloc,
    bindings,
    device,
    error::{
        from_err_ptr,
        from_result,
        to_result, //
    },
    mm::virt::VmaNew,
    pci,
    prelude::*,
    sync::aref::ARef,
    types::{
        NotThreadSafe,
        Opaque,
        ScopeGuard, //
    },
    uaccess::{
        UserPtr,
        UserSlice,
        UserSliceReader,
        UserSliceWriter, //
    }, //
};
use core::{
    alloc::Layout,
    marker::PhantomPinned,
    ptr::NonNull, //
};

/// Index of the PCI configuration-space region.
pub const CONFIG_REGION_INDEX: u32 = bindings::VFIO_PCI_CONFIG_REGION_INDEX;

/// Information about a region of a VFIO PCI device, for a region-info callback.
///
/// # Invariants
///
/// The wrapped `struct vfio_region_info` is initialized.
#[repr(transparent)]
pub struct RegionInfo(Opaque<bindings::vfio_region_info>);

impl RegionInfo {
    /// Creates a reference to a [`RegionInfo`] from a raw pointer.
    ///
    /// # Safety
    ///
    /// `ptr` must point to an initialized `struct vfio_region_info` that remains valid for
    /// `'a` and is not accessed in any other way for the duration of `'a`.
    #[inline]
    unsafe fn from_raw<'a>(ptr: *mut bindings::vfio_region_info) -> &'a mut Self {
        // SAFETY: `Self` is a transparent wrapper around `struct vfio_region_info`. The caller
        // guarantees that `ptr` is valid and exclusively accessible for `'a`.
        // INVARIANT: The caller guarantees that the structure is initialized.
        unsafe { &mut *ptr.cast() }
    }

    #[inline]
    fn as_raw(&self) -> *mut bindings::vfio_region_info {
        self.0.get()
    }

    /// Returns the index of the region.
    #[inline]
    pub fn index(&self) -> u32 {
        // SAFETY: By the type invariants, the structure is initialized, and `self` is the only
        // way to access it.
        unsafe { (*self.as_raw()).index }
    }

    /// Returns the size of the region in bytes.
    #[inline]
    pub fn size(&self) -> u64 {
        // SAFETY: By the type invariants, the structure is initialized, and `self` is the only
        // way to access it.
        unsafe { (*self.as_raw()).size }
    }

    /// Sets the size of the region in bytes.
    #[inline]
    pub fn set_size(&mut self, size: u64) {
        // SAFETY: By the type invariants, the structure is initialized, and `self` is the only
        // way to access it.
        unsafe { (*self.as_raw()).size = size };
    }
}

/// The trait for VFIO PCI variant driver implementations.
///
/// Unimplemented I/O callbacks leave their corresponding VFIO hooks unset. To get the
/// behavior of the PCI core, implement the callback and call the corresponding core helper of
/// [`Device`].
///
/// # Lifetime of the callback data
///
/// [`Registration`] owns the [`RegistrationData`](super::Operations::RegistrationData), which
/// borrows from the PCI binding scope, and each callback borrows it. Callbacks are generic over
/// the resource lifetime encoded in the registration data, so they cannot store callback-local
/// references in it.
#[vtable]
pub trait Operations: super::Operations {
    /// The name of the VFIO driver.
    const NAME: &'static CStr;

    /// Called when the first file descriptor is opened for this device.
    ///
    /// `vfio_pci_core_enable()` has already succeeded; if this returns an
    /// error, `vfio_pci_core_disable()` is called automatically. The returned
    /// open data is dropped before PCI core close on the last close.
    ///
    /// The [`Open`] context is valid only during the first-open callback;
    /// the open data must not retain `dev`.
    ///
    /// Exported DMA buffers do not keep the open data alive; PCI core close
    /// revokes them after the open data is dropped.
    fn open_device<'a, 'res: 'a>(
        dev: &Device<Self, Open>,
        reg_data: &'a Self::RegistrationData<'res>,
    ) -> impl PinInit<Self::OpenData<'a, 'res>, Error> + 'a;

    /// Handle a VFIO ioctl.
    ///
    /// The default `vfio_pci_core_ioctl()` is available via
    /// [`Device::core_ioctl()`] for delegation.
    ///
    /// [`Device::core_ioctl()`]: Device#method.core_ioctl
    #[optional]
    fn ioctl<'res>(
        _dev: &Device<Self, Ioctl>,
        _reg_data: &Self::RegistrationData<'res>,
        _open_data: Pin<&Self::OpenData<'_, 'res>>,
        _cmd: u32,
        _arg: usize,
    ) -> Result<isize>;

    /// Read from the device.
    ///
    /// `buf` is the user-space buffer of the read. Use [`Device::core_read()`] to
    /// delegate the default read; the bytes it has read can be overridden afterwards
    /// through the same [`UserSliceWriter`].
    ///
    /// [`Device::core_read()`]: Device#method.core_read
    #[optional]
    fn read<'res>(
        _dev: &Device<Self, Read>,
        _reg_data: &Self::RegistrationData<'res>,
        _open_data: Pin<&Self::OpenData<'_, 'res>>,
        _buf: UserSlice,
        _ppos: &mut Position<'_>,
    ) -> Result<isize>;

    /// Write to the device, delegating to [`Device::core_write()`] if appropriate.
    ///
    /// `buf` is the user-space buffer of the write.
    ///
    /// [`Device::core_write()`]: Device#method.core_write
    #[optional]
    fn write<'res>(
        _dev: &Device<Self, Write>,
        _reg_data: &Self::RegistrationData<'res>,
        _open_data: Pin<&Self::OpenData<'_, 'res>>,
        _buf: UserSlice,
        _ppos: &mut Position<'_>,
    ) -> Result<isize>;

    /// Map a device region, delegating to [`Device::core_mmap()`] if appropriate.
    ///
    /// [`Device::core_mmap()`]: Device#method.core_mmap
    #[optional]
    fn mmap<'res>(
        _dev: &Device<Self, Mmap>,
        _reg_data: &Self::RegistrationData<'res>,
        _open_data: Pin<&Self::OpenData<'_, 'res>>,
        _mapping: &mut Mapping<'_>,
    ) -> Result;

    /// Prepare for PCI reset, including resets initiated during enable or close.
    fn reset_prepare(_reg_data: &Self::RegistrationData<'_>) {}

    /// Finish PCI reset.
    fn reset_done(_reg_data: &Self::RegistrationData<'_>) -> Result {
        Ok(())
    }

    /// Fill in region info capabilities.
    ///
    /// The default `vfio_pci_ioctl_get_region_info()` is available via
    /// [`Device::core_get_region_info()`] for delegation.
    ///
    /// [`Device::core_get_region_info()`]: Device#method.core_get_region_info
    #[optional]
    fn get_region_info<'res>(
        _dev: &Device<Self, GetRegionInfo>,
        _reg_data: &Self::RegistrationData<'res>,
        _open_data: Pin<&Self::OpenData<'_, 'res>>,
        _info: &mut RegionInfo,
        _caps: &mut InfoCap,
    ) -> Result;

    /// Returns a limit on the length of a region that may be exported as a DMA buffer.
    ///
    /// `None` selects the length of the PCI resource, which also caps a returned limit. A
    /// device without this callback does not support DMA buffer export.
    #[optional]
    fn dmabuf_len<'res>(
        _reg_data: &Self::RegistrationData<'res>,
        _open_data: Pin<&Self::OpenData<'_, 'res>>,
        _region_index: u32,
    ) -> Result<Option<u64>>;
}

/// A VFIO PCI file position, encoding a region index and an offset within that region.
pub struct Position<'a> {
    raw: &'a mut i64,
}

impl Position<'_> {
    /// Commit a temporary position only after the operation succeeds.
    ///
    /// This preserves the original position if a read succeeds but a subsequent
    /// user copy fails.
    #[inline]
    pub fn with_temporary<R>(
        &mut self,
        operation: impl FnOnce(&mut Position<'_>) -> Result<R>,
    ) -> Result<R> {
        let mut next = *self.raw;
        let result = operation(&mut Position { raw: &mut next })?;
        *self.raw = next;
        Ok(result)
    }

    /// Returns the PCI region index.
    #[inline]
    pub fn region_index(&self) -> u32 {
        ((*self.raw as u64) >> bindings::VFIO_PCI_OFFSET_SHIFT) as u32
    }

    /// Returns the byte offset within the current region.
    #[inline]
    pub fn region_offset(&self) -> u64 {
        (*self.raw as u64) & ((1u64 << bindings::VFIO_PCI_OFFSET_SHIFT) - 1)
    }
}

/// Mapping metadata supplied by VFIO while the current thread holds the mmap lock.
///
/// The underlying VMA can only be passed back to the core mmap operation.
pub struct Mapping<'a> {
    vma: &'a VmaNew,
    _not_thread_safe: NotThreadSafe,
}

impl Mapping<'_> {
    #[inline]
    fn page_offset(&self) -> u64 {
        self.vma.pgoff() as u64
    }

    /// Returns the PCI region index encoded in the mapping offset.
    #[inline]
    pub fn region_index(&self) -> u32 {
        (self.page_offset() >> (bindings::VFIO_PCI_OFFSET_SHIFT as usize - crate::page::PAGE_SHIFT))
            as u32
    }

    /// Returns the byte offset within the PCI region.
    #[inline]
    fn region_offset(&self) -> u64 {
        let mask = ((1u64 << bindings::VFIO_PCI_OFFSET_SHIFT) - 1) >> crate::page::PAGE_SHIFT;
        (self.page_offset() & mask) << crate::page::PAGE_SHIFT
    }

    /// Returns the exclusive end of the requested mapping within the PCI region.
    #[inline]
    pub fn region_end(&self) -> Result<u64> {
        self.region_offset()
            .checked_add(self.vma.size() as u64)
            .ok_or(EOVERFLOW)
    }
}

/// A VFIO PCI variant device, wrapping `struct vfio_pci_core_device`.
///
/// Callback contexts expose only their matching core helper and cannot be
/// refcounted or shared across threads.
///
/// # Invariants
///
/// In addition to the invariants common to all VFIO devices:
///
/// - The wrapped `vfio_pci_core_device` was initialized by `vfio_pci_core_init_dev()`.
/// - The callback data follows the VFIO registration and first-open/last-close lifetimes.
///   Open data is destroyed before PCI core close, and registration data is
///   released after PCI core unregistration has drained callbacks.
pub type Device<T, Ctx = Normal> = DeviceBase<bindings::vfio_pci_core_device, T, Ctx>;

static_assert!(core::mem::offset_of!(bindings::vfio_pci_core_device, vdev) == 0);

impl<T: Operations> Device<T> {
    /// Allocate a VFIO PCI device for [`Registration::new()`] to register.
    fn new(pdev: &pci::Device<device::Bound>) -> Result<ARef<Self>> {
        // `_vfio_alloc_device()` allocates with `kvzalloc()`, which may fall back to vmalloc
        // memory, and that is only guaranteed to be page aligned.
        const { assert!(core::mem::align_of::<Self>() <= crate::page::PAGE_SIZE) };
        let size = Kmalloc::aligned_layout(Layout::new::<Self>()).size();

        // SAFETY: The bound PCI device and static ops are valid. `size` covers the full Rust
        // wrapper and is a multiple of its alignment, so kmalloc memory of that size is
        // suitably aligned; vmalloc memory is page aligned, which suffices as asserted above.
        let raw = from_err_ptr(unsafe {
            bindings::_vfio_alloc_device(size, pdev.as_ref().as_raw(), &Self::OPS)
        })?;
        let this = NonNull::new(raw.cast::<Self>()).ok_or(ENOMEM)?;

        // SAFETY: `vfio_pci_core_init_dev()` initialized the C device in this new allocation,
        // which nothing else can access yet. `vfio_pci_core_device` begins with its
        // `vfio_device`, as asserted above.
        // INVARIANT: The layout and the initialized `raw` are as just described.
        unsafe { Self::init(this.as_ptr()) };

        // SAFETY: No registration or callbacks can observe this allocation yet.
        unsafe { (*this.as_ref().as_raw()).pci_ops = &Self::PCI_OPS };

        // SAFETY: `this` owns the initial VFIO device reference.
        Ok(unsafe { ARef::from_raw(this) })
    }
}

impl<T: Operations, Ctx: IoContext> Device<T, Ctx> {
    /// Accesses the registration data and the open data from an I/O callback.
    ///
    /// The data lifetimes stay independent of the callback borrow, so that borrowed data
    /// cannot be stored back into the registration data or the open data.
    #[inline]
    fn callback_data_with<V, F>(&self, f: F) -> V
    where
        F: for<'a, 'res> FnOnce(&T::RegistrationData<'res>, Pin<&T::OpenData<'a, 'res>>) -> V,
    {
        // SAFETY: `f` is generic over the lifetimes of the data, so it uses the data
        // parametrically.
        let (reg_data, open_data) = unsafe { self.callback_data() };
        f(reg_data, open_data)
    }
}

impl<T: Operations> Device<T, Open> {
    /// Set the device ID exposed through VFIO's virtual PCI configuration space.
    #[inline]
    pub fn set_device_id(&self, device_id: u16) {
        // SAFETY: core_enable allocated vconfig; the exclusive first-open callback
        // runs before finish_enable publishes the configuration to userspace.
        unsafe {
            (*self.as_raw())
                .vconfig
                .add(bindings::PCI_DEVICE_ID as usize)
                .cast::<u16>()
                .write_unaligned(device_id.to_le());
        }
    }
}

impl<T: Operations> Device<T, Ioctl> {
    /// Delegate to `vfio_pci_core_ioctl()`.
    #[inline]
    pub fn core_ioctl(&self, cmd: u32, arg: usize) -> Result<isize> {
        // SAFETY: The Ioctl context keeps this device open on the callback thread.
        let ret = unsafe { bindings::vfio_pci_core_ioctl(self.as_raw_vfio(), cmd, arg) };
        if ret < 0 {
            Err(Error::from_errno(ret as i32))
        } else {
            Ok(ret)
        }
    }
}

impl<T: Operations> Device<T, Read> {
    /// Delegate to `vfio_pci_core_read()`.
    ///
    /// The VFIO core fills the remaining space of `buf` with the default PCI data
    /// for the region identified by `ppos` and advances the position by the bytes read.
    ///
    /// `buf` itself is not advanced: it still starts at the first byte that was read, so
    /// that the caller can override bytes of the result.
    #[inline]
    pub fn core_read(&self, buf: &UserSliceWriter, ppos: &mut Position<'_>) -> Result<isize> {
        // SAFETY: The Read context keeps this device open on the callback thread;
        // `buf` describes user-space memory, which the VFIO core accesses as such.
        let ret = unsafe {
            bindings::vfio_pci_core_read(
                self.as_raw_vfio(),
                buf.as_ptr().as_mut_ptr().cast(),
                buf.len(),
                ppos.raw,
            )
        };
        if ret < 0 {
            Err(Error::from_errno(ret as i32))
        } else {
            Ok(ret)
        }
    }
}

impl<T: Operations> Device<T, Write> {
    /// Delegate to `vfio_pci_core_write()`.
    ///
    /// The VFIO core consumes the remaining data of `buf` for the region identified by
    /// `ppos` and advances the position by the bytes written. `buf` itself is not advanced.
    ///
    /// The VFIO core fetches the data from user space itself. Data that the caller has read
    /// through a clone of `buf` beforehand is fetched again and may have changed.
    #[inline]
    pub fn core_write(&self, buf: &UserSliceReader, ppos: &mut Position<'_>) -> Result<isize> {
        // SAFETY: The Write context keeps the device open on the callback thread;
        // `buf` describes user-space memory, which the VFIO core accesses as such.
        let ret = unsafe {
            bindings::vfio_pci_core_write(
                self.as_raw_vfio(),
                buf.as_ptr().as_const_ptr().cast(),
                buf.len(),
                ppos.raw,
            )
        };
        if ret < 0 {
            Err(Error::from_errno(ret as i32))
        } else {
            Ok(ret)
        }
    }
}

impl<T: Operations> Device<T, Mmap> {
    /// Delegate to `vfio_pci_core_mmap()` for the current callback's VMA.
    #[inline]
    pub fn core_mmap(&self, mapping: &mut Mapping<'_>) -> Result {
        // SAFETY: The Mmap context and Mapping keep the open device and locked VMA
        // on the callback thread. The VMA cannot be replaced by driver code.
        to_result(unsafe { bindings::vfio_pci_core_mmap(self.as_raw_vfio(), mapping.vma.as_ptr()) })
    }
}

impl<T: Operations> Device<T, GetRegionInfo> {
    /// Delegate to `vfio_pci_ioctl_get_region_info()`.
    #[inline]
    pub fn core_get_region_info(&self, info: &mut RegionInfo, caps: &mut InfoCap) -> Result {
        // SAFETY: GetRegionInfo keeps the device open on the callback thread;
        // `RegionInfo` and `InfoCap` preserve the validity of VFIO's region information and
        // capability buffer.
        to_result(unsafe {
            bindings::vfio_pci_ioctl_get_region_info(
                self.as_raw_vfio(),
                info.as_raw(),
                caps.as_raw(),
            )
        })
    }
}

/// # Safety
///
/// `vdev` must belong to a registered `Device<T>` in VFIO's first-open context.
/// VFIO must exclude other opens, closes and I/O callbacks for this call.
unsafe extern "C" fn open_device_cb<T: Operations>(vdev: *mut bindings::vfio_device) -> c_int {
    from_result(|| {
        // SAFETY: `vdev` belongs to a live `Device<T>`; VFIO provides the first-open context.
        let dev = unsafe { Device::<T, Open>::from_raw_vfio(vdev) };

        // SAFETY: Enable the PCI-core side first.
        to_result(unsafe { bindings::vfio_pci_core_enable(dev.as_raw()) })?;

        // SAFETY: The previous last close destroyed any earlier open data. `T::open_device()`
        // is generic over the data lifetimes and takes an independent `dev` borrow, so it
        // cannot store that borrow in the open data. `close_device_cb()` destroys the open
        // data at the last close.
        unsafe { dev.open(|reg_data| T::open_device(dev, reg_data)) }.inspect_err(|_| {
            // SAFETY: Undo the enable on failure.
            unsafe { bindings::vfio_pci_core_disable(dev.as_raw()) };
        })?;

        // SAFETY: open succeeded.
        unsafe { bindings::vfio_pci_core_finish_enable(dev.as_raw()) };
        Ok(0)
    })
}

/// # Safety
///
/// `vdev` must belong to a registered `Device<T>` whose first open succeeded.
/// Call exactly once for the last close, after draining I/O callbacks and while
/// excluding the next first open.
unsafe extern "C" fn close_device_cb<T: Operations>(vdev: *mut bindings::vfio_device) {
    // SAFETY: `vdev` belongs to a live `Device<T>`.
    let dev = unsafe { Device::<T>::from_raw_vfio(vdev) };
    // SAFETY: Last close drains I/O callbacks and excludes the next first open.
    // Registration data and PCI resources remain valid while open data is destroyed.
    unsafe { dev.close() };
    // SAFETY: Matches the enable in open_device_cb.
    unsafe { bindings::vfio_pci_core_close_device(vdev) };
}

/// # Safety
///
/// `vdev` must belong to a registered, open `Device<T>` in VFIO's ioctl callback
/// context. Registration and open data must remain alive until the call returns.
unsafe extern "C" fn ioctl_cb<T: Operations>(
    vdev: *mut bindings::vfio_device,
    cmd: c_uint,
    arg: usize,
) -> isize {
    // SAFETY: `vdev` belongs to a live `Device<T>`; VFIO provides the ioctl context.
    let dev = unsafe { Device::<T, Ioctl>::from_raw_vfio(vdev) };
    from_result(|| dev.callback_data_with(|rd, od| T::ioctl(dev, rd, od, cmd, arg)))
}

/// # Safety
///
/// `vdev` must belong to a registered, open `Device<T>` in VFIO's read context.
/// `buf` must be a userspace address and `ppos` must be exclusively accessible
/// for this call. Registration and open data must remain alive until it returns.
unsafe extern "C" fn read_cb<T: Operations>(
    vdev: *mut bindings::vfio_device,
    buf: *mut u8,
    count: usize,
    ppos: *mut i64,
) -> isize {
    // SAFETY: `vdev` belongs to a live `Device<T>`; VFIO provides the read context.
    let dev = unsafe { Device::<T, Read>::from_raw_vfio(vdev) };
    let ubuf = UserSlice::new(UserPtr::from_ptr(buf.cast()), count);
    let mut pos = Position {
        // SAFETY: `ppos` is a valid kernel pointer provided by the VFIO core.
        raw: unsafe { &mut *ppos },
    };
    from_result(|| dev.callback_data_with(|rd, od| T::read(dev, rd, od, ubuf, &mut pos)))
}

/// # Safety
///
/// `vdev` must belong to a registered, open `Device<T>` in VFIO's region-info
/// context. `info` and `caps` must be valid, disjoint, exclusively accessible
/// objects; the capability buffer must satisfy the VFIO core's invariants.
/// Registration and open data must remain alive until the call returns.
unsafe extern "C" fn get_region_info_cb<T: Operations>(
    vdev: *mut bindings::vfio_device,
    info: *mut bindings::vfio_region_info,
    caps: *mut bindings::vfio_info_cap,
) -> c_int {
    // SAFETY: `vdev` belongs to a live `Device<T>`; VFIO provides the region-info context.
    let dev = unsafe { Device::<T, GetRegionInfo>::from_raw_vfio(vdev) };
    // SAFETY: The VFIO caller lends its initialized `info` exclusively to this callback. All
    // access until it returns goes through this borrowed view.
    let info = unsafe { RegionInfo::from_raw(info) };
    // SAFETY: The VFIO caller lends `caps` exclusively to this callback. All access until it
    // returns goes through this borrowed view.
    let caps = unsafe { InfoCap::from_raw(caps) };
    from_result(|| {
        dev.callback_data_with(|rd, od| T::get_region_info(dev, rd, od, info, caps))
            .map(|()| 0)
    })
}

/// # Safety
///
/// `vdev` must belong to a registered, open `Device<T>` in VFIO's write context.
/// `buf` must be a userspace address and `ppos` must be exclusively accessible
/// for this call. Registration and open data must remain alive until it returns.
unsafe extern "C" fn write_cb<T: Operations>(
    vdev: *mut bindings::vfio_device,
    buf: *const u8,
    count: usize,
    ppos: *mut i64,
) -> isize {
    // SAFETY: `vdev` belongs to a live `Device<T>`; VFIO provides the write context.
    let dev = unsafe { Device::<T, Write>::from_raw_vfio(vdev) };
    let ubuf = UserSlice::new(UserPtr::from_ptr(buf.cast_mut().cast()), count);
    let mut pos = Position {
        // SAFETY: VFIO holds the file-position lock when required.
        raw: unsafe { &mut *ppos },
    };
    from_result(|| dev.callback_data_with(|rd, od| T::write(dev, rd, od, ubuf, &mut pos)))
}

/// # Safety
///
/// `vdev` must belong to a registered, open `Device<T>` in VFIO's mmap context.
/// `vma` must be the valid VMA being mapped, with the mmap write lock held on
/// this thread. Registration and open data must remain alive until return.
unsafe extern "C" fn mmap_cb<T: Operations>(
    vdev: *mut bindings::vfio_device,
    vma: *mut bindings::vm_area_struct,
) -> c_int {
    // SAFETY: `vdev` belongs to a live `Device<T>`; VFIO provides the mmap context.
    let dev = unsafe { Device::<T, Mmap>::from_raw_vfio(vdev) };
    let mut mapping = Mapping {
        // SAFETY: VFIO calls this from its `f_ops->mmap()` hook, where the VMA is being set up.
        vma: unsafe { VmaNew::from_raw(vma) },
        _not_thread_safe: NotThreadSafe,
    };
    from_result(|| {
        dev.callback_data_with(|rd, od| T::mmap(dev, rd, od, &mut mapping))
            .map(|()| 0)
    })
}

/// # Safety
///
/// `vdev` must belong to a registered, open `Device<T>` in VFIO's ioctl context, and the other
/// pointers must be those `vfio_pci_core_feature_dma_buf()` passes to this callback.
/// Registration and open data must remain alive until return.
#[cfg(CONFIG_VFIO_PCI_DMABUF)]
unsafe extern "C" fn get_dmabuf_phys_cb<T: Operations>(
    vdev: *mut bindings::vfio_pci_core_device,
    provider: *mut *mut bindings::p2pdma_provider,
    region_index: c_uint,
    phys_vec: *mut bindings::phys_vec,
    dma_ranges: *mut bindings::vfio_region_dma_range,
    nr_ranges: usize,
) -> c_int {
    // SAFETY: `vdev` begins with the `vfio_device` of a live `Device<T>`; the device feature
    // ioctl provides the ioctl context.
    let dev = unsafe { Device::<T, Ioctl>::from_raw_vfio(vdev.cast()) };
    from_result(|| {
        let len = dev.callback_data_with(|rd, od| T::dmabuf_len(rd, od, region_index))?;
        let Some(len) = len else {
            // SAFETY: The arguments are passed on unchanged from the PCI core.
            let ret = unsafe {
                bindings::vfio_pci_core_get_dmabuf_phys(
                    vdev,
                    provider,
                    region_index,
                    phys_vec,
                    dma_ranges,
                    nr_ranges,
                )
            };
            return to_result(ret).map(|()| 0);
        };
        // SAFETY: `vdev` is a live `vfio_pci_core_device`.
        let pdev = unsafe { (*vdev).pdev };
        // SAFETY: `pdev` is the device bound to this driver, and the PCI core validated
        // `region_index` as one of its BARs.
        let p2pdma = unsafe { bindings::pcim_p2pdma_provider(pdev, region_index as c_int) };
        if p2pdma.is_null() {
            return Err(EINVAL);
        }
        // SAFETY: `provider` is the valid output pointer of the PCI core.
        unsafe { provider.write(p2pdma) };
        // SAFETY: By the same reasoning above, `pdev` and its BAR `region_index` are valid.
        let start = unsafe { bindings::pci_resource_start(pdev, region_index as c_int) };
        // SAFETY: By the same reasoning above, `pdev` and its BAR `region_index` are valid.
        let bar_len = unsafe { bindings::pci_resource_len(pdev, region_index as c_int) };
        let len = len.min(bar_len);
        // SAFETY: `phys_vec` and `dma_ranges` hold `nr_ranges` entries, as passed by the PCI
        // core, and `len` is within the BAR.
        let ret = unsafe {
            bindings::vfio_pci_core_fill_phys_vec(phys_vec, dma_ranges, nr_ranges, start, len)
        };
        to_result(ret).map(|()| 0)
    })
}

/// Build the `vfio_device_ops` vtable for a variant driver `T`.
///
/// The open callback and the implemented I/O callbacks dispatch to `T`; unimplemented I/O
/// callbacks are not installed. Other installed callbacks use VFIO core functions or wrappers.
macro_rules! build_ops {
    ($T:ty) => {
        bindings::vfio_device_ops {
            name: crate::str::as_char_ptr_in_const_context(<$T>::NAME).cast_mut(),
            init: Some(bindings::vfio_pci_core_init_dev),
            release: Some(bindings::vfio_pci_core_release_dev),
            open_device: Some(open_device_cb::<$T>),
            close_device: Some(close_device_cb::<$T>),
            ioctl: if <$T>::HAS_IOCTL {
                Some(ioctl_cb::<$T>)
            } else {
                None
            },
            read: if <$T>::HAS_READ {
                Some(read_cb::<$T>)
            } else {
                None
            },
            write: if <$T>::HAS_WRITE {
                Some(write_cb::<$T>)
            } else {
                None
            },
            mmap: if <$T>::HAS_MMAP {
                Some(mmap_cb::<$T>)
            } else {
                None
            },
            request: Some(bindings::vfio_pci_core_request),
            get_region_info_caps: if <$T>::HAS_GET_REGION_INFO {
                Some(get_region_info_cb::<$T>)
            } else {
                None
            },
            match_: Some(bindings::vfio_pci_core_match),
            match_token_uuid: Some(bindings::vfio_pci_core_match_token_uuid),
            device_feature: Some(bindings::vfio_pci_core_ioctl_feature),
            bind_iommufd: bindings::vfio_iommufd_physical_bind,
            unbind_iommufd: bindings::vfio_iommufd_physical_unbind,
            attach_ioas: bindings::vfio_iommufd_physical_attach_ioas,
            detach_ioas: bindings::vfio_iommufd_physical_detach_ioas,
            pasid_attach_ioas: bindings::vfio_iommufd_physical_pasid_attach_ioas,
            pasid_detach_ioas: bindings::vfio_iommufd_physical_pasid_detach_ioas,
            dma_unmap: None,
        }
    };
}

/// The registration of a VFIO PCI variant device.
///
/// Owns both the VFIO device reference and the registration data, tying
/// resource lifetimes to the PCI binding scope `'a`. The device is registered
/// on construction and unregistered when the `Registration` is dropped.
#[pin_data(PinnedDrop)]
pub struct Registration<'a, T: Operations> {
    dev: ARef<Device<T>>,
    #[pin]
    reg_data: T::RegistrationData<'a>,
    /// Even if `T::RegistrationData` is `Unpin`, the registration must not be moved because a
    /// pointer to `reg_data` is stored in the VFIO device.
    #[pin]
    _pin: PhantomPinned,
}

impl<T: Operations> Device<T> {
    const OPS: bindings::vfio_device_ops = build_ops!(T);

    // The callbacks that are not set here stay unset, also those that C adds later.
    #[allow(clippy::needless_update)]
    const PCI_OPS: bindings::vfio_pci_device_ops = bindings::vfio_pci_device_ops {
        #[cfg(CONFIG_VFIO_PCI_DMABUF)]
        get_dmabuf_phys: if T::HAS_DMABUF_LEN {
            Some(get_dmabuf_phys_cb::<T>)
        } else {
            None
        },
        ..pin_init::zeroed()
    };
}

impl<'a, T: Operations> Registration<'a, T> {
    /// Allocate a VFIO PCI device for `pdev` and register it with its callback data.
    ///
    /// Initialization fails with [`EINVAL`] if the PCI driver bound to `pdev` does not manage
    /// DMA ownership, or if it provides an SR-IOV configuration callback, which this abstraction
    /// does not support.
    ///
    /// # Safety
    ///
    /// If initialization succeeds, the `Registration` must remain in the bus device private data of
    /// the driver bound to `pdev` and be dropped with that lock held, during unbind or probe
    /// failure. It must not be leaked.
    pub unsafe fn new<'core, E, I>(
        pdev: &'a pci::Device<device::Core<'core>>,
        reg_data: I,
    ) -> impl PinInit<Self, Error> + use<'a, 'core, E, I, T>
    where
        I: PinInit<T::RegistrationData<'a>, E>,
        Error: From<E>,
    {
        try_pin_init!(Self {
            dev: {
                if !pdev.driver_has_managed_dma() || pdev.driver_has_sriov_configure() {
                    return Err(EINVAL);
                }

                Device::<T>::new(pdev)?
            },
            reg_data <- reg_data,
            _pin: PhantomPinned,
            _: {
                let ptr = NonNull::from(reg_data.as_ref().get_ref());

                // SAFETY: `dev` was allocated above and has not been registered, so nothing else
                // can access it and no data has been published for it. `reg_data` is pinned in
                // this `Registration`, which keeps it alive until it has unregistered `dev`; if
                // registration fails below, `dev` is released unregistered and never accesses
                // the data.
                unsafe { dev.publish_registration_data(ptr) };

                // Registering `dev` allows runtime suspend of `pdev`. The VFIO PCI core expects
                // the PCI driver's runtime PM callbacks to call into it, which these
                // abstractions do not provide yet, so keep `pdev` runtime active while `dev` is
                // registered.
                // TODO: Replace this with the runtime PM handling of the PCI bus once it is
                // available.
                //
                // SAFETY: `pdev` is a valid device. This is `pm_runtime_get_sync()`, which takes
                // a usage reference even if it fails.
                let ret = unsafe {
                    bindings::__pm_runtime_resume(
                        pdev.as_ref().as_raw(),
                        bindings::RPM_GET_PUT as c_int,
                    )
                };
                let pm_guard = ScopeGuard::new(|| {
                    // SAFETY: `pdev` is a valid device, and the usage reference taken above is
                    // dropped here. This is `pm_runtime_put()`.
                    unsafe {
                        bindings::__pm_runtime_idle(
                            pdev.as_ref().as_raw(),
                            (bindings::RPM_GET_PUT | bindings::RPM_ASYNC) as c_int,
                        )
                    };
                });
                to_result(ret)?;

                // SAFETY: `dev` is initialized, has published its registration data and has not
                // been registered before. The caller holds the PCI device lock of its parent.
                to_result(unsafe { bindings::vfio_pci_core_register_device(dev.as_raw()) })?;

                pm_guard.dismiss();
            },
        })
    }

    /// Prepare the variant driver's state for a PCI reset.
    #[inline]
    pub fn reset_prepare(&self) {
        T::reset_prepare(&self.reg_data);
    }

    /// Complete the variant driver's state update after a PCI reset.
    #[inline]
    pub fn reset_done(&self) -> Result {
        T::reset_done(&self.reg_data)
    }

    /// Signal the VFIO error interrupt and return the PCI recovery result.
    #[inline]
    pub fn error_detected(&self) -> pci::ErsResult {
        // SAFETY: This owner keeps the initialized VFIO core device alive.
        let result = unsafe { bindings::vfio_pci_core_aer_err_detected(self.dev.as_raw()) };
        // The VFIO PCI core only returns results `pci::ErsResult` represents.
        pci::ErsResult::from_raw(result).unwrap_or(pci::ErsResult::None)
    }
}

#[pinned_drop]
impl<T: Operations> PinnedDrop for Registration<'_, T> {
    fn drop(self: Pin<&mut Self>) {
        // SAFETY: `new()` registered the device. By its safety requirements, this runs with the
        // PCI device lock held, either from the PCI remove callback or while probe fails.
        // Unregistration drains the VFIO callbacks, the only users of the registration data
        // besides this owner, before the data is released.
        unsafe { bindings::vfio_pci_core_unregister_device(self.dev.as_raw()) };

        // SAFETY: `new()` took the usage reference dropped here on the parent device of `dev`.
        // By the safety requirements of `new()`, that device is still bound, so the pointer is
        // valid. This is `pm_runtime_put()`.
        unsafe {
            bindings::__pm_runtime_idle(
                (*self.dev.as_raw_vfio()).dev,
                (bindings::RPM_GET_PUT | bindings::RPM_ASYNC) as c_int,
            )
        };
    }
}
