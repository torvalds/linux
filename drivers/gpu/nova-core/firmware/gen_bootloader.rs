// SPDX-License-Identifier: GPL-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.

//! The generic falcon bootloader: a small program that the driver loads into a falcon's IMEM by
//! PIO. It reads a descriptor that the driver writes at DMEM offset 0, and loads the image that
//! the descriptor names into IMEM and DMEM by DMA.

use kernel::{
    device,
    num::{
        casts::FromSafeCast,
        Bounded,
        TryIntoBounded, //
    },
    prelude::*,
    ptr::Alignable, //
};
use zerocopy_derive::Immutable;

use crate::{
    falcon::{
        self,
        gsp::Gsp,
        Falcon,
        FalconBromParams,
        FalconDmemSegment,
        FalconFbifMemType,
        FalconFbifTarget,
        FalconFirmware,
        FalconImage,
        FalconImemSegment,
        FalconSegmentSource, //
    },
    firmware::{
        tlv::{
            request_tlv, //
            Tlv,
        },
        FalconUCodeDescV2, //
    },
    gpu::Chipset,
};

/// Structure used by the boot-loader to load the rest of the code.
///
/// This has to be filled by the GPU driver and copied into DMEM at offset
/// [`BootloaderDesc.dmem_load_off`].
#[repr(C, packed)]
#[derive(Debug, Clone, FromBytes, IntoBytes, Immutable)]
pub(crate) struct BootloaderDmemDescV2 {
    /// Reserved, should always be first element.
    reserved: [u32; 4],
    /// 16B signature for secure code, 0s if no secure code.
    signature: [u32; 4],
    /// DMA context used by the bootloader while loading code/data.
    ctx_dma: u32,
    /// 256B-aligned physical FB address where code is located.
    code_dma_base: u64,
    /// Offset from `code_dma_base` where the non-secure code is located.
    ///
    /// Also used as destination IMEM offset of non-secure code as the DMA firmware object is
    /// expected to be a mirror image of its loaded state.
    ///
    /// Must be multiple of 256.
    non_sec_code_off: u32,
    /// Size of the non-secure code part.
    non_sec_code_size: u32,
    /// Offset from `code_dma_base` where the secure code is located (must be multiple of 256).
    ///
    /// Also used as destination IMEM offset of secure code as the DMA firmware object is expected
    /// to be a mirror image of its loaded state.
    ///
    /// Must be multiple of 256.
    sec_code_off: u32,
    /// Size of the secure code part.
    sec_code_size: u32,
    /// Code entry point invoked by the bootloader after code is loaded.
    code_entry_point: u32,
    /// 256B-aligned physical FB address where data is located.
    data_dma_base: u64,
    /// Size of data block (should be multiple of 256B).
    data_size: u32,
    /// Number of arguments to be passed to the target firmware being loaded.
    argc: u32,
    /// Arguments to be passed to the target firmware being loaded.
    argv: u32,
}

impl BootloaderDmemDescV2 {
    /// Context DMA slot through which the bootloader reads the image: physical, non-coherent
    /// system memory.
    const FALCON_DMAIDX_PHYS_SYS_NCOH: u32 = 4;

    /// Creates the descriptor of an image whose code is at `code_dma_base` and whose data is at
    /// `data_dma_base`.
    ///
    /// The code DMA object must be a mirror image of the target IMEM layout, because the
    /// bootloader uses the destination offset of each code segment as its source offset too.
    pub(super) fn new(desc: &FalconUCodeDescV2, code_dma_base: u64, data_dma_base: u64) -> Self {
        // `imem_sec_base` is the *virtual* start address of the secure IMEM segment, so subtract
        // `imem_virt_base` to get its physical offset.
        let imem_sec_start = desc.imem_sec_base.saturating_sub(desc.imem_virt_base);

        Self {
            reserved: [0; 4],
            signature: [0; 4],
            ctx_dma: Self::FALCON_DMAIDX_PHYS_SYS_NCOH,
            code_dma_base,
            // Non-secure code always starts at offset 0 of the image, so it is loaded at
            // `imem_phys_base`.
            non_sec_code_off: desc.imem_phys_base,
            // `imem_load_size` includes the size of the secure segment, so subtract it to
            // get the correct amount of data to copy.
            non_sec_code_size: desc.imem_load_size.saturating_sub(desc.imem_sec_size),
            sec_code_off: desc.imem_phys_base.saturating_add(imem_sec_start),
            sec_code_size: desc.imem_sec_size,
            code_entry_point: 0,
            data_dma_base,
            data_size: desc.dmem_load_size,
            argc: 0,
            argv: 0,
        }
    }
}

/// The generic falcon bootloader image and its IMEM load parameters.
pub(crate) struct GenericBootloader {
    /// Bootloader code, zero-padded to a whole number of falcon memory blocks.
    ucode: KVec<u8>,
    /// Tag under which the first code block is loaded.
    start_tag: u16,
}

impl GenericBootloader {
    /// Loads the generic bootloader image for `chipset`.
    ///
    /// # Errors
    ///
    /// - `EINVAL` if a required TLV field is absent.
    /// - `ENOMEM` if the padded copy of the code cannot be allocated.
    pub(crate) fn new(dev: &device::Device, chipset: Chipset) -> Result<Self> {
        let fw = request_tlv(dev, chipset, "gen_bootloader")?;
        let tlv = Tlv::new(fw.data())?;
        dev_dbg!(
            dev,
            "loaded generic bootloader firmware v{}\n",
            tlv.get_string(b"VERS")?
        );

        let ucode = {
            let blob = tlv.get_bytes(b"BLOB")?;
            let code_size = usize::from_safe_cast(tlv.get_u32(b"CDSZ")?);
            let code = blob.get(..code_size).ok_or(EINVAL)?;
            let aligned_code_size = code_size
                .align_up(cv!(falcon::MEM_BLOCK_ALIGNMENT))
                .ok_or(EINVAL)?;

            let mut ucode = KVec::with_capacity(aligned_code_size, GFP_KERNEL)?;
            ucode.extend_from_slice(code, GFP_KERNEL)?;
            ucode.resize(aligned_code_size, 0, GFP_KERNEL)?;

            ucode
        };

        Ok(Self {
            ucode,
            start_tag: u16::try_from(tlv.get_u32(b"STRT")?)?,
        })
    }

    /// Returns the address at which the falcon starts executing the bootloader: the IMEM virtual
    /// address of its first code block.
    fn boot_addr(&self) -> u32 {
        u32::from(self.start_tag) << 8
    }

    /// Runs the bootloader on `falcon` to load and start the image that `dmem_desc` names.
    ///
    /// The bootloader and the descriptor are loaded by PIO, the bootloader in the last blocks of
    /// `falcon`'s IMEM. The bootloader is started with `mbox0` in `MAILBOX0`, and this returns the
    /// mailbox values once the falcon has halted, that is, once the loaded image has run to
    /// completion.
    ///
    /// The caller is expected to reset `falcon` beforehand.
    ///
    /// # Errors
    ///
    /// - `ETIMEDOUT` if the falcon has not halted within two seconds of starting.
    /// - `EINVAL` if `dmem_desc`'s DMA context isn't valid.
    /// - `EOVERFLOW` if the bootloader does not fit in `falcon`'s IMEM.
    ///
    /// Errors from the PIO load are propagated as-is.
    pub(crate) fn run(
        &self,
        falcon: &Falcon<'_, Gsp>,
        dmem_desc: &BootloaderDmemDescV2,
        target: FalconFbifTarget,
        mbox0: u32,
    ) -> Result<(u32, u32)> {
        // The top of IMEM, above the blocks that the bootloader loads the image into.
        let imem_dst_start = falcon
            .imem_size()
            .checked_sub(self.ucode.len())
            .ok_or(EOVERFLOW)?
            .try_into_bounded()
            .ok_or(EINVAL)?;

        falcon.with_fbif_transcfg(
            dmem_desc.ctx_dma,
            |v| {
                v.with_target(target)
                    .with_mem_type(FalconFbifMemType::Physical)
            },
            || {
                let fw = GenericBootloaderLoad {
                    bootloader: self,
                    imem_dst_start,
                    dmem_desc,
                };

                falcon.boot(&fw, Some(mbox0), None)
            },
        )
    }
}

/// The generic bootloader together with the descriptor that it reads from DMEM
/// offset 0, as one [`FalconFirmware`].
struct GenericBootloaderLoad<'a> {
    bootloader: &'a GenericBootloader,
    /// Byte offset in IMEM at which the bootloader's code is loaded.
    imem_dst_start: Bounded<u32, 24>,
    dmem_desc: &'a BootloaderDmemDescV2,
}

impl FalconFirmware for GenericBootloaderLoad<'_> {
    type Target = Gsp;

    fn image(&self) -> Result<FalconImage<'_>> {
        Ok(FalconImage {
            imem_ns: Some(FalconImemSegment {
                source: FalconSegmentSource::Sysmem(self.bootloader.ucode.as_ref()),
                dst_start: self.imem_dst_start.get(),
                va: self.bootloader.boot_addr(),
            }),
            imem_sec: None,
            dmem: FalconDmemSegment {
                source: FalconSegmentSource::Sysmem(self.dmem_desc.as_bytes()),
                dst_start: 0,
                va: None,
            },
        })
    }

    fn brom_params(&self) -> FalconBromParams {
        // The bootloader is unsigned, and the falcon HALs of the chipsets that load it this way
        // write no BROM registers, so these values never reach hardware.
        FalconBromParams {
            pkc_data_offset: 0,
            engine_id_mask: 0,
            ucode_id: 0,
        }
    }

    fn boot_addr(&self) -> u32 {
        self.bootloader.boot_addr()
    }
}
