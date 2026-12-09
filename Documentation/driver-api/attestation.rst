.. SPDX-License-Identifier: GPL-2.0
.. include:: <isonum.txt>

=====================
Attestation Subsystem
=====================

Attestation subsystem is intended to support drivers for all Roots of Trust
(ROTs), both local to the CPU and on-device ROTs accessed through SPDM. A well
known example of a ROT is a Trusted Platform Module, though many different
specifications for much simpler ROTs exist now.

In general a ROT is a HW device that securely holds a private key, can generate
a signed evidence reflecting its current state and often includes a measurement
register system to create a tamper proof log signed by its private key.
Sophisticated ROTs may also provide functions like sealing.

ROTs have become a significant security technology in the server space. They are
used to ensure the supply chain has not been tampered with and confirm directly
that devices are running expected untampered firmware and software.

Measurement Registers
=====================

"Measurement Registers" (called a PCR in the TPM standards) are used for
creating a tamper proof log. The register stores the current top of something
like a Merkle Tree which chains cryptographic hash functions together to reflect
the current content of a dynamically growing log. When the ROT generates signed
evidence it will sign this value which allows verifying that the associated log
is unchanged.

.. kernel-doc:: include/linux/tsm-mr.h
   :internal:

.. kernel-doc:: drivers/attestation/tsm-mr.c
   :export:
