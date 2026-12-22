.. SPDX-License-Identifier: GPL-2.0
.. Copyright © 2017-2020 Mickaël Salaün <mic@digikod.net>
.. Copyright © 2019-2020 ANSSI
.. Copyright © 2021-2022 Microsoft Corporation

.. _landlock-unprivileged-access-control:

==========================
Landlock: Sandboxing guide
==========================

:Author: Mickaël Salaün
:Date: December 2026

The goal of Landlock is to enable restriction of ambient rights (e.g. global
filesystem or network access) for a set of processes.  Because Landlock
is a stackable LSM, it makes it possible to create safe security sandboxes as
new security layers in addition to the existing system-wide access-controls.
This kind of sandbox is expected to help mitigate the security impact of bugs or
unexpected/malicious behaviors in user space applications.  Landlock empowers
any process, including unprivileged ones, to securely restrict themselves.

We can quickly make sure that Landlock is enabled in the running system by
looking for "landlock: Up and running" in kernel logs (as root):
``dmesg | grep landlock || journalctl -kb -g landlock`` .
Developers can also easily check for Landlock support with a
:ref:`related system call <landlock_abi_versions>`.
If Landlock is not currently supported, we need to
:ref:`configure the kernel appropriately <kernel_support>`.

Landlock libraries
==================

When using Landlock from Rust or Go, we strongly recommend the `Landlock
crate <https://crates.io/crates/landlock>`_ or the `Go Landlock package
<https://pkg.go.dev/github.com/landlock-lsm/go-landlock/landlock>`_ rather
than calling the system calls directly.  The Landlock team maintains these
libraries and tests them across kernel versions.  They simplify sandbox setup
and help it work across kernels that support different Landlock features.

See the library documentation for examples.  For guidance on handling
differences between kernel versions, see `Backward and forward compatibility`_.

Landlock rules
==============

A Landlock rule describes the actions a process is allowed to perform on a
specific resource.  A set of rules is aggregated in a ruleset, which can then
restrict the thread enforcing it, and its future children.

The existing types of rules are:

Filesystem rules
    The rule key is a file hierarchy, and the actions it allows are
    defined with `filesystem access rights`.

Network rules (since ABI v4 for TCP and v10 for UDP)
    For these rules, the object is a TCP or UDP port,
    and the related actions are defined with `network access rights`.

Capability rules (since ABI v12)
    The rule body lists which Linux capabilities (see
    :manpage:`capabilities(7)`) the process may exercise; the action is
    defined with `permission flags`.

Namespace rules (since ABI v12)
    The rule body lists which namespace types (see
    :manpage:`namespaces(7)`) the process may use; the action is defined
    with `permission flags`.

Defining and enforcing a security policy
----------------------------------------

We first need to define the ruleset that will contain our rules.

For this example, the ruleset will contain rules that only allow some
filesystem read actions and some specific UDP and TCP actions. Filesystem
write actions and other TCP/UDP actions will be denied.

The ruleset then needs to handle all these kinds of actions.  This is
required for backward and forward compatibility (i.e. the kernel and user
space may not know each other's supported restrictions), hence the need
to be explicit about the denied-by-default access rights.

.. code-block:: c

    struct landlock_ruleset_attr ruleset_attr = {
        .handled_access_fs =
            LANDLOCK_ACCESS_FS_EXECUTE |
            LANDLOCK_ACCESS_FS_WRITE_FILE |
            LANDLOCK_ACCESS_FS_READ_FILE |
            LANDLOCK_ACCESS_FS_READ_DIR |
            LANDLOCK_ACCESS_FS_REMOVE_DIR |
            LANDLOCK_ACCESS_FS_REMOVE_FILE |
            LANDLOCK_ACCESS_FS_MAKE_CHAR |
            LANDLOCK_ACCESS_FS_MAKE_DIR |
            LANDLOCK_ACCESS_FS_MAKE_REG |
            LANDLOCK_ACCESS_FS_MAKE_SOCK |
            LANDLOCK_ACCESS_FS_MAKE_FIFO |
            LANDLOCK_ACCESS_FS_MAKE_BLOCK |
            LANDLOCK_ACCESS_FS_MAKE_SYM |
            LANDLOCK_ACCESS_FS_REFER |
            LANDLOCK_ACCESS_FS_TRUNCATE |
            LANDLOCK_ACCESS_FS_IOCTL_DEV |
            LANDLOCK_ACCESS_FS_RESOLVE_UNIX,
        .handled_access_net =
            LANDLOCK_ACCESS_NET_BIND_TCP |
            LANDLOCK_ACCESS_NET_CONNECT_TCP |
            LANDLOCK_ACCESS_NET_BIND_UDP |
            LANDLOCK_ACCESS_NET_CONNECT_SEND_UDP,
        .scoped =
            LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET |
            LANDLOCK_SCOPE_SIGNAL,
        .handled_permissions =
            LANDLOCK_PERMISSION_NAMESPACE_USE |
            LANDLOCK_PERMISSION_CAPABILITY_USE,
    };

To be compatible with older Linux versions, we detect the available Landlock ABI
version and filter out unsupported ruleset features:

.. code-block:: c

    int abi;

    abi = landlock_create_ruleset(NULL, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 0) {
        /* Degrades gracefully if Landlock is not handled. */
        perror("The running kernel does not enable to use Landlock");
        return 0;
    }
    switch (abi) {
    case 1:
        /* Removes LANDLOCK_ACCESS_FS_REFER for ABI < 2 */
        ruleset_attr.handled_access_fs &= ~LANDLOCK_ACCESS_FS_REFER;
        __attribute__((fallthrough));
    case 2:
        /* Removes LANDLOCK_ACCESS_FS_TRUNCATE for ABI < 3 */
        ruleset_attr.handled_access_fs &= ~LANDLOCK_ACCESS_FS_TRUNCATE;
        __attribute__((fallthrough));
    case 3:
        /* Removes network support for ABI < 4 */
        ruleset_attr.handled_access_net &=
            ~(LANDLOCK_ACCESS_NET_BIND_TCP |
              LANDLOCK_ACCESS_NET_CONNECT_TCP);
        __attribute__((fallthrough));
    case 4:
        /* Removes LANDLOCK_ACCESS_FS_IOCTL_DEV for ABI < 5 */
        ruleset_attr.handled_access_fs &= ~LANDLOCK_ACCESS_FS_IOCTL_DEV;
        __attribute__((fallthrough));
    case 5:
        /* Removes LANDLOCK_SCOPE_* for ABI < 6 */
        ruleset_attr.scoped &= ~(LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET |
                                 LANDLOCK_SCOPE_SIGNAL);
        __attribute__((fallthrough));
    case 6 ... 8:
        /* Removes LANDLOCK_ACCESS_FS_RESOLVE_UNIX for ABI < 9 */
        ruleset_attr.handled_access_fs &= ~LANDLOCK_ACCESS_FS_RESOLVE_UNIX;
        __attribute__((fallthrough));
    case 9:
        /* Removes LANDLOCK_ACCESS_NET_*_UDP for ABI < 10 */
        ruleset_attr.handled_access_net &=
            ~(LANDLOCK_ACCESS_NET_BIND_UDP |
              LANDLOCK_ACCESS_NET_CONNECT_SEND_UDP);
        __attribute__((fallthrough));
    case 10:
    case 11:
        /* Removes LANDLOCK_PERMISSION_* for ABI < 12 */
        ruleset_attr.handled_permissions &=
            ~(LANDLOCK_PERMISSION_NAMESPACE_USE |
              LANDLOCK_PERMISSION_CAPABILITY_USE);
    }

This enables the creation of an inclusive ruleset that will contain our rules.

.. code-block:: c

    int ruleset_fd;

    ruleset_fd = landlock_create_ruleset(&ruleset_attr, sizeof(ruleset_attr), 0);
    if (ruleset_fd < 0) {
        perror("Failed to create a ruleset");
        return 1;
    }

We can now add a new rule to this ruleset thanks to the returned file
descriptor referring to this ruleset.  The rule will allow reading and
executing the file hierarchy ``/usr``.  Without another rule, write actions
would then be denied by the ruleset.  To add ``/usr`` to the ruleset, we open
it with the ``O_PATH`` flag and fill the &struct landlock_path_beneath_attr with
this file descriptor.

.. code-block:: c

    int err = 0;
    struct landlock_path_beneath_attr path_beneath = {
        .allowed_access =
            LANDLOCK_ACCESS_FS_EXECUTE |
            LANDLOCK_ACCESS_FS_READ_FILE |
            LANDLOCK_ACCESS_FS_READ_DIR,
    };

    path_beneath.allowed_access &= ruleset_attr.handled_access_fs;
    if (path_beneath.allowed_access) {
        path_beneath.parent_fd = open("/usr", O_PATH | O_CLOEXEC);
        if (path_beneath.parent_fd < 0) {
            perror("Failed to open file");
            close(ruleset_fd);
            return 1;
        }
        err = landlock_add_rule(ruleset_fd, LANDLOCK_RULE_PATH_BENEATH,
                                &path_beneath, 0);
        close(path_beneath.parent_fd);
        if (err) {
            perror("Failed to update ruleset");
            close(ruleset_fd);
            return 1;
        }
    }

As shown above, masking the rule's ``allowed_access`` against the ruleset's
``handled_access_*`` is the recommended best-effort pattern: rights the running
kernel does not support are dropped (the compatibility switch above already
cleared them in ``handled_access_*``), and the rule is skipped if no supported
right remains.

For network access-control, we will add a set of rules to allow DNS
queries, which requires both UDP and TCP. For TCP, we need to allow
outbound connections to port 53, which can be handled and granted starting
with ABI 4:

.. code-block:: c

    struct landlock_net_port_attr tcp_conn = {
        .allowed_access = LANDLOCK_ACCESS_NET_CONNECT_TCP,
        .port = 53,
    };

    tcp_conn.allowed_access &= ruleset_attr.handled_access_net;
    if (tcp_conn.allowed_access)
        err = landlock_add_rule(ruleset_fd, LANDLOCK_RULE_NET_PORT,
                                &tcp_conn, 0);

We also need to be able to send UDP datagrams to port 53, which requires
granting ``LANDLOCK_ACCESS_NET_CONNECT_SEND_UDP``. Since our DNS client will
emit datagrams without explicitly binding to a specific source port, its UDP
socket will automatically bind an ephemeral port. To allow this behaviour,
we also need to grant ``LANDLOCK_ACCESS_NET_BIND_UDP`` on port 0, as if
the program explicitly called :manpage:`bind(2)` on port 0.

.. code-block:: c

    struct landlock_net_port_attr udp_send = {
        .allowed_access = LANDLOCK_ACCESS_NET_CONNECT_SEND_UDP,
        .port = 53,
    };

    udp_send.allowed_access &= ruleset_attr.handled_access_net;
    if (udp_send.allowed_access)
        err = landlock_add_rule(ruleset_fd, LANDLOCK_RULE_NET_PORT,
                                &udp_send, 0);
    [...]

    struct landlock_net_port_attr udp_bind = {
        .allowed_access = LANDLOCK_ACCESS_NET_BIND_UDP,
        .port = 0,
    };

    udp_bind.allowed_access &= ruleset_attr.handled_access_net;
    if (udp_bind.allowed_access)
        err = landlock_add_rule(ruleset_fd, LANDLOCK_RULE_NET_PORT,
                                &udp_bind, 0);

Capability and namespace rules use a different attribute layout:
``permissions`` identifies the permission category (a single
``LANDLOCK_PERMISSION_*`` flag) and a type-specific value field carries the
bitmask to allow within it.  See `Capability and namespace restrictions`_ for
the model.

For capability access-control, we can add rules that allow specific
capabilities (see :manpage:`capabilities(7)` for the list of ``CAP_*``
values).  For instance, to allow ``CAP_SYS_CHROOT`` (so the sandboxed
process can call :manpage:`chroot(2)` inside a user namespace):

.. code-block:: c

    struct landlock_capability_attr cap_attr = {
        .permissions = LANDLOCK_PERMISSION_CAPABILITY_USE,
        .allowed_capabilities = (1ULL << CAP_SYS_CHROOT),
    };

    cap_attr.permissions &= ruleset_attr.handled_permissions;
    if (cap_attr.permissions)
        err = landlock_add_rule(ruleset_fd, LANDLOCK_RULE_CAPABILITY,
                                &cap_attr, 0);

For namespace access-control, we can add rules that allow creating or
reassociating with namespaces of specific types (see :manpage:`namespaces(7)`
for the list of ``CLONE_NEW*`` values).  Creation is covered even when it
returns a file descriptor without making the caller a member.  For instance,
to allow creating user namespaces (which grants all capabilities inside the new
namespace):

.. code-block:: c

    struct landlock_namespace_attr ns_attr = {
        .permissions = LANDLOCK_PERMISSION_NAMESPACE_USE,
        .allowed_namespace_types = CLONE_NEWUSER,
    };

    ns_attr.permissions &= ruleset_attr.handled_permissions;
    if (ns_attr.permissions)
        err = landlock_add_rule(ruleset_fd, LANDLOCK_RULE_NAMESPACE,
                                &ns_attr, 0);

Together, these two rules allow an unprivileged process to create a user
namespace and call :manpage:`chroot(2)` inside it, while denying all other
capabilities and namespace types.  User namespace creation is the one operation
that does not require ``CAP_SYS_ADMIN``, so no capability rule is needed for it.
See `Capability and namespace restrictions`_ for details on capability
requirements.

When passing a non-zero ``flags`` argument to ``landlock_restrict_self()``, a
similar backwards compatibility check is needed for the restrict flags
(see sys_landlock_restrict_self() documentation for available flags):

.. code-block:: c

    __u32 restrict_flags =
        LANDLOCK_RESTRICT_SELF_LOG_NEW_EXEC_ON |
        LANDLOCK_RESTRICT_SELF_TSYNC |
        LANDLOCK_RESTRICT_SELF_NO_NEW_PRIVS;
    switch (abi) {
    case 1 ... 6:
        /* Removes logging flags for ABI < 7 */
        restrict_flags &= ~(LANDLOCK_RESTRICT_SELF_LOG_SAME_EXEC_OFF |
                            LANDLOCK_RESTRICT_SELF_LOG_NEW_EXEC_ON |
                            LANDLOCK_RESTRICT_SELF_LOG_SUBDOMAINS_OFF);
        __attribute__((fallthrough));
    case 7:
        /*
         * Removes multithreaded enforcement flag for ABI < 8
         *
         * WARNING: Without this flag, calling landlock_restrict_self(2) is
         * only equivalent if the calling process is single-threaded. Below
         * ABI v8 (and as of ABI v8, when not using this flag), a Landlock
         * policy would only be enforced for the calling thread and its
         * children (and not for all threads, including parents and siblings).
         */
        restrict_flags &= ~LANDLOCK_RESTRICT_SELF_TSYNC;
        __attribute__((fallthrough));
    case 8 ... 10:
        /* Removes no new privs flag for ABI < 11 */
        restrict_flags &= ~LANDLOCK_RESTRICT_SELF_NO_NEW_PRIVS;
    }

The next step is to restrict the current thread from gaining more privileges
(e.g. through a SUID binary).  For unprivileged processes, setting the
no_new_privs attribute is required by Landlock.

Processes with ``CAP_SYS_ADMIN`` in their namespace can enforce a ruleset
without setting no_new_privs, but leaving no_new_privs unset is risky even
when Landlock does not require this attribute: sandboxed processes could
still execute set-user-ID, set-group-ID or file-capability binaries, which
would then run with elevated privileges while being restricted by a Landlock
domain they may not expect, making them potential confused deputies.
no_new_privs should only be left unset if such a privilege transition is
expected.

We now have a ruleset with the first rule allowing read and execute access to
``/usr`` while denying all other handled accesses for the filesystem, and two
more rules allowing DNS queries.

.. code-block:: c

    /*
     * If the ABI > 10, we can tie setting no_new_privs with successful ruleset
     * enforcement and skip the manual prctl(PR_SET_NO_NEW_PRIVS, ...) call.
     */
    if (!(restrict_flags & LANDLOCK_RESTRICT_SELF_NO_NEW_PRIVS) &&
        prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) {
        perror("Failed to restrict privileges");
        close(ruleset_fd);
        return 1;
    }

The current thread is now ready to sandbox itself with the ruleset.

.. code-block:: c

    if (landlock_restrict_self(ruleset_fd, restrict_flags)) {
        perror("Failed to enforce ruleset");
        close(ruleset_fd);
        return 1;
    }
    close(ruleset_fd);

If the ``landlock_restrict_self`` system call succeeds, the current thread is
now restricted and this policy will be enforced on all its subsequently created
children as well.  Enforcing another ruleset can only add restrictions to the
calling thread's own policy.  These threads are now in a new Landlock domain,
which is a merger of their parent one (if any) with the new ruleset.

.. warning::

   Without ``LANDLOCK_RESTRICT_SELF_TSYNC``, enforcing a ruleset leaves
   existing sibling threads' Landlock policies unchanged.  To sandbox the
   whole process, use thread synchronization when available (see
   sys_landlock_restrict_self()), or enforce the ruleset before creating other
   threads.  Successful thread synchronization replaces sibling policies with
   the caller's resulting policy rather than adding a layer to theirs.

Full working code can be found in `samples/landlock/sandboxer.c`_.

Good practices
--------------

It is recommended to set access rights to file hierarchy leaves as much as
possible.  For instance, it is better to be able to have ``~/doc/`` as a
read-only hierarchy and ``~/tmp/`` as a read-write hierarchy, compared to
``~/`` as a read-only hierarchy and ``~/tmp/`` as a read-write hierarchy.
Following this good practice leads to self-sufficient hierarchies that do not
depend on their location (i.e. parent directories).  This is particularly
relevant when we want to allow linking or renaming.  Indeed, having consistent
access rights per directory enables changing the location of such directories
without relying on the destination directory access rights (except those that
are required for this operation, see ``LANDLOCK_ACCESS_FS_REFER``
documentation).

Having self-sufficient hierarchies also helps to tighten the required access
rights to the minimal set of data.  This also helps avoid sinkhole directories,
i.e. directories where data can be linked to but not linked from.  However,
this depends on data organization, which might not be controlled by developers.
In this case, granting read-write access to ``~/tmp/``, instead of write-only
access, would potentially allow moving ``~/tmp/`` to a non-readable directory
and still keep the ability to list the content of ``~/tmp/``.

Layers of file path access rights
---------------------------------

Each time a thread enforces a ruleset on itself, it updates its Landlock domain
with a new layer of policy.  This complementary policy is stacked with any
other rulesets potentially already restricting this thread.  A sandboxed thread
can then safely add more constraints to itself with a new enforced ruleset.

One policy layer grants access to a file path if at least one of its rules
encountered on the path grants the access.  A sandboxed thread can only access
a file path if all its enforced policy layers grant the access as well as all
the other system access controls (e.g. filesystem DAC, other LSM policies,
etc.).

Bind mounts and OverlayFS
-------------------------

Landlock enables restricting access to file hierarchies, which means that these
access rights can be propagated with bind mounts (cf.
Documentation/filesystems/sharedsubtree.rst) but not with
Documentation/filesystems/overlayfs.rst.

A bind mount mirrors a source file hierarchy to a destination.  The destination
hierarchy is then composed of the exact same files, on which Landlock rules can
be tied, either via the source or the destination path.  These rules restrict
access when they are encountered on a path, which means that they can restrict
access to multiple file hierarchies at the same time, whether these hierarchies
are the result of bind mounts or not.

An OverlayFS mount point consists of upper and lower layers.  These layers are
combined in a merge directory, and that merged directory becomes available at
the mount point.  This merge hierarchy may include files from the upper and
lower layers, but modifications performed on the merge hierarchy only reflect
on the upper layer.  From a Landlock policy point of view, all OverlayFS layers
and merge hierarchies are standalone and each contains their own set of files
and directories, which is different from bind mounts.  A policy restricting an
OverlayFS layer will not restrict the resulted merged hierarchy, and vice versa.
Landlock users should then only think about file hierarchies they want to allow
access to, regardless of the underlying filesystem.

Inheritance
-----------

Every new thread resulting from a :manpage:`clone(2)` inherits Landlock domain
restrictions from its parent.  This is similar to seccomp inheritance (cf.
Documentation/userspace-api/seccomp_filter.rst) or any other LSM dealing with
task's :manpage:`credentials(7)`.  For instance, one process's thread may apply
Landlock rules to itself, but they will not be automatically applied to other
sibling threads (unlike POSIX thread credential changes, cf.
:manpage:`nptl(7)`).

When a thread sandboxes itself, we have the guarantee that the related security
policy will stay enforced on all this thread's descendants.  This allows
creating standalone and modular security policies per application, which will
automatically be composed between themselves according to their runtime parent
policies.

Ptrace restrictions
-------------------

A sandboxed process has less privileges than a non-sandboxed process and must
then be subject to additional restrictions when manipulating another process.
To be allowed to use :manpage:`ptrace(2)` and related syscalls on a target
process, a sandboxed process should have a superset of the target process's
access rights, which means the tracee must be in a sub-domain of the tracer.

IPC scoping
-----------

Similar to the implicit `Ptrace restrictions`_, we may want to further restrict
interactions between sandboxes.  Therefore, at ruleset creation time, each
Landlock domain can restrict the scope for certain operations, so that these
operations can only reach out to processes within the same Landlock domain or in
a nested Landlock domain (the "scope").

The operations which can be scoped are:

``LANDLOCK_SCOPE_SIGNAL``
    This limits the sending of signals to target processes which run within the
    same or a nested Landlock domain.

``LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET``
    This limits the set of abstract :manpage:`unix(7)` sockets to which we can
    :manpage:`connect(2)` to socket addresses which were created by a process in
    the same or a nested Landlock domain.

    A :manpage:`sendto(2)` on a non-connected datagram socket is treated as if
    it were doing an implicit :manpage:`connect(2)` and will be blocked if the
    remote end does not stem from the same or a nested Landlock domain.

    A :manpage:`sendto(2)` on a socket which was previously connected will not
    be restricted.  This works for both datagram and stream sockets.

Scoping does not support exceptions via :manpage:`landlock_add_rule(2)`.  If an
operation is scoped within a domain, no rules can be added to allow access to
resources or processes outside of the scope.

Capability and namespace restrictions
-------------------------------------

``handled_permissions`` declares per-category permissions: each permission
selects which members of a kernel-defined category (CAP_* capabilities,
CLONE_NEW* namespace types) the process may use.  Unlike per-object access
rights (``handled_access_*``) or cross-domain scopes (``scoped``), per-category
permissions constrain the sandboxed process's own use of these enums; members
not allowed by a rule are denied by default.

``LANDLOCK_PERMISSION_NAMESPACE_USE`` restricts which namespace types a
process may create or reassociate with.  It covers creation even when the
caller does not join the new namespace, but does not restrict opening an
existing namespace.  Enforcing this permission does not revoke existing
namespace membership.

``LANDLOCK_PERMISSION_CAPABILITY_USE`` gates the exercise of capabilities
after the domain is enforced, regardless
of how the capability was obtained (inherited credentials, ``CLONE_NEWUSER``
grant, ``setuid``/file-cap-bearing :manpage:`execve(2)`, etc.).

Together, the namespace and capability permissions limit reachable kernel code
by restricting namespace creation and reassociation separately from capability
exercise.  An operation must be allowed by every handled permission that
applies to it.  For example, when both of these permissions are handled,
:manpage:`unshare(2)` with ``CLONE_NEWNET`` requires rules allowing both
``CLONE_NEWNET`` and ``CAP_SYS_ADMIN``.

``LANDLOCK_PERMISSION_CAPABILITY_USE`` complements :manpage:`prctl(2)`
``PR_SET_NO_NEW_PRIVS`` but does not replace it.  ``PR_SET_NO_NEW_PRIVS``
prevents privilege *acquisition* via :manpage:`execve(2)` (setuid, file
capability xattrs, privilege-elevating LSM transitions) and is a prerequisite
for unprivileged Landlock self-sandboxing.
``LANDLOCK_PERMISSION_CAPABILITY_USE`` restricts *exercise* of capabilities the
process already holds, including those
gained via ``CLONE_NEWUSER`` which ``PR_SET_NO_NEW_PRIVS`` does not block.
Sandboxes typically set both.

Rules are added with ``LANDLOCK_RULE_CAPABILITY`` and &struct
landlock_capability_attr (each rule lists ``CAP_*`` values to allow), and with
``LANDLOCK_RULE_NAMESPACE`` and &struct landlock_namespace_attr (each rule
lists ``CLONE_NEW*`` flags to allow).  Landlock is purely restrictive: it can
only deny what the traditional check would have allowed, never grant additional
privileges.

Denials of specific capabilities or namespace types can be excluded from audit
logging per rule, by listing them in the ``quiet_capabilities`` or
``quiet_namespace_types`` field of the rule (independently of the allowed
members).  Quieting requires the permission to be handled, is member-granular,
and only suppresses the audit record of a denial attributed to the rule's own
layer; it never changes the denial itself or suppresses its trace event, which
reports ``logged=0``.  Sandboxes should quiet only specific members known to be
requested but expected to be denied (for example for compatibility with older
callers), never a blanket set: a blanket set follows the running kernel's known
members and would hide surprising or future denials from audit.

Rule bodies silently accept values unknown to the current kernel (capabilities
above ``CAP_LAST_CAP``, unrecognised ``CLONE_NEW*`` bits): they have no runtime
effect, so a rule compiled against future kernel headers loads without error on
older kernels.  Future kernels gain new members denied by default until a rule
explicitly allows them.

Examples of covered namespace creation and reassociation operations include:

* :manpage:`unshare(2)` with ``CLONE_NEW*``: creates namespaces for the caller.
* :manpage:`clone(2)` (or :manpage:`clone3(2)`) with ``CLONE_NEW*``: creates
  namespaces for the child.
* :manpage:`setns(2)`: requests reassociation with one or more existing
  namespaces.
* :manpage:`open_tree(2)` with ``OPEN_TREE_NAMESPACE``: the caller obtains a
  file descriptor referring to a newly-created mount namespace.
* :manpage:`open_tree(2)` with ``OPEN_TREE_CLONE``: the caller obtains a file
  descriptor for a detached mount in a new anonymous mount namespace.
* :manpage:`fsmount(2)` with ``FSMOUNT_NAMESPACE``: the caller obtains a file
  descriptor referring to a newly-created mount namespace.
* :manpage:`fsmount(2)` (default): the caller obtains a file descriptor
  for a detached mount in a new anonymous mount namespace.

Anonymous mount namespaces (created by ``open_tree(OPEN_TREE_CLONE)`` and the
default :manpage:`fsmount(2)`) are intentionally covered by the bit even though
the calling process does not become a member of them.  Without this coverage, a
sandboxed process could combine ``open_tree(OPEN_TREE_CLONE)`` with
:manpage:`move_mount(2)` to graft mounts from a freshly-allocated mount
namespace into its current namespace, bypassing a ``CLONE_NEWNS`` restriction
(these mount operations require ``CAP_SYS_ADMIN``, which a sandboxed process
typically obtains by first creating a user namespace).

In practice, unprivileged processes first create a user namespace (which
requires no capability and grants all capabilities within it), then use those
capabilities to create other namespace types.  All non-user namespace types
require ``CAP_SYS_ADMIN`` for both creation and :manpage:`setns(2)` entry; mount
namespace entry additionally requires ``CAP_SYS_CHROOT``.  For
:manpage:`setns(2)`, capabilities are checked relative to the target namespace,
so a process in an ancestor user namespace naturally satisfies them; this
includes joining user namespaces, which requires ``CAP_SYS_ADMIN``.  When
``LANDLOCK_PERMISSION_CAPABILITY_USE`` is also handled, each of these
capabilities must be explicitly allowed by a rule.

Creating a non-user namespace always requires ``CAP_SYS_ADMIN``, and
``LANDLOCK_PERMISSION_CAPABILITY_USE`` (when handled) gates that check
regardless of which user namespace it targets.  This is true whether the
namespace is created
on its own, combined with ``CLONE_NEWUSER`` in a single :manpage:`unshare(2)`
call, or in a separate :manpage:`unshare(2)` call after a user namespace: in
all cases the kernel checks ``CAP_SYS_ADMIN`` against the owning user
namespace, and Landlock denies it unless a rule allows
``CAP_SYS_ADMIN``.  Combining ``CLONE_NEWUSER`` with another ``CLONE_NEW*``
flag therefore does not avoid the capability check; only user namespace
creation itself needs no capability rule.

When creating child user namespaces, it is recommended to also create a
dedicated Landlock domain with restrictions relevant to each namespace context.

Note that ``LANDLOCK_PERMISSION_CAPABILITY_USE`` restricts the *use* of
capabilities, not their presence in the process's credential.  Capability sets
can change
after a domain is enforced through user namespace entry or :manpage:`capset(2)`;
privileged sandboxes that did not set ``PR_SET_NO_NEW_PRIVS`` may also gain
capabilities through :manpage:`execve(2)` of binaries with file capabilities.
In all cases, :manpage:`capget(2)` will report the credential's capability sets,
but any denied capability will fail when exercised.  Do not rely
on :manpage:`capget(2)` to determine whether the policy permits a given
capability.

Truncating files
----------------

The operations covered by ``LANDLOCK_ACCESS_FS_WRITE_FILE`` and
``LANDLOCK_ACCESS_FS_TRUNCATE`` both change the contents of a file and sometimes
overlap in non-intuitive ways.  It is strongly recommended to always specify
both of these together (either granting both, or granting none).

A particularly surprising example is :manpage:`creat(2)`.  The name suggests
that this system call requires the rights to create and write files.  However,
it also requires the truncate right if an existing file under the same name is
already present.

It should also be noted that truncating files does not require the
``LANDLOCK_ACCESS_FS_WRITE_FILE`` right.  Apart from the :manpage:`truncate(2)`
system call, this can also be done through :manpage:`open(2)` with the flags
``O_RDONLY | O_TRUNC``.

At the same time, on some filesystems, :manpage:`fallocate(2)` offers a way to
shorten file contents with ``FALLOC_FL_COLLAPSE_RANGE`` when the file is opened
for writing, sidestepping the ``LANDLOCK_ACCESS_FS_TRUNCATE`` right.

The truncate right is associated with the opened file (see below).

.. _landlock-fd-rights:

Rights associated with file descriptors
---------------------------------------

When opening a file, the availability of the ``LANDLOCK_ACCESS_FS_TRUNCATE`` and
``LANDLOCK_ACCESS_FS_IOCTL_DEV`` rights is associated with the newly created
file descriptor and will be used for subsequent truncation and ioctl attempts
using :manpage:`ftruncate(2)` and :manpage:`ioctl(2)`.  The behavior is similar
to opening a file for reading or writing, where permissions are checked during
:manpage:`open(2)`, but not during the subsequent :manpage:`read(2)` and
:manpage:`write(2)` calls.

As a consequence, it is possible that a process has multiple open file
descriptors referring to the same file, but Landlock enforces different things
when operating with these file descriptors.  This can happen when a Landlock
ruleset gets enforced and the process keeps file descriptors which were opened
both before and after the enforcement.  It is also possible to pass such file
descriptors between processes, keeping their Landlock properties, even when some
of the involved processes do not have an enforced Landlock ruleset.

.. _landlock-io-uring-credentials:

Sharing io_uring rings
----------------------

A thread that can submit work to an :manpage:`io_uring(7)` ring may be able to
use credentials already saved on that ring.  This can let it perform new
operations that its own Landlock domain would deny, without changing that
domain.  Do not share a ring with threads (or processes) that should not be
able to use those credentials.

``IORING_REGISTER_PERSONALITY`` saves the registering thread's
credentials as a personality on the ring.  Threads submitting to the
ring can select a registered personality in the submission queue entry.

With ``IORING_SETUP_SQPOLL``, the polling thread uses the credentials
saved at ring creation when submitting requests, even if no personality
is selected.

Enforce the intended policy before creating an SQPOLL ring or registering a
personality, so it applies to the thread whose credentials are saved.  Later
restrictions do not update the saved credentials.

For deliberate delegation, a sandboxed thread can let another thread open a
file on its behalf using a registered personality.  Applicable Landlock
checks on that open use the domain saved at registration.

Compatibility
=============

Backward and forward compatibility
----------------------------------

Landlock is designed to be compatible with past and future versions of the
kernel.  This is achieved thanks to the system call attributes and the
associated bitflags, particularly the ruleset's ``handled_access_fs``.  Making
handled access rights explicit enables the kernel and user space to have a clear
contract with each other.  This is required to make sure sandboxing will not
get stricter with a system update, which could break applications.

Because we may not know which kernel version an application will be executed
on, it is safer to follow a best-effort security approach.  Indeed, we
should try to protect users as much as possible whatever the kernel they are
using.  Use strict enforcement only when specific restrictions must be in place
before proceeding.

Developers can subscribe to the `Landlock mailing list
<https://subspace.kernel.org/lists.linux.dev.html>`_ to knowingly update and
test their applications with the latest available features.

.. _landlock_abi_versions:

Landlock ABI versions
---------------------

The Landlock ABI version can be read with the sys_landlock_create_ruleset()
system call:

.. code-block:: c

    int abi;

    abi = landlock_create_ruleset(NULL, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 0) {
        switch (errno) {
        case ENOSYS:
            printf("Landlock is not supported by the current kernel.\n");
            break;
        case EOPNOTSUPP:
            printf("Landlock is currently disabled.\n");
            break;
        }
        return 0;
    }
    if (abi >= 2) {
        printf("Landlock supports LANDLOCK_ACCESS_FS_REFER.\n");
    }

All Landlock kernel interfaces are supported by the first ABI version unless
explicitly noted in their documentation.

Landlock errata
---------------

In addition to ABI versions, Landlock provides an errata mechanism to track
fixes for issues that may affect backwards compatibility or require userspace
awareness.  The errata bitmask can be queried using:

.. code-block:: c

    int errata;

    errata = landlock_create_ruleset(NULL, 0, LANDLOCK_CREATE_RULESET_ERRATA);
    if (errata < 0) {
        /* Landlock not available or disabled */
        return 0;
    }

The returned value is a bitmask where each bit represents a specific erratum.
If bit N is set (``errata & (1 << (N - 1))``), then erratum N has been fixed
in the running kernel.

.. warning::

   **Most applications should NOT check errata.** In 99.9% of cases, checking
   errata is unnecessary, increases code complexity, and can potentially
   decrease protection if misused.  For example, disabling the sandbox when an
   erratum is not fixed could leave the system less secure than using
   Landlock's best-effort protection.  When in doubt, ignore errata.

.. kernel-doc:: security/landlock/errata/abi-4.h
    :doc: erratum_1

.. kernel-doc:: security/landlock/errata/abi-6.h
    :doc: erratum_2

.. kernel-doc:: security/landlock/errata/abi-1.h
    :doc: erratum_3

.. kernel-doc:: security/landlock/errata/abi-1.h
    :doc: erratum_4

.. kernel-doc:: security/landlock/errata/abi-4.h
    :doc: erratum_5

How to check for errata
~~~~~~~~~~~~~~~~~~~~~~~

If you determine that your application needs to check for specific errata,
use this pattern:

.. code-block:: c

    int errata = landlock_create_ruleset(NULL, 0, LANDLOCK_CREATE_RULESET_ERRATA);
    if (errata >= 0) {
        /* Check for specific erratum (1-indexed) */
        if (errata & (1 << (erratum_number - 1))) {
            /* Erratum N is fixed in this kernel */
        } else {
            /* Erratum N is NOT fixed - consider implications for your use case */
        }
    }

**Important:** Only check errata if your application specifically relies on
behavior that changed due to the fix.  The fixes generally make Landlock less
restrictive or more correct, not more restrictive.

Kernel interface
================

Access rights
-------------

.. kernel-doc:: include/uapi/linux/landlock.h
    :identifiers: fs_access net_access scope permission

Creating a new ruleset
----------------------

.. kernel-doc:: security/landlock/syscalls.c
    :identifiers: sys_landlock_create_ruleset

.. kernel-doc:: include/uapi/linux/landlock.h
    :identifiers: landlock_ruleset_attr

Extending a ruleset
-------------------

.. kernel-doc:: security/landlock/syscalls.c
    :identifiers: sys_landlock_add_rule

.. kernel-doc:: include/uapi/linux/landlock.h
    :identifiers: landlock_rule_type landlock_path_beneath_attr
                  landlock_net_port_attr landlock_capability_attr
                  landlock_namespace_attr

Enforcing a ruleset
-------------------

.. kernel-doc:: security/landlock/syscalls.c
    :identifiers: sys_landlock_restrict_self

Current limitations
===================

Filesystem topology modification
--------------------------------

Threads sandboxed with filesystem restrictions cannot modify filesystem
topology, whether via :manpage:`mount(2)` or :manpage:`pivot_root(2)`.
However, :manpage:`chroot(2)` calls are not denied.

Special filesystems
-------------------

Access to regular files and directories can be restricted by Landlock,
according to the handled accesses of a ruleset.  However, files that do not
come from a user-visible filesystem (e.g. pipe, socket), but can still be
accessed through ``/proc/<pid>/fd/*``, cannot currently be explicitly
restricted.  Likewise, some special kernel filesystems such as nsfs, which can
be accessed through ``/proc/<pid>/ns/*``, cannot currently be explicitly
restricted.  However, thanks to the `ptrace restrictions`_, access to such
sensitive ``/proc`` files are automatically restricted according to domain
hierarchies.  Future Landlock evolutions could still enable to explicitly
restrict such paths with dedicated ruleset flags.

Ruleset layers
--------------

There is a limit of 16 layers of stacked rulesets.  This can be an issue for a
task willing to enforce a new ruleset in complement to its 16 inherited
rulesets.  Once this limit is reached, sys_landlock_restrict_self() returns
E2BIG.  It is then strongly suggested to carefully build rulesets once in the
life of a thread, especially for applications able to launch other applications
that may also want to sandbox themselves (e.g. shells, container managers,
etc.).

Memory usage
------------

Kernel memory allocated to create rulesets is accounted and can be restricted
by the Documentation/admin-guide/cgroup-v1/memory.rst.

IOCTL support
-------------

The ``LANDLOCK_ACCESS_FS_IOCTL_DEV`` right restricts the use of
:manpage:`ioctl(2)`, but it only applies to *newly opened* device files.  This
means specifically that pre-existing file descriptors like stdin, stdout and
stderr are unaffected.

Users should be aware that TTY devices have traditionally permitted to control
other processes on the same TTY through the ``TIOCSTI`` and ``TIOCLINUX`` IOCTL
commands.  Both of these require ``CAP_SYS_ADMIN`` on modern Linux systems, but
the behavior is configurable for ``TIOCSTI``.

On older systems, it is therefore recommended to close inherited TTY file
descriptors, or to reopen them from ``/proc/self/fd/*`` without the
``LANDLOCK_ACCESS_FS_IOCTL_DEV`` right, if possible.

Landlock's IOCTL support is coarse-grained at the moment, but may become more
fine-grained in the future.  Until then, users are advised to establish the
guarantees that they need through the file hierarchy, by only allowing the
``LANDLOCK_ACCESS_FS_IOCTL_DEV`` right on files where it is really required.

Previous limitations
====================

File renaming and linking (ABI < 2)
-----------------------------------

Because Landlock targets unprivileged access controls, it needs to properly
handle composition of rules.  Such property also implies rules nesting.
Properly handling multiple layers of rulesets, each one of them able to
restrict access to files, also implies inheritance of the ruleset restrictions
from a parent to its hierarchy.  Because files are identified and restricted by
their hierarchy, moving or linking a file from one directory to another implies
propagation of the hierarchy constraints, or restriction of these actions
according to the potentially lost constraints.  To protect against privilege
escalations through renaming or linking, and for the sake of simplicity,
Landlock previously limited linking and renaming to the same directory.
Starting with the Landlock ABI version 2, it is now possible to securely
control renaming and linking thanks to the new ``LANDLOCK_ACCESS_FS_REFER``
access right.

File truncation (ABI < 3)
-------------------------

File truncation could not be denied before the third Landlock ABI, so it is
always allowed when using a kernel that only supports the first or second ABI.

Starting with the Landlock ABI version 3, it is now possible to securely control
truncation thanks to the new ``LANDLOCK_ACCESS_FS_TRUNCATE`` access right.

TCP bind and connect (ABI < 4)
------------------------------

Starting with the Landlock ABI version 4, it is now possible to restrict TCP
bind and connect actions to only a set of allowed ports thanks to the new
``LANDLOCK_ACCESS_NET_BIND_TCP`` and ``LANDLOCK_ACCESS_NET_CONNECT_TCP``
access rights.

Device IOCTL (ABI < 5)
----------------------

IOCTL operations could not be denied before the fifth Landlock ABI, so
:manpage:`ioctl(2)` is always allowed when using a kernel that only supports an
earlier ABI.

Starting with the Landlock ABI version 5, it is possible to restrict the use of
:manpage:`ioctl(2)` on character and block devices using the new
``LANDLOCK_ACCESS_FS_IOCTL_DEV`` right.

Abstract UNIX socket (ABI < 6)
------------------------------

Starting with the Landlock ABI version 6, it is possible to restrict
connections to an abstract :manpage:`unix(7)` socket by setting
``LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET`` to the ``scoped`` ruleset attribute.

Signal (ABI < 6)
----------------

Starting with the Landlock ABI version 6, it is possible to restrict
:manpage:`signal(7)` sending by setting ``LANDLOCK_SCOPE_SIGNAL`` to the
``scoped`` ruleset attribute.

.. _landlock_log_flags:

Logging (ABI < 7)
-----------------

Starting with the Landlock ABI version 7, it is possible to control logging of
Landlock audit events with the ``LANDLOCK_RESTRICT_SELF_LOG_SAME_EXEC_OFF``,
``LANDLOCK_RESTRICT_SELF_LOG_NEW_EXEC_ON``, and
``LANDLOCK_RESTRICT_SELF_LOG_SUBDOMAINS_OFF`` flags passed to
sys_landlock_restrict_self().  These flags control audit record generation.
Landlock tracepoints are not affected by these flags and always fire when
enabled, providing an alternative observability channel for debugging and
monitoring.  See Documentation/admin-guide/LSM/landlock.rst for more
details on audit and tracepoints, and
Documentation/trace/events-landlock.rst for the complete trace event
reference.

Thread synchronization (ABI < 8)
--------------------------------

Starting with the Landlock ABI version 8, it is now possible to
enforce Landlock rulesets across all threads of the calling process
using the ``LANDLOCK_RESTRICT_SELF_TSYNC`` flag passed to
sys_landlock_restrict_self().

Pathname UNIX sockets (ABI < 9)
-------------------------------

Starting with the Landlock ABI version 9, it is possible to restrict
connections to pathname UNIX domain sockets (:manpage:`unix(7)`) using
the new ``LANDLOCK_ACCESS_FS_RESOLVE_UNIX`` right.

UDP bind, connect and send* (ABI < 10)
--------------------------------------

Starting with the Landlock ABI version 10, it is possible to restrict
setting the local port of UDP sockets with the
``LANDLOCK_ACCESS_NET_BIND_UDP`` right. This includes restricting the
ability to trigger autobind of an ephemeral port by the kernel by e.g.
sending a first datagram or setting the remote peer of a socket.
The ``LANDLOCK_ACCESS_NET_CONNECT_SEND_UDP`` right controls setting the
remote port of UDP sockets (via :manpage:`connect(2)`), and sending
datagrams to an explicit remote port (ignoring any destination set on
UDP sockets, via e.g. :manpage:`sendto(2)`).

Quiet rule flag (ABI < 10)
--------------------------

Starting with the Landlock ABI version 10, it is possible to selectively
suppress logs for specific denied accesses on a per-object basis with
the ``LANDLOCK_ADD_RULE_QUIET`` flag of sys_landlock_add_rule(), in
combination with the ``quiet_access_fs`` and ``quiet_access_net`` fields
of struct landlock_ruleset_attr.  It is also now possible to suppress
logs for scope accesses via the ``quiet_scoped`` field of struct
landlock_ruleset_attr.  The object is marked as quiet within a ruleset
when at least one sys_landlock_add_rule() call is made for it with the
``LANDLOCK_ADD_RULE_QUIET`` flag, additional add-rule calls for the same
object without this flag do not clear it.

no_new_privs flag (ABI < 11)
----------------------------

Starting with the Landlock ABI version 11, sys_landlock_restrict_self()
accepts the ``LANDLOCK_RESTRICT_SELF_NO_NEW_PRIVS`` flag, which sets the
no_new_privs attribute of the calling thread only once the enforcement of
the ruleset succeeded: no_new_privs is set if and only if the call
succeeds.  This removes the need for a prior :manpage:`prctl(2)`
``PR_SET_NO_NEW_PRIVS`` call (or ``CAP_SYS_ADMIN`` use).  When combined
with ``LANDLOCK_RESTRICT_SELF_TSYNC``, no_new_privs is set on all threads
of the process.  As explained in the tutorial above, leaving no_new_privs
unset is risky even when Landlock does not require it.

Capability (ABI < 12)
---------------------

Starting with the Landlock ABI version 12, it is possible to restrict
:manpage:`capabilities(7)` with the new ``LANDLOCK_PERMISSION_CAPABILITY_USE``
permission flag and ``LANDLOCK_RULE_CAPABILITY`` rule type.

Namespace (ABI < 12)
--------------------

Starting with the Landlock ABI version 12, the
``LANDLOCK_PERMISSION_NAMESPACE_USE`` permission flag and
``LANDLOCK_RULE_NAMESPACE`` rule type restrict namespace creation and
reassociation (:manpage:`setns(2)`) by namespace type (see
:manpage:`namespaces(7)`).  Creation is covered even when it returns a file
descriptor without reassociating the caller.

.. _kernel_support:

Kernel support
==============

Build time configuration
------------------------

Landlock was first introduced in Linux 5.13 but it must be configured at build
time with ``CONFIG_SECURITY_LANDLOCK=y``.  Landlock must also be enabled at boot
time like other security modules.  The list of security modules enabled by
default is set with ``CONFIG_LSM``.  The kernel configuration should then
contain ``CONFIG_LSM=landlock,[...]`` with ``[...]``  as the list of other
potentially useful security modules for the running system (see the
``CONFIG_LSM`` help).

Boot time configuration
-----------------------

If the running kernel does not have ``landlock`` in ``CONFIG_LSM``, then we can
enable Landlock by adding ``lsm=landlock,[...]`` to
Documentation/admin-guide/kernel-parameters.rst in the boot loader
configuration.

For example, if the current built-in configuration is:

.. code-block:: console

    $ zgrep -h "^CONFIG_LSM=" "/boot/config-$(uname -r)" /proc/config.gz 2>/dev/null
    CONFIG_LSM="lockdown,yama,integrity,apparmor"

...and if the cmdline doesn't contain ``landlock`` either:

.. code-block:: console

    $ sed -n 's/.*\(\<lsm=\S\+\).*/\1/p' /proc/cmdline
    lsm=lockdown,yama,integrity,apparmor

...we should configure the boot loader to set a cmdline extending the ``lsm``
list with the ``landlock,`` prefix::

  lsm=landlock,lockdown,yama,integrity,apparmor

After a reboot, we can check that Landlock is up and running by looking at
kernel logs:

.. code-block:: console

    # dmesg | grep landlock || journalctl -kb -g landlock
    [    0.000000] Command line: [...] lsm=landlock,lockdown,yama,integrity,apparmor
    [    0.000000] Kernel command line: [...] lsm=landlock,lockdown,yama,integrity,apparmor
    [    0.000000] LSM: initializing lsm=lockdown,capability,landlock,yama,integrity,apparmor
    [    0.000000] landlock: Up and running.

The kernel may be configured at build time to always load the ``lockdown`` and
``capability`` LSMs.  In that case, these LSMs will appear at the beginning of
the ``LSM: initializing`` log line as well, even if they are not configured in
the boot loader.

Network support
---------------

To be able to explicitly allow TCP or UDP operations (e.g., adding a network rule with
``LANDLOCK_ACCESS_NET_BIND_TCP``), the kernel must support the TCP/IP protocol suite
(``CONFIG_INET=y``).  Otherwise, sys_landlock_add_rule() returns an
``EAFNOSUPPORT`` error, which can safely be ignored because this kind of TCP or UDP
operation is already not possible.

Questions and answers
=====================

What about user space sandbox managers?
---------------------------------------

Using user space processes to enforce restrictions on kernel resources can lead
to race conditions or inconsistent evaluations (i.e. `Incorrect mirroring of
the OS code and state
<https://www.ndss-symposium.org/ndss2003/traps-and-pitfalls-practical-problems-system-call-interposition-based-security-tools/>`_).

What about namespaces and containers?
-------------------------------------

Namespaces can help create sandboxes but they are not designed for
access-control and then miss useful features for such use case (e.g. no
fine-grained restrictions).  Moreover, their complexity can lead to security
issues, especially when untrusted processes can manipulate them (cf.
`Controlling access to user namespaces <https://lwn.net/Articles/673597/>`_).

How to disable Landlock audit records?
--------------------------------------

You might want to put in place filters as explained here:
Documentation/admin-guide/LSM/landlock.rst

Additional documentation
========================

* Documentation/admin-guide/LSM/landlock.rst
* Documentation/trace/events-landlock.rst
* Documentation/security/landlock.rst
* https://landlock.io

.. Links
.. _samples/landlock/sandboxer.c:
   https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/samples/landlock/sandboxer.c
