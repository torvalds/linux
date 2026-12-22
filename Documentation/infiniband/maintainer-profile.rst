.. SPDX-License-Identifier: GPL-2.0

RDMA maintainer entry profile
=============================

Development branches
--------------------

The RDMA tree is available at
git://git.kernel.org/pub/scm/linux/kernel/git/rdma/rdma.git.
Its branches represent different stages of patch acceptance:

* ``wip/*`` branches are the maintainers' work-in-progress queues.  Patches
  there are pending 0-day build validation, and may be amended, reordered,
  rebased or dropped.  Inclusion in a ``wip/*`` branch does not mean that a
  patch has been accepted for upstream submission.  Do not depend on these
  branches as a stable base unless agreed with the maintainers.
* ``for-next`` contains accepted changes for the next merge window,
  including new features and cleanups.
* ``for-rc`` contains accepted fixes for the current release cycle.

Base new development on ``for-next`` and fixes for the current release on
``for-rc``.  Indicate the intended target with the ``rdma-next`` or
``rdma-rc`` subject prefix, respectively.

Bug fixes
---------

Before -rc4 is released, almost all bug fixes should target ``for-rc``.
From -rc4 onward, only fixes for build failures or user-triggerable kernel
panics are eligible for ``for-rc``.  Send other fixes to ``for-next``.

Fixes specific to RXE and SIW must target ``for-next`` throughout the
release cycle.

Every bug fix must include a ``Fixes:`` tag identifying the commit that
introduced the bug.  This requirement applies regardless of the target
branch.

When claiming that a bug causes a kernel panic, include the full kernel
panic output in the commit message.  A summary, an excerpt or a link to
the output is not sufficient.

Stable fixes
------------

For RDMA patches, add ``Cc: stable@vger.kernel.org`` only for fixes to
reproduced bugs that affect the userspace API (UAPI) or have another
user-visible effect.  In both cases, the bug must be triggerable and have
been reproduced; a suspected problem found by inspection alone is not
enough.

SIW and RXE
-----------

Soft iWARP (SIW) and Soft RoCE (RXE) provide virtual RDMA devices for
development and testing without RDMA hardware.  The RDMA subsystem
maintains these drivers as testing devices.

Do not target SIW or RXE for reports to security@kernel.org or for
backports through stable@vger.kernel.org.  Report bugs specific to these
drivers, and submit their fixes, through the normal RDMA mailing list and
review process without copying either address.

This policy applies to the SIW and RXE drivers themselves.  Bugs in shared
RDMA core code discovered using these devices must be assessed for their
impact on other RDMA devices under the usual stable and security rules.
