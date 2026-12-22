// SPDX-License-Identifier: GPL-2.0

mod boot;
mod hal;

use kernel::{
    debugfs,
    device,
    dma::{
        Coherent,
        CoherentBox,
        CoherentView,
        DmaAddress, //
    },
    io::io_write,
    num::casts::FromSafeCast,
    pci,
    prelude::*, //
};

pub(crate) mod cmdq;
pub(crate) mod commands;
mod fw;
mod load_exec;
mod logbuffer;
mod nvkv;
mod regs;
mod sequencer;

use logbuffer::LogBuffers;
pub(crate) use logbuffer::RetainedLogs;

pub(crate) use fw::{
    GspFmcBootParams,
    GspFwWprMeta,
    LibosMemoryRegionInitArgument,
    LibosParams, //
};
pub(crate) use hal::boot_firmware_files;

use crate::{
    driver::Bar0,
    falcon::{
        gsp::Gsp as GspFalcon,
        sec2::Sec2 as Sec2Falcon,
        Falcon, //
    },
    fsp::Fsp,
    gpu::Chipset,
    gsp::{
        cmdq::Cmdq,
        fw::GspArgumentsPadded, //
    },
    vgpu::VgpuManager, //
};

pub(crate) const GSP_PAGE_SHIFT: usize = 12;
pub(crate) const GSP_PAGE_SIZE: usize = 1 << GSP_PAGE_SHIFT;

/// Common context for the GSP boot process.
///
/// It carries two distinct lifetimes:
///
/// - `'gpu` is the lifetime of the bound GPU device, as captured by the GPU subdevices.
/// - `'ctx` is a shorter lifetime during which this context borrows those subdevices.
pub(crate) struct GspBootContext<'ctx, 'gpu> {
    pub(crate) pdev: &'gpu pci::Device<device::Bound>,
    pub(crate) bar: Bar0<'gpu>,
    pub(crate) chipset: Chipset,
    pub(crate) gsp_falcon: &'ctx Falcon<'gpu, GspFalcon>,
    pub(crate) sec2_falcon: &'ctx Falcon<'gpu, Sec2Falcon>,
    pub(crate) fsp: Option<&'ctx mut Fsp<'gpu>>,
    pub(crate) vgpu: &'ctx VgpuManager,
}

impl<'ctx, 'gpu> GspBootContext<'ctx, 'gpu> {
    pub(crate) fn dev(&self) -> &'gpu device::Device<device::Bound> {
        self.pdev.as_ref()
    }
}

/// Array of page table entries, as understood by the GSP bootloader.
#[repr(C)]
#[derive(FromBytes, IntoBytes)]
struct PteArray<const NUM_ENTRIES: usize>([u64; NUM_ENTRIES]);

impl<const NUM_PAGES: usize> PteArray<NUM_PAGES> {
    /// Initialize a new page table array mapping `NUM_PAGES` GSP pages starting at address `start`.
    fn init(view: CoherentView<'_, Self>, start: DmaAddress) -> Result<()> {
        for i in 0..NUM_PAGES {
            io_write!(view, .0[build: i],
                start
                    .checked_add(u64::from_safe_cast(i) << GSP_PAGE_SHIFT)
                    .ok_or(EOVERFLOW)?
            );
        }

        Ok(())
    }
}

/// Writer for the `LibosMemoryRegionInitArgument` array passed to the GSP bootloader.
struct LibosWriter<'a> {
    buf: CoherentBox<'a, [LibosMemoryRegionInitArgument]>,
    len: usize,
}

impl<'a> LibosWriter<'a> {
    /// Allocates a zeroed `LibosMemoryRegionInitArgument` array for `dev`.
    fn new(dev: &'a device::Device<device::Bound>) -> Result<Self> {
        Ok(Self {
            buf: CoherentBox::zeroed_slice(
                dev,
                GSP_PAGE_SIZE / size_of::<LibosMemoryRegionInitArgument>(),
                GFP_KERNEL,
            )?,
            len: 0,
        })
    }

    /// Appends an entry to the array.
    fn push(&mut self, arg: impl Init<LibosMemoryRegionInitArgument>) -> Result {
        self.buf.init_at(self.len, arg)?;
        self.len += 1;
        Ok(())
    }

    /// Consumes the writer and returns the underlying coherent DMA allocation.
    fn finish(self) -> Coherent<'a, [LibosMemoryRegionInitArgument]> {
        self.buf.into()
    }
}

/// GSP runtime data.
#[pin_data]
pub(crate) struct Gsp<'gsp> {
    /// Libos arguments.
    pub(crate) libos: Coherent<'gsp, [LibosMemoryRegionInitArgument]>,
    /// Log buffers, optionally exposed via debugfs.
    #[pin]
    logs: debugfs::Scope<LogBuffers<'gsp>>,
    /// Command queue.
    #[pin]
    pub(crate) cmdq: Cmdq<'gsp>,
    /// RM arguments.
    rmargs: Coherent<'gsp, GspArgumentsPadded>,
    /// Buffer in which GSP-RM reports its own state.
    rm_state_monitor: Coherent<'gsp, [u8; GSP_PAGE_SIZE]>,
}

impl<'gsp> Gsp<'gsp> {
    // Creates an in-place initializer for a `Gsp` manager for `pdev`.
    pub(crate) fn new(
        pdev: &'gsp pci::Device<device::Bound>,
        bar: Bar0<'gsp>,
    ) -> impl PinInit<Self, Error> + 'gsp {
        pin_init::pin_init_scope(move || {
            let dev = pdev.as_ref();

            let log_buffers = LogBuffers::new(dev)?;

            // Initialise the logging structures. The OpenRM equivalents are in:
            // _kgspInitLibosLoggingStructures (allocates memory for buffers)
            // kgspSetupLibosInitArgs_IMPL (creates pLibosInitArgs[] array)
            Ok(try_pin_init!(Self {
                cmdq <- Cmdq::new(dev, bar),
                rmargs: Coherent::init(dev, GFP_KERNEL, GspArgumentsPadded::new(&cmdq))?,
                rm_state_monitor: Coherent::zeroed(dev, GFP_KERNEL)?,
                libos: {
                    let mut libos = LibosWriter::new(dev)?;
                    log_buffers.init_arguments(&mut libos)?;
                    libos.push(LibosMemoryRegionInitArgument::new("RMARGS", rmargs))?;
                    libos.finish()
                },
                logs <- log_buffers.into_debugfs_scope(),
            }))
        })
    }
}

/// Opaque bundle required to unload the GSP. Created by [`Gsp::boot`], consumed by [`Gsp::unload`].
pub(crate) struct UnloadBundle<'a>(KBox<dyn hal::UnloadBundle + 'a>);

/// The output of [`Gsp::boot`]: the static GPU configuration and the unload bundle.
pub(crate) struct BootResult<'a> {
    /// The unload bundle for [`Gsp::unload`], if one could be built.
    pub(crate) unload_bundle: Option<UnloadBundle<'a>>,
    /// The static GPU configuration as reported by GSP-RM.
    pub(crate) static_info: commands::GspStaticInfo,
}
