#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0

"""
AF_XDP tests over veth or a NIC.

Each case runs two xskxceiver processes, an endpoint on the local interface
and one on the remote interface. They build the frames that they send each
other themselves, and send them to the MAC address of their next hop to the
other. The remote endpoint always runs in SKB mode and does not busy poll,
so the remote needs no zero-copy support. The local endpoint listens on a
TCP control port, which the remote endpoint connects to over the tested
link, and the XDP programs of both pass all but the test flow to the stack.
"xskxceiver -l" lists the cases, each with the roles that it tests on a NIC,
if any. test_xsk_busy_poll runs each case again with the local endpoint
busy polling.

Without NETIF, the interfaces are a veth pair with the remote end in a
network namespace of its own. Each case runs with the local endpoint
receiving in SKB and in DRV mode, e.g. test_xsk.drv_SEND_RECEIVE. The cases
in VETH_XFAIL cannot pass over veth and are expected failures without being
run. Only the initial network namespace has the net.core.max_skb_frags
sysctl, so the remote endpoint assumes the default of 17. The cases in
TAILROOM_CASES size the UMEM tailroom of each endpoint by its own value, so
they are expected failures if the sysctl is not 17.

With NETIF, the local endpoint runs in zero-copy mode once in each role that
a case lists, e.g. test_xsk.rx_SEND_RECEIVE. It binds to the last queue of
NETIF, which each case takes out of RSS, as a TX endpoint in zero-copy mode
fills no RX buffers, so its queue drops what it receives. ntuple rules steer
the test flow to the queue of the receiving endpoint, and the control
connection away from the queue of the local one. If either host rejects
them for IPv6, the case runs over IPv4. NETIF thus needs RSS, and both hosts
ntuple filters. The cases in RING_SIZES set the rings that they test with
ethtool -G.

The UNALIGNED cases need 32 huge pages of 2 MiB on both hosts, and are
expected failures without them.
"""

import re
import shlex
import socket
import time
from dataclasses import dataclass

from lib.py import (CmdExitFailure, EthtoolFamily, KsftFailEx,
                    KsftNamedVariant, KsftSkipEx, KsftXfailEx, NetdevFamily,
                    NetDrvEpEnv, NlError, bkg, cmd, ctl_file_write, defer,
                    ethtool, ip, ksft_disruptive, ksft_eq, ksft_exit, ksft_pr,
                    ksft_run, ksft_variants, rand_port, set_ethtool_feat)

# cmd() and bkg() stop waiting for an endpoint that hangs but leave it
# running, as killing ssh does on the remote, and bkg() waits for the local
# endpoint to listen without a time limit, so timeout(1) ends each endpoint.
VETH_CASE_TIMEOUT = 20
NIC_CASE_TIMEOUT = 120
SKIP_CODE = 4
# Traffic and link timeout of the endpoints. veth takes the xskxceiver
# default, and a NIC can take seconds to bring its link back after an MTU,
# XDP or ntuple-filters change.
VETH_XSK_TIMEOUT = 3
NIC_XSK_TIMEOUT = 20
# The TX ring of the sender and the RX ring of the receiver that a case
# needs at a given size, 64 being the default batch size of xskxceiver.
RING_SIZES = {
    "HW_SW_MIN_RING_SIZE": {"tx": 64},
    "HW_SW_MAX_RING_SIZE": {"tx": "max", "rx": "max"},
}
RING_BUSY_TIMEOUT = 5
NR_HUGEPAGES = 32
# xskxceiver maps the UMEMs of the UNALIGNED cases with MAP_HUGE_2MB.
HUGEPAGES = "/sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages"
MAX_SKB_FRAGS = "/proc/sys/net/core/max_skb_frags"
# What xskxceiver takes when it cannot read MAX_SKB_FRAGS.
DEFAULT_SKB_FRAGS = 17
# The ip link option that detaches the XDP program of an endpoint mode.
XDP_OFF = {"skb": "xdpgeneric off", "drv": "xdpdrv off", "zc": "xdpdrv off"}
# Why a case cannot pass over veth, by the mode, None for any, and the name.
VETH_XFAIL = {
    # Generic XDP leaves no room to grow the tail, so the RX endpoint skips.
    ("skb", "XDP_ADJUST_TAIL_GROW"): "generic XDP has no tailroom",
    ("skb", "XDP_ADJUST_TAIL_GROW_MULTI_BUFF"): "generic XDP has no tailroom",
    # veth copies each frame into a page_pool fragment that leaves no room
    # to grow the small frames of the case unless it is the last one of its
    # page, so the XDP program drops most frames.
    ("drv", "XDP_ADJUST_TAIL_GROW"): "veth frames have no tailroom",
    # veth registers its XDP RX queues without a frag size, so
    # bpf_xdp_adjust_tail() cannot grow a frag and the RX endpoint skips.
    ("drv", "XDP_ADJUST_TAIL_GROW_MULTI_BUFF"): "veth cannot grow frags",
    # bpf_xdp_adjust_tail() frees a frag that it trims off as the memory type
    # of the XDP RX queue, which veth and generic XDP leave at
    # MEM_TYPE_PAGE_SHARED for frames they copy into page_pool pages, so
    # page_frag_free() frees a page that its pool still owns. The endpoints
    # pass regardless, so running the case would only harm the kernel.
    (None, "XDP_ADJUST_TAIL_SHRINK_MULTI_BUFF"): "trimmed frags leak",
    (None, "HW_SW_MIN_RING_SIZE"): "veth has no HW rings",
    (None, "HW_SW_MAX_RING_SIZE"): "veth has no HW rings",
}
# Cases not in VETH_XFAIL that size the UMEM tailroom by
# net.core.max_skb_frags.
TAILROOM_CASES = ("STAT_RX_DROPPED",)


@dataclass
class Case:
    """The mode and direction of the local endpoint in a case, which
    xskxceiver -t takes as test_id."""
    mode: str
    direction: str
    test_id: int
    name: str


def _get_cases(cfg):
    """
    Each test case from xskxceiver -l comes out in a form below, with the
    roles that it tests on hardware, if any:
    0: SEND_RECEIVE rx tx
    9: POLL_RX rx
    33: BIDIRECTIONAL
    """
    ret = []
    out = cmd([str(cfg.bin_local), "-l"]).stdout
    cases = re.findall(r"^(\d+): (\w+)((?: rx| tx)*)$", out, re.MULTILINE)
    if cfg.sw_drv:
        for mode in ("skb", "drv"):
            for test_id, name, _ in cases:
                case = Case(mode, "rx", int(test_id), name)
                ret.append(KsftNamedVariant(f"{mode}_{name}", case))
        return ret

    for test_id, name, roles in cases:
        for direction in roles.split():
            case = Case("zc", direction, int(test_id), name)
            ret.append(KsftNamedVariant(f"{direction}_{name}", case))
    return ret


def _reserve_hugepages(host=None):
    """Raise the count of 2 MiB huge pages on host to what the UNALIGNED
    cases need until the case ends. A host without the pool or the rights
    to resize it has no huge pages for them."""
    try:
        have = int(cmd(f"cat {HUGEPAGES}", host=host).stdout)
        if have >= NR_HUGEPAGES:
            return
        if host:
            # ctl_file_write() only writes local files.
            cmd(f"echo {NR_HUGEPAGES} > {HUGEPAGES}", shell=True, host=host)
            defer(cmd, f"echo {have} > {HUGEPAGES}", shell=True, host=host)
        else:
            ctl_file_write(HUGEPAGES, NR_HUGEPAGES)
        have = int(cmd(f"cat {HUGEPAGES}", host=host).stdout)
    except (CmdExitFailure, OSError) as e:
        raise KsftXfailEx("no huge pages") from e
    if have < NR_HUGEPAGES:
        raise KsftXfailEx("no huge pages")


def _setup_veth(case):
    """Return the frags per packet of the endpoints over veth, or report a
    case that cannot pass over veth as an expected failure without running
    it."""
    try:
        with open(MAX_SKB_FRAGS, encoding="utf-8") as fp:
            max_skb_frags = int(fp.read())
    except OSError:
        max_skb_frags = DEFAULT_SKB_FRAGS

    reason = VETH_XFAIL.get((case.mode, case.name),
                            VETH_XFAIL.get((None, case.name)))
    if not reason and case.name in TAILROOM_CASES and \
       max_skb_frags != DEFAULT_SKB_FRAGS:
        reason = (f"the remote endpoint takes max_skb_frags as "
                  f"{DEFAULT_SKB_FRAGS}, not {max_skb_frags}")
    if reason:
        raise KsftXfailEx(reason)
    # An skb takes a descriptor for its linear part and one per frag.
    return max_skb_frags + 1


def _restore_rss(cfg, indir):
    """Restore the RSS indirection table of the DUT. Reset it first, which
    leaves it to the driver again, and write indir back only if it was not
    the default."""
    req = {"header": {"dev-index": cfg.ifindex}}
    cfg.ethnl.rss_set({**req, "indir": []})
    if cfg.ethnl.rss_get(req).get("indir") != indir:
        cfg.ethnl.rss_set({**req, "indir": indir})


def _add_rule(ifname, rule, host=None):
    """Add an ntuple rule to ifname until the case ends. Return the defer()
    that deletes it, or None if ifname rejects the rule."""
    try:
        res = ethtool(f"-N {ifname} {rule}", host=host)
    except CmdExitFailure:
        return None
    rule_id = re.search(r"ID (\d+)", res.stdout).group(1)
    return defer(ethtool, f"-N {ifname} delete {rule_id}", host=host)


def _steer(cfg, queue, udp_port, ctrl_port):
    """Steer the test flow to the queue of the receiving endpoint on each
    host, and the control connection to queue 0 of the DUT, until the case
    ends. The TCP rule also turns off i40e ATR, which would steer the control
    connection to the queue that it sends on. Fall back to IPv4 if either
    host rejects the rules for IPv6, as ixgbe does."""
    for ipver in ("6", "4"):
        if not (cfg.addr_v[ipver] and cfg.remote_addr_v[ipver]):
            continue
        rules = []
        for ifname, host, flow, port, action in (
                (cfg.ifname, None, "udp", udp_port, queue),
                (cfg.remote_ifname, cfg.remote, "udp", udp_port, 0),
                (cfg.ifname, None, "tcp", ctrl_port, 0)):
            rule = _add_rule(ifname, f"flow-type {flow}{ipver} "
                             f"dst-port {port} action {action}", host)
            if not rule:
                break
            rules.append(rule)
        else:
            cfg.set_ipver(ipver)
            return
        for rule in reversed(rules):
            rule.exec()
    raise KsftSkipEx("the hosts reject the ntuple rules of the test")


def _setup_nic(cfg, udp_port, ctrl_port):
    """Take the last queue with both an RX and a TX ring out of RSS and steer
    the flows of a case until it ends. Return the queue and the frags per
    packet that the DUT takes in zero-copy mode."""
    dev = cfg.netnl.dev_get({"ifindex": cfg.ifindex})
    if "xsk-zerocopy" not in dev["xdp-features"]:
        raise KsftSkipEx(f"{cfg.ifname} does not support AF_XDP zero-copy")

    req = {"header": {"dev-index": cfg.ifindex}}
    try:
        ch = cfg.ethnl.channels_get(req)
        indir = cfg.ethnl.rss_get(req).get("indir")
    except NlError as e:
        raise KsftSkipEx(f"cannot get the channels or RSS of {cfg.ifname}") \
            from e
    queue = ch.get("combined-count", 0) + min(ch.get("rx-count", 0),
                                              ch.get("tx-count", 0)) - 1
    if queue < 1:
        raise KsftSkipEx("Test requires NETIF with at least 2 channels")
    if not indir:
        raise KsftSkipEx(f"{cfg.ifname} has no RSS indirection table")

    # Restore the table last, once ntuple-filters are off again, as turning
    # them on or off can reset the NIC.
    defer(_restore_rss, cfg, indir)
    for ifname, host in ((cfg.ifname, None), (cfg.remote_ifname, cfg.remote)):
        feat = ethtool(f"-k {ifname}", json=True, host=host)[0]
        set_ethtool_feat(ifname, feat, {"ntuple-filters": True}, host=host)
    try:
        ethtool(f"-X {cfg.ifname} equal {queue}")
    except CmdExitFailure as e:
        raise KsftSkipEx(f"{cfg.ifname} cannot take queue {queue} "
                         "out of RSS") from e
    _steer(cfg, queue, udp_port, ctrl_port)
    return queue, dev.get("xdp-zc-max-segs", 1)


def _next_hop_mac(cfg, addr, peer_mac, ifname, host=None):
    """Return the MAC address that host sends packets for addr to: peer_mac
    if addr is on link, else the MAC address of the gateway."""
    route = ip(f"-{cfg.addr_ipver} route get {addr}", json=True,
               host=host)[0]
    gw = route.get("gateway")
    if not gw:
        return peer_mac

    # Resolve the gateway, from ifname as an IPv6 one is likely link-local.
    # The ping only triggers ARP or neighbour discovery, so the gateway
    # may ignore it, and the link may still be down after a NIC reset.
    deadline = time.monotonic() + NIC_XSK_TIMEOUT
    while True:
        cmd(f"ping -c1 -W1 -I{ifname} {gw}", host=host, fail=False)
        # Unlike "neigh get", "neigh show" has JSON output in older iproute2.
        neigh = ip(f"neigh show {gw} dev {ifname}", json=True, host=host)
        if neigh and "lladdr" in neigh[0]:
            return neigh[0]["lladdr"]
        if time.monotonic() > deadline:
            raise KsftFailEx(f"cannot resolve the MAC address of gateway {gw}")
        time.sleep(0.1)


def _set_ring(ifname, ring, size, host=None):
    """Set a ring of ifname with ethtool -G. A driver can refuse that while
    an XSK socket that just closed still holds a queue, as ice does until a
    work item releases the buffer pool of the socket, so retry for a while."""
    deadline = time.monotonic() + RING_BUSY_TIMEOUT
    while True:
        try:
            ethtool(f"-G {ifname} {ring} {size}", host=host)
            return
        except CmdExitFailure as e:
            if "Device or resource busy" not in e.cmd.stderr or \
               time.monotonic() > deadline:
                raise
        time.sleep(0.1)


def _size_rings(cfg, name, direction):
    """Set the rings that case name needs, and restore them after it."""
    for ring, size in RING_SIZES[name].items():
        # The DUT endpoint sends for tx, and receives for rx.
        if ring == direction:
            host, ifname = None, cfg.ifname
        else:
            host, ifname = cfg.remote, cfg.remote_ifname
        try:
            cur = ethtool(f"-g {ifname}", json=True, host=host)[0]
        except CmdExitFailure:
            cur = {}
        if ring not in cur:
            raise KsftSkipEx(f"cannot read the {ring} ring size of {ifname}")
        if size == "max":
            size = cur[f"{ring}-max"]
        if cur[ring] == size:
            continue
        _set_ring(ifname, ring, size, host)
        defer(_set_ring, ifname, ring, cur[ring], host)


def _run(cfg, local_args, remote_args, timeout):
    """Start the local endpoint, and the remote one once the local one
    listens. Log the output of an endpoint that does not pass, and return
    their exit codes."""
    # Wait for each endpoint until timeout(1) has ended it, not just the 20 s
    # that bkg() waits for the local one to exit.
    wait = timeout + 10
    with bkg(local_args, ksft_ready=True, exit_wait=True, fail=False) as local:
        remote = cmd(shlex.join(remote_args), host=cfg.remote, fail=False,
                     timeout=wait)
        local.process(terminate=False, fail=False, timeout=wait)
    for endpoint in (local, remote):
        if endpoint.ret:
            ksft_pr(endpoint)
    return local.ret, remote.ret


def _test(cfg, case, busy_poll):
    # A case that fails to clean up can leave an XDP program behind.
    for ifname, host in ((cfg.ifname, None), (cfg.remote_ifname, cfg.remote)):
        if "xdp" in ip(f"link show dev {ifname}", json=True, host=host)[0]:
            raise KsftSkipEx(f"{ifname} already has an XDP program")
    if "UNALIGNED" in case.name:
        _reserve_hugepages()
        _reserve_hugepages(cfg.remote)

    udp_port = rand_port(socket.SOCK_DGRAM)
    ctrl_port = rand_port()
    if cfg.sw_drv:
        # Both endpoints bind queue 0 of their end of the veth pair.
        timeout, xsk_timeout = VETH_CASE_TIMEOUT, VETH_XSK_TIMEOUT
        queue, max_frags = 0, _setup_veth(case)
    else:
        timeout, xsk_timeout = NIC_CASE_TIMEOUT, NIC_XSK_TIMEOUT
        queue, max_frags = _setup_nic(cfg, udp_port, ctrl_port)

    if busy_poll:
        # So that SO_PREFER_BUSY_POLL of xskxceiver -b keeps the IRQs masked.
        for attr, val in (("napi_defer_hard_irqs", 2),
                          ("gro_flush_timeout", 200000)):
            ctl_file_write(f"/sys/class/net/{cfg.ifname}/{attr}", val)
    if case.name in RING_SIZES:
        _size_rings(cfg, case.name, case.direction)

    # The endpoints detach their XDP programs and restore the MTU, but cannot
    # tell whether the detach worked, and one that gets killed does neither.
    # Defers run in reverse, so the XDP programs, which can cap the MTU, go
    # first.
    defer(ip, f"link set dev {cfg.ifname} mtu {cfg.dev['mtu']}")
    defer(ip, f"link set dev {cfg.remote_ifname} mtu {cfg.remote_dev['mtu']}",
          host=cfg.remote)
    defer(ip, f"link set dev {cfg.ifname} {XDP_OFF[case.mode]}")
    defer(ip, f"link set dev {cfg.remote_ifname} {XDP_OFF['skb']}",
          host=cfg.remote)

    local_dmac = _next_hop_mac(cfg, cfg.remote_addr,
                               cfg.remote_dev["address"], cfg.ifname)
    remote_dmac = _next_hop_mac(cfg, cfg.addr, cfg.dev["address"],
                                cfg.remote_ifname, cfg.remote)

    args = ["-p", cfg.addr,
            "-P", str(ctrl_port),
            "-t", str(case.test_id),
            "--udp-port", str(udp_port),
            "--max-frags", str(max_frags),
            "--timeout", str(xsk_timeout)]
    local = ["timeout", "-k", "5", str(timeout), str(cfg.bin_local),
             "-i", cfg.ifname,
             "--queue", str(queue),
             "--listen",
             "-m", case.mode,
             "-e", case.direction,
             *(["-b"] if busy_poll else []),
             "--src-ip", cfg.addr,
             "--dst-ip", cfg.remote_addr,
             "--dst-mac", local_dmac,
             *args]
    remote = ["timeout", "-k", "5", str(timeout), str(cfg.bin_remote),
              "-i", cfg.remote_ifname,
              "--queue", "0",
              "-m", "skb",
              "-e", "tx" if case.direction == "rx" else "rx",
              "--src-ip", cfg.remote_addr,
              "--dst-ip", cfg.addr,
              "--dst-mac", remote_dmac,
              *args]

    local_ret, remote_ret = _run(cfg, local, remote, timeout)
    rets = {local_ret, remote_ret}
    # An endpoint that skips the case tells its peer, which skips it too.
    if SKIP_CODE in rets and rets <= {0, SKIP_CODE}:
        raise KsftSkipEx("xskxceiver skipped the case")
    ksft_eq(local_ret, 0, "local endpoint exit code")
    ksft_eq(remote_ret, 0, "remote endpoint exit code")


@ksft_disruptive
def test_xsk(cfg, case):
    """Run a case with the endpoints driven by interrupts."""
    _test(cfg, case, busy_poll=False)


@ksft_disruptive
def test_xsk_busy_poll(cfg, case):
    """Run a case with the local endpoint busy polling."""
    _test(cfg, case, busy_poll=True)


def main():
    """Run the cases over veth without NETIF, else on NETIF."""
    with NetDrvEpEnv(__file__, sw_drv="veth") as cfg:
        cfg.bin_local = cfg.net_lib_dir / "xskxceiver"
        cases = _get_cases(cfg)
        cfg.bin_remote = cfg.remote.deploy(cfg.bin_local)
        cfg.ethnl = EthtoolFamily()
        cfg.netnl = NetdevFamily()

        ksft_run([ksft_variants(cases)(test_xsk),
                  ksft_variants(cases)(test_xsk_busy_poll)], args=(cfg,))
    ksft_exit()


if __name__ == "__main__":
    main()
