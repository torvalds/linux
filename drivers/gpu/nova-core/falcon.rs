// SPDX-License-Identifier: GPL-2.0

//! Falcon microprocessor base support

use hal::FalconHal;

use kernel::{
    device,
    dma::{
        Coherent,
        CoherentBox,
        DmaAddress, //
    },
    io::{
        poll::read_poll_timeout,
        register::Array,
        Io,
        Mmio, //
    },
    num::casts::FromSafeCast,
    prelude::*,
    sizes::SZ_4K,
    time::Delta,
};

use crate::{
    bounded_enum,
    driver::Bar0,
    falcon::hal::LoadMethod,
    gpu::Chipset,
    regs, //
};

pub(crate) mod fsp;
pub(crate) mod gsp;
mod hal;
pub(crate) mod sec2;

/// Alignment (in bytes) of falcon memory blocks.
pub(crate) const MEM_BLOCK_ALIGNMENT: usize = 256;

bounded_enum! {
    /// Revision number of a falcon core, used in the [`crate::regs::NV_PFALCON_FALCON_HWCFG1`]
    /// register.
    #[derive(Debug, Copy, Clone)]
    pub(crate) enum FalconCoreRev with TryFrom<Bounded<u32, 4>> {
        Rev1 = 1,
        Rev2 = 2,
        Rev3 = 3,
        Rev4 = 4,
        Rev5 = 5,
        Rev6 = 6,
        Rev7 = 7,
    }
}

bounded_enum! {
    /// Revision subversion number of a falcon core, used in the
    /// [`crate::regs::NV_PFALCON_FALCON_HWCFG1`] register.
    #[derive(Debug, Copy, Clone)]
    pub(crate) enum FalconCoreRevSubversion with From<Bounded<u32, 2>> {
        Subversion0 = 0,
        Subversion1 = 1,
        Subversion2 = 2,
        Subversion3 = 3,
    }
}

bounded_enum! {
    /// Security mode of the Falcon microprocessor.
    ///
    /// See `falcon.rst` for more details.
    #[derive(Debug, Copy, Clone)]
    pub(crate) enum FalconSecurityModel with TryFrom<Bounded<u32, 2>> {
        /// Non-Secure: runs unsigned code without privileges.
        None = 0,
        /// Light-Secured (LS): Runs signed code with some privileges.
        /// Entry into this mode is only possible from 'Heavy-secure' mode, which verifies the
        /// code's signature.
        ///
        /// Also known as Low-Secure, Privilege Level 2 or PL2.
        Light = 2,
        /// Heavy-Secured (HS): Runs signed code with full privileges.
        /// The code's signature is verified by the Falcon Boot ROM (BROM).
        ///
        /// Also known as High-Secure, Privilege Level 3 or PL3.
        Heavy = 3,
    }
}

bounded_enum! {
    /// Signing algorithm for a given firmware, used in the
    /// [`crate::regs::NV_PFALCON2_FALCON_MOD_SEL`] register. It is passed to the Falcon Boot ROM
    /// (BROM) as a parameter.
    #[derive(Debug, Copy, Clone)]
    pub(crate) enum FalconModSelAlgo with TryFrom<Bounded<u32, 8>> {
        /// AES.
        Aes = 0,
        /// RSA3K.
        Rsa3k = 1,
    }
}

bounded_enum! {
    /// Valid values for the `size` field of the [`crate::regs::NV_PFALCON_FALCON_DMATRFCMD`]
    /// register.
    #[derive(Debug, Copy, Clone)]
    pub(crate) enum DmaTrfCmdSize with TryFrom<Bounded<u32, 3>> {
        /// 256 bytes transfer.
        Size256B = 0x6,
    }
}

bounded_enum! {
    /// Currently active core on a dual falcon/riscv (Peregrine) controller.
    #[derive(Debug, Copy, Clone, PartialEq, Eq)]
    pub(crate) enum PeregrineCoreSelect with From<Bounded<u32, 1>> {
        /// Falcon core is active.
        Falcon = 0,
        /// RISC-V core is active.
        Riscv = 1,
    }
}

/// Different types of memory present in a falcon core.
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub(crate) enum FalconMem {
    /// Secure Instruction Memory.
    ImemSecure,
    /// Non-Secure Instruction Memory.
    ImemNonSecure,
    /// Data Memory. If `tag` is set, a transfer into DMEM also tags each block with its source
    /// offset, which is then the DMEM virtual address of the image.
    Dmem { tag: bool },
}

bounded_enum! {
    /// Defines the Framebuffer Interface (FBIF) aperture type.
    /// This determines the memory type for external memory access during a DMA transfer, which is
    /// performed by the Falcon's Framebuffer DMA (FBDMA) engine. See falcon.rst for more details.
    #[derive(Debug, Copy, Clone)]
    pub(crate) enum FalconFbifTarget with TryFrom<Bounded<u32, 2>> {
        /// Local Framebuffer (GPU's VRAM memory).
        LocalFb = 0,
        /// Coherent system memory (System DRAM).
        CoherentSysmem = 1,
        /// Non-coherent system memory (System DRAM).
        NoncoherentSysmem = 2,
    }
}

bounded_enum! {
    /// Type of memory addresses to use.
    #[derive(Debug, Copy, Clone)]
    pub(crate) enum FalconFbifMemType with From<Bounded<u32, 1>> {
        /// Virtual memory addresses.
        Virtual = 0,
        /// Physical memory addresses.
        Physical = 1,
    }
}

bounded_enum! {
    /// MMU engine ID under which the falcon's FBIF issues a DMA transfer.
    ///
    /// A kernel driver should select `Bar2Fn0`. (Only GPU firmware selects `Own`.)
    #[derive(Debug, Copy, Clone)]
    pub(crate) enum FalconFbifEngineIdFlag with From<Bounded<u32, 1>> {
        /// The engine ID of PCI function 0's BAR2.
        Bar2Fn0 = 0,
        /// The falcon's own engine ID.
        Own = 1,
    }
}

const PFALCON_REGION_SIZE: usize = SZ_4K;
const PFALCON2_REGION_SIZE: usize = SZ_4K;

/// Type used to represent the `PFALCON` registers.
#[repr(align(4))]
#[derive(FromBytes, IntoBytes)]
pub(crate) struct PFalconRegisters([u8; PFALCON_REGION_SIZE]);

/// Type used to represent the `PFALCON2` registers.
#[repr(align(4))]
#[derive(FromBytes, IntoBytes)]
pub(crate) struct PFalcon2Registers([u8; PFALCON2_REGION_SIZE]);

/// Trait defining the parameters of a given Falcon engine.
///
/// Each engine provides one base for `PFALCON` and `PFALCON2` registers.
pub(crate) trait FalconEngine: Send + Sync + Sized {
    fn pfalcon(io: Bar0<'_>) -> Mmio<'_, PFalconRegisters>;
    fn pfalcon2(io: Bar0<'_>) -> Mmio<'_, PFalcon2Registers>;
}

/// Parameters for the falcon boot ROM.
#[derive(Debug, Clone)]
pub(crate) struct FalconBromParams {
    /// Offset in `DMEM`` of the firmware's signature.
    pub(crate) pkc_data_offset: u32,
    /// Mask of engines valid for this firmware.
    pub(crate) engine_id_mask: u16,
    /// ID of the ucode used to infer a fuse register to validate the signature.
    pub(crate) ucode_id: u8,
}

/// Denotes where the bytes of a firmware segment are.
#[derive(Clone, Copy)]
pub(crate) enum FalconSegmentSource<'a> {
    /// Bytes in system memory.
    Sysmem(&'a [u8]),
    /// Bytes in the framebuffer.
    Framebuffer {
        /// DMA base address in the framebuffer. The falcon adds the segment's
        /// virtual address to it, so the actual segment may not start directly
        /// from here.
        base: u64,
        /// Number of bytes in the segment.
        len: u32,
    },
}

/// Code to load into `IMEM`.
#[derive(Clone)]
pub(crate) struct FalconImemSegment<'a> {
    /// Where the code is.
    pub(crate) source: FalconSegmentSource<'a>,
    /// Offset in `IMEM` at which to load the code.
    pub(crate) dst_start: u32,
    /// Virtual address of the code, used for tagging.
    pub(crate) va: u32,
}

/// Data to load into falcon's `DMEM`.
#[derive(Clone)]
pub(crate) struct FalconDmemSegment<'a> {
    /// Where the data is.
    pub(crate) source: FalconSegmentSource<'a>,
    /// Offset in falcon's `DMEM` at which to load the data.
    pub(crate) dst_start: u32,
    /// Virtual address of the data, used for tagging, or `None` to leave untagged.
    pub(crate) va: Option<u32>,
}

/// Firmware image to load into a falcon.
pub(crate) struct FalconImage<'a> {
    /// Non-secure code.
    pub(crate) imem_ns: Option<FalconImemSegment<'a>>,
    /// Secure code.
    pub(crate) imem_sec: Option<FalconImemSegment<'a>>,
    /// Data of the image.
    pub(crate) dmem: FalconDmemSegment<'a>,
}

/// Trait for a falcon firmware.
///
/// A falcon firmware can be loaded on a given engine.
pub(crate) trait FalconFirmware {
    /// Engine on which this firmware is to be loaded.
    type Target: FalconEngine;

    /// Returns the image to load into the falcon.
    fn image(&self) -> Result<FalconImage<'_>>;

    /// Returns the parameters to write into the BROM registers.
    fn brom_params(&self) -> FalconBromParams;

    /// Returns the start address of the firmware.
    fn boot_addr(&self) -> u32;
}

/// Contains the base parameters common to all Falcon instances.
pub(crate) struct Falcon<'a, E: FalconEngine> {
    hal: KBox<dyn FalconHal<E>>,
    dev: &'a device::Device<device::Bound>,
    bar: Bar0<'a>,
    pfalcon: Mmio<'a, PFalconRegisters>,
    pfalcon2: Mmio<'a, PFalcon2Registers>,
}

impl<'a, E: FalconEngine + 'static> Falcon<'a, E> {
    /// Create a new falcon instance.
    pub(crate) fn new(
        dev: &'a device::Device<device::Bound>,
        chipset: Chipset,
        bar: Bar0<'a>,
    ) -> Result<Self> {
        Ok(Self {
            hal: hal::falcon_hal(chipset)?,
            dev,
            bar,
            pfalcon: E::pfalcon(bar),
            pfalcon2: E::pfalcon2(bar),
        })
    }

    /// Returns the size of this falcon's IMEM in bytes.
    pub(crate) fn imem_size(&self) -> usize {
        let blocks = usize::from(self.pfalcon.read(regs::NV_PFALCON_FALCON_HWCFG).imem_size());

        blocks * MEM_BLOCK_ALIGNMENT
    }

    /// Resets DMA-related registers.
    pub(crate) fn dma_reset(&self) {
        self.pfalcon.update(regs::NV_PFALCON_FBIF_CTL, |v| {
            v.with_allow_phys_no_ctx(true)
        });

        self.pfalcon
            .write_reg(regs::NV_PFALCON_FALCON_DMACTL::zeroed());
    }

    /// Reset the controller, select the falcon core, and wait for memory scrubbing to complete.
    pub(crate) fn reset(&self) -> Result {
        self.hal.reset_eng(self)?;
        self.hal.select_core(self)?;
        self.hal.reset_wait_mem_scrubbing(self)?;

        self.pfalcon
            .write_reg(regs::NV_PFALCON_FALCON_RM::from(crate::gpu::boot_0_raw(
                self.bar,
            )));

        Ok(())
    }

    /// Falcons supports up to four ports, but we only ever use one, so just hard-code it.
    const PIO_PORT: usize = 0;

    /// Write a slice to Falcon IMEM memory using programmed I/O (PIO).
    ///
    /// Returns `EINVAL` if `data.len()` is not a multiple of 4, and `EOVERFLOW` if
    /// `dst_start` does not fit in the `offs` field of `IMEMC`.
    fn pio_wr_imem_slice(
        &self,
        data: &[u8],
        dst_start: u32,
        secure: bool,
        start_tag: u16,
    ) -> Result {
        // Rejecting misaligned images here allows us to avoid checking
        // inside the loops.
        if data.len() % 4 != 0 {
            return Err(EINVAL);
        }

        self.pfalcon.write(
            Array::at(Self::PIO_PORT),
            regs::NV_PFALCON_FALCON_IMEMC::zeroed()
                .with_secure(secure)
                .with_aincw(true)
                .try_with_offs(dst_start)?,
        );

        for (n, block) in data.chunks(MEM_BLOCK_ALIGNMENT).enumerate() {
            let n = u16::try_from(n)?;
            let tag: u16 = start_tag.checked_add(n).ok_or(ERANGE)?;
            self.pfalcon.write(
                Array::at(Self::PIO_PORT),
                regs::NV_PFALCON_FALCON_IMEMT::zeroed().with_tag(tag),
            );
            for word in block.chunks_exact(4) {
                let w = [word[0], word[1], word[2], word[3]];
                self.pfalcon.write(
                    Array::at(Self::PIO_PORT),
                    regs::NV_PFALCON_FALCON_IMEMD::zeroed().with_data(u32::from_le_bytes(w)),
                );
            }
        }

        Ok(())
    }

    /// Write a slice to Falcon DMEM memory using programmed I/O (PIO).
    ///
    /// Returns `EINVAL` if `data.len()` is not a multiple of 4, and `EOVERFLOW` if
    /// `dst_start` does not fit in the `offs` field of `DMEMC`.
    fn pio_wr_dmem_slice(&self, data: &[u8], dst_start: u32) -> Result {
        // Rejecting misaligned images here allows us to avoid checking
        // inside the loops.
        if data.len() % 4 != 0 {
            return Err(EINVAL);
        }

        self.pfalcon.write(
            Array::at(Self::PIO_PORT),
            regs::NV_PFALCON_FALCON_DMEMC::zeroed()
                .with_aincw(true)
                .try_with_offs(dst_start)?,
        );

        for word in data.chunks_exact(4) {
            let w = [word[0], word[1], word[2], word[3]];
            self.pfalcon.write(
                Array::at(Self::PIO_PORT),
                regs::NV_PFALCON_FALCON_DMEMD::zeroed().with_data(u32::from_le_bytes(w)),
            );
        }

        Ok(())
    }

    /// Programs FBIF context DMA slot `ctx_dma` with the value that `configure` returns, runs `f`,
    /// and restores the slot once `f` has returned `Ok`.
    ///
    /// The slot keeps the programmed value if `f` fails, since a falcon that `f` started and that
    /// has not halted may still be reading through the aperture.
    ///
    /// # Errors
    ///
    /// - `EINVAL` if `ctx_dma` is not a context DMA slot that the falcon has.
    ///
    /// Errors from `f` are propagated as-is.
    pub(crate) fn with_fbif_transcfg<R>(
        &self,
        ctx_dma: u32,
        configure: impl FnOnce(regs::NV_PFALCON_FBIF_TRANSCFG) -> regs::NV_PFALCON_FBIF_TRANSCFG,
        f: impl FnOnce() -> Result<R>,
    ) -> Result<R> {
        let transcfg =
            regs::NV_PFALCON_FBIF_TRANSCFG::try_at(usize::from_safe_cast(ctx_dma)).ok_or(EINVAL)?;

        let saved = self.pfalcon.read(transcfg);
        self.pfalcon.write(transcfg, configure(saved));

        let result = f()?;

        self.pfalcon.write(transcfg, saved);

        Ok(result)
    }

    /// Perform a DMA write from `src` at `src_offset` into the falcon's `target_mem` at
    /// `dst_start`.
    fn dma_wr(
        &self,
        src: FalconSegmentSource<'_>,
        target_mem: FalconMem,
        src_offset: u32,
        dst_start: u32,
    ) -> Result {
        const DMA_LEN: u32 = cv!(MEM_BLOCK_ALIGNMENT);

        // Declare `dma_obj` here so it lives long enough for transfers to
        // complete.
        let dma_obj;
        let (dma_base, fbif_target, len) = match src {
            FalconSegmentSource::Sysmem(data) => {
                dma_obj = self.dma_stage(data, src_offset)?;

                (
                    dma_obj.dma_address(),
                    FalconFbifTarget::CoherentSysmem,
                    u32::try_from(data.len())?,
                )
            }
            FalconSegmentSource::Framebuffer { base, len } => {
                (base, FalconFbifTarget::LocalFb, len)
            }
        };

        // DMA transfers can only be done in units of 256 bytes. Compute how many such transfers we
        // need to perform.
        let num_transfers = len.div_ceil(DMA_LEN);

        if dma_base % DmaAddress::from(DMA_LEN) > 0 {
            dev_err!(
                self.dev,
                "DMA transfer start addresses must be a multiple of {}\n",
                DMA_LEN
            );
            return Err(EINVAL);
        }

        // Set up the base source DMA address.

        self.pfalcon
            .write_reg(regs::NV_PFALCON_FALCON_DMATRFBASE::zeroed().with_base(
                // CAST: `as u32` is used on purpose since we do want to strip the upper bits,
                // which will be written to `NV_PFALCON_FALCON_DMATRFBASE1`.
                (dma_base >> 8) as u32,
            ));
        self.pfalcon.write_reg(
            regs::NV_PFALCON_FALCON_DMATRFBASE1::zeroed().try_with_base(dma_base >> 40)?,
        );

        let cmd = regs::NV_PFALCON_FALCON_DMATRFCMD::zeroed()
            .with_size(DmaTrfCmdSize::Size256B)
            .with_falcon_mem(target_mem);

        self.pfalcon
            .update(regs::NV_PFALCON_FBIF_TRANSCFG::at(0), |v| {
                v.with_target(fbif_target)
                    .with_mem_type(FalconFbifMemType::Physical)
                    .with_engine_id_flag(FalconFbifEngineIdFlag::Bar2Fn0)
            });

        for pos in (0..num_transfers).map(|i| i * DMA_LEN) {
            // Perform a transfer of size `DMA_LEN`.
            self.pfalcon.write_reg(
                regs::NV_PFALCON_FALCON_DMATRFMOFFS::zeroed()
                    .try_with_offs(dst_start.checked_add(pos).ok_or(EOVERFLOW)?)?,
            );
            // The source offset doubles as the virtual address tag for IMEM and tagged DMEM.
            self.pfalcon.write_reg(
                regs::NV_PFALCON_FALCON_DMATRFFBOFFS::zeroed()
                    .with_offs(src_offset.checked_add(pos).ok_or(EOVERFLOW)?),
            );

            self.pfalcon.write_reg(cmd);

            // Wait for the transfer to complete.
            // TIMEOUT: arbitrarily large value, no DMA transfer to the falcon's small memories
            // should ever take that long.
            read_poll_timeout(
                || Ok(self.pfalcon.read(regs::NV_PFALCON_FALCON_DMATRFCMD)),
                |r| r.idle(),
                Delta::ZERO,
                Delta::from_secs(2),
            )?;
        }

        Ok(())
    }

    /// Returns a DMA object with `data` at `offset`, padded with zeros up to
    /// the next multiple of [`MEM_BLOCK_ALIGNMENT`].
    fn dma_stage(&self, data: &[u8], offset: u32) -> Result<Coherent<'a, [u8]>> {
        let offset = usize::from_safe_cast(offset);

        // DMA copies are done in chunks of `MEM_BLOCK_ALIGNMENT`, so pad the length
        // accordingly and fill with `0`.
        let mut dma_obj = CoherentBox::zeroed_slice(
            self.dev,
            offset + data.len().next_multiple_of(MEM_BLOCK_ALIGNMENT),
            GFP_KERNEL,
        )?;

        // PANIC: `dma_obj` has at least `offset + data.len()` bytes.
        dma_obj[offset..offset + data.len()].copy_from_slice(data);

        Ok(dma_obj.into())
    }

    /// Load `segment` into `IMEM`, as secure code if `secure` is set.
    fn load_imem(&self, segment: &FalconImemSegment<'_>, secure: bool) -> Result {
        match (segment.source, self.hal.load_method()) {
            (FalconSegmentSource::Sysmem(data), LoadMethod::Pio) => self.pio_wr_imem_slice(
                data,
                segment.dst_start,
                secure,
                u16::try_from(segment.va >> 8)?,
            ),
            (source, _) => self.dma_wr(
                source,
                if secure {
                    FalconMem::ImemSecure
                } else {
                    FalconMem::ImemNonSecure
                },
                segment.va,
                segment.dst_start,
            ),
        }
    }

    /// Load `segment` into falcon's `DMEM`.
    fn load_dmem(&self, segment: &FalconDmemSegment<'_>) -> Result {
        match (segment.source, self.hal.load_method()) {
            (FalconSegmentSource::Sysmem(data), LoadMethod::Pio) => {
                // Tagging not possible if using PIO.
                if segment.va.is_some() {
                    return Err(EINVAL);
                }

                self.pio_wr_dmem_slice(data, segment.dst_start)
            }
            (source, _) => self.dma_wr(
                source,
                FalconMem::Dmem {
                    tag: segment.va.is_some(),
                },
                segment.va.unwrap_or(0),
                segment.dst_start,
            ),
        }
    }

    /// Load a firmware image into Falcon memory, using the preferred method for the current
    /// chipset.
    fn load(&self, image: &FalconImage<'_>) -> Result {
        self.dma_reset();

        if let Some(segment) = &image.imem_ns {
            self.load_imem(segment, false)?;
        }
        if let Some(segment) = &image.imem_sec {
            self.load_imem(segment, true)?;
        }
        self.load_dmem(&image.dmem)
    }

    /// Wait until the falcon CPU is halted.
    pub(crate) fn wait_till_halted(&self) -> Result<()> {
        // TIMEOUT: arbitrarily large value, firmwares should complete in less than 2 seconds.
        read_poll_timeout(
            || Ok(self.pfalcon.read(regs::NV_PFALCON_FALCON_CPUCTL)),
            |r| r.halted(),
            Delta::ZERO,
            Delta::from_secs(2),
        )?;

        Ok(())
    }

    /// Start the falcon CPU.
    pub(crate) fn start(&self) -> Result<()> {
        match self.pfalcon.read(regs::NV_PFALCON_FALCON_CPUCTL).alias_en() {
            true => self
                .pfalcon
                .write_reg(regs::NV_PFALCON_FALCON_CPUCTL_ALIAS::zeroed().with_startcpu(true)),
            false => self
                .pfalcon
                .write_reg(regs::NV_PFALCON_FALCON_CPUCTL::zeroed().with_startcpu(true)),
        }

        Ok(())
    }

    /// Writes values to the mailbox registers if provided.
    pub(crate) fn write_mailboxes(&self, mbox0: Option<u32>, mbox1: Option<u32>) {
        if let Some(mbox0) = mbox0 {
            self.pfalcon
                .write_reg(regs::NV_PFALCON_FALCON_MAILBOX0::zeroed().with_value(mbox0));
        }

        if let Some(mbox1) = mbox1 {
            self.pfalcon
                .write_reg(regs::NV_PFALCON_FALCON_MAILBOX1::zeroed().with_value(mbox1));
        }
    }

    /// Reads the value from `mbox0` register.
    pub(crate) fn read_mailbox0(&self) -> u32 {
        self.pfalcon.read(regs::NV_PFALCON_FALCON_MAILBOX0).value()
    }

    /// Reads the value from `mbox1` register.
    pub(crate) fn read_mailbox1(&self) -> u32 {
        self.pfalcon.read(regs::NV_PFALCON_FALCON_MAILBOX1).value()
    }

    /// Reads values from both mailbox registers.
    pub(crate) fn read_mailboxes(&self) -> (u32, u32) {
        let mbox0 = self.read_mailbox0();
        let mbox1 = self.read_mailbox1();

        (mbox0, mbox1)
    }

    /// Load `fw` into the falcon and start running it.
    ///
    /// `mbox0` and `mbox1` are optional parameters to write into the `MBOX0` and `MBOX1` registers
    /// prior to running.
    ///
    /// Wait up to two seconds for the firmware to complete, and return its exit status read from
    /// the `MBOX0` and `MBOX1` registers.
    pub(crate) fn boot<F: FalconFirmware<Target = E>>(
        &self,
        fw: &F,
        mbox0: Option<u32>,
        mbox1: Option<u32>,
    ) -> Result<(u32, u32)> {
        fw.image()
            .and_then(|image| self.load(&image))
            .inspect_err(|e| dev_err!(self.dev, "Failed to load falcon firmware: {:?}\n", e))?;
        self.hal.program_brom(self, &fw.brom_params());
        self.pfalcon
            .write_reg(regs::NV_PFALCON_FALCON_BOOTVEC::zeroed().with_value(fw.boot_addr()));
        self.write_mailboxes(mbox0, mbox1);
        self.start()?;
        self.wait_till_halted()?;
        Ok(self.read_mailboxes())
    }

    /// Returns the fused version of the signature to use in order to run a HS firmware on this
    /// falcon instance. `engine_id_mask` and `ucode_id` are obtained from the firmware header.
    pub(crate) fn signature_reg_fuse_version(
        &self,
        engine_id_mask: u16,
        ucode_id: u8,
    ) -> Result<u32> {
        self.hal
            .signature_reg_fuse_version(self, engine_id_mask, ucode_id)
    }

    /// Check if the RISC-V core is active.
    ///
    /// Note that this does not guarantee that the RISC-V core is halted if it returns `false`.
    ///
    /// Returns `true` if the RISC-V core is active, `false` otherwise.
    pub(crate) fn is_riscv_active(&self) -> bool {
        self.hal.is_riscv_active(self)
    }

    /// Checks whether the RISC-V core is halted.
    ///
    /// Note that this does not guarantee that the RISC-V core is active if it returns `false`.
    ///
    /// Returns [`ENOTSUPP`] if the status is not available.
    pub(crate) fn is_riscv_halted(&self) -> Result<bool> {
        self.hal.is_riscv_halted(self)
    }

    /// Write the application version to the OS register.
    pub(crate) fn write_os_version(&self, app_version: u32) {
        self.pfalcon
            .write_reg(regs::NV_PFALCON_FALCON_OS::zeroed().with_value(app_version));
    }
}
