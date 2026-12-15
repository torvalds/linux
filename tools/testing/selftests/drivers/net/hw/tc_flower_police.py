#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Test HW offload of tc-flower rules with a police action on ingress."""

import ipaddress
import json
import random
import tempfile
import time
from lib.py import ksft_run, ksft_exit, ksft_pr
from lib.py import ksft_eq, ksft_ge
from lib.py import ksft_variants, KsftNamedVariant
from lib.py import CmdExitFailure, KsftSkipEx, KsftXfailEx, KsftFailEx
from lib.py import Iperf3Runner, NetDrvEpEnv
from lib.py import set_ethtool_feat
from lib.py import cmd, defer, ethtool, ip, tc
from lib.py import rand_ports


RATE_MBIT = 100
TOLERANCE = 0.10
OFFERED_MBIT = 2 * RATE_MBIT
MEASURE_SEC = 5
UDP_PAYLOAD = 1200
IP6_PKT_LEN = UDP_PAYLOAD + 8 + 40


def _setup_clsact(cfg):
    feats = ethtool(f"-k {cfg.ifname}", json=True)[0]
    try:
        set_ethtool_feat(cfg.ifname, feats, {"hw-tc-offload": True})
    except CmdExitFailure as ex:
        raise KsftXfailEx("Cannot turn hw-tc-offload on") from ex
    res = cmd(f"tc qdisc add dev {cfg.ifname} clsact", fail=False)
    if res.ret:
        raise KsftSkipEx(f"Cannot add clsact qdisc: {res.stderr.strip()}")
    defer(tc, f"qdisc del dev {cfg.ifname} clsact")


def _local_prefix(cfg):
    cfg.require_ipver("6")
    prefix = cfg.env.get("LOCAL_PREFIX_V6")
    if not prefix:
        raise KsftSkipEx("LOCAL_PREFIX_V6 required")
    net = ipaddress.IPv6Network(prefix, strict=False)
    if ipaddress.ip_address(cfg.addr_v["6"]) in net:
        raise KsftSkipEx("LOCAL_V6 must not fall within LOCAL_PREFIX_V6")
    return net


def _dev_addrs(cfg):
    addrs = ip(f"-6 addr show dev {cfg.ifname}", json=True)[0]
    return {a["local"] for a in addrs.get("addr_info", [])}


def _add_secondary_addr(cfg, want=None):
    net = _local_prefix(cfg)

    taken = _dev_addrs(cfg)
    hosts = range(1, min(net.num_addresses, 1 << 16))
    for i in random.sample(hosts, len(hosts)):
        addr = str(net[i])
        if addr not in taken and (want is None or want(addr)):
            break
    else:
        raise KsftSkipEx("No free address in LOCAL_PREFIX_V6")
    ip(f"-6 addr add {addr}/128 dev {cfg.ifname} nodad")
    defer(ip, f"-6 addr del {addr}/128 dev {cfg.ifname}")
    return addr


def _police(rate_mbit, extra="", exceed="drop"):
    return (f"action police rate {rate_mbit}mbit burst 1m "
            f"conform-exceed {exceed}/ok {extra}")


def _try_filter(cfg, rule, action, pref):
    res = cmd(f"tc filter add dev {cfg.ifname} ingress pref {pref} handle 1 "
              f"{rule} skip_sw {action}", fail=False)
    if res.ret == 0:
        defer(cmd, f"tc filter del dev {cfg.ifname} ingress pref {pref}",
              fail=False)
    return res.ret == 0, res.stderr.strip()


def _add_filter(cfg, rule, action, pref, dst=None):
    added, err = _try_filter(cfg, rule, action, pref)
    if not added:
        raise KsftXfailEx(f"Rule not offloaded: {err}")
    if dst is None:
        return
    got = _iperf3(cfg, dst, OFFERED_MBIT)
    if not _check_rate(got, RATE_MBIT, f"rule at pref {pref}"):
        raise KsftFailEx(f"Police rule at pref {pref} not at the "
                         "expected rate")


def _filter_info(cfg, pref):
    data = tc(f"filter show dev {cfg.ifname} ingress pref {pref}", json=True)
    for entry in data:
        if "options" in entry:
            return entry["options"]
    return None


def _check_in_hw(cfg, pref, expect=True):
    info = _filter_info(cfg, pref)
    if info is None:
        raise KsftFailEx(f"No filter at pref {pref}")
    ksft_eq(bool(info.get("in_hw")), expect, f"in_hw for pref {pref}: {info}")


def _ctrl_rule(cfg, i=0):
    # The rule sees no traffic, so its address is not added
    net = _local_prefix(cfg)
    if i + 1 >= net.num_addresses:
        raise KsftSkipEx("LOCAL_PREFIX_V6 too small for the control rules")
    return f"protocol ipv6 flower dst_ip {net[i + 1]}"


def _payload_mbit(mbit):
    # iperf3 rates only count the UDP payload
    return round(mbit * UDP_PAYLOAD / IP6_PKT_LEN, 3)


def _iperf3(cfg, dst_addr, bw_mbit):
    runner = Iperf3Runner(cfg, server_ip=dst_addr)
    server = runner.start_server(json=True)
    done = False
    try:
        runner.start_client(duration=MEASURE_SEC, omit=1,
                            udp_mbit=_payload_mbit(bw_mbit),
                            length=UDP_PAYLOAD)
        done = True
    except CmdExitFailure as ex:
        out = f"{ex.cmd.stderr} {ex.cmd.stdout}"
        raise KsftFailEx(f"iperf3 failed: {out}") from ex
    finally:
        server.process(terminate=not done, fail=False, timeout=5)
    return _rx_mbit(server.stdout)


def _rx_ivals(out):
    try:
        res = json.loads(out)
        if "error" in res:
            raise KsftFailEx(f"iperf3 server: {res['error']}")
        return [(i["sum"]["seconds"],
                 i["sum"]["bytes"] * IP6_PKT_LEN / UDP_PAYLOAD)
                for i in res["intervals"]
                if not i["sum"].get("omitted")]
    except (ValueError, KeyError) as ex:
        raise KsftFailEx(f"iperf3 server output: {out}") from ex


def _rx_mbit(out):
    ivals = _rx_ivals(out)
    secs = sum(secs for secs, _ in ivals)
    rx_bytes = sum(rx_bytes for _, rx_bytes in ivals)
    return rx_bytes * 8 / secs / 1e6 if secs else 0


def _check_rate(got, expect, what):
    low, high = expect * (1 - TOLERANCE), expect * (1 + TOLERANCE)
    ksft_ge(high, got, f"{what} above the expected {expect:.0f} Mbit/s")
    ksft_ge(got, low, f"{what} below the expected {expect:.0f} Mbit/s")
    return low <= got <= high


def _check_unpoliced(got, rate_mbit, what):
    ksft_ge(got, rate_mbit * (1 + TOLERANCE), f"{what} looks policed")


def _get_baseline(cfg):
    if cfg.baseline is None:
        cfg.require_ipver("6")
        cfg.baseline = _iperf3(cfg, cfg.addr_v["6"], OFFERED_MBIT)
        ksft_pr(f"Unpoliced UDP rate {cfg.baseline:.0f} Mbit/s")
    return cfg.baseline


def _check_baseline_rate(cfg):
    want = OFFERED_MBIT * (1 - TOLERANCE)
    baseline = _get_baseline(cfg)
    if baseline < want:
        raise KsftSkipEx(f"Baseline rate {baseline:.0f} Mbit/s too low, "
                         f"need {want:.0f} Mbit/s")


def _dst_ip_rule(cfg):
    dst = _add_secondary_addr(cfg)
    return f"protocol ipv6 flower dst_ip {dst}", dst


def offload_flags(cfg):
    """
    Check that a skip_sw police rule is offloaded and reported in_hw, and
    that a skip_hw rule is not.
    """
    hw_rule, sw_rule = _ctrl_rule(cfg, 0), _ctrl_rule(cfg, 1)
    _setup_clsact(cfg)
    _add_filter(cfg, hw_rule, _police(100), pref=10)
    _check_in_hw(cfg, 10)
    # A software-only rule only needs flower and act_police
    tc(f"filter add dev {cfg.ifname} ingress pref 11 {sw_rule} skip_hw "
       f"{_police(100)}")
    _check_in_hw(cfg, 11, expect=False)


def _count_filters(cfg):
    data = tc(f"filter show dev {cfg.ifname} ingress", json=True)
    return sum(1 for entry in data if "options" in entry)


def _scale_fill(cfg, count):
    with tempfile.NamedTemporaryFile("w") as tmp:
        for i in range(count):
            tmp.write(f"filter add dev {cfg.ifname} ingress pref 100 "
                      f"handle {i + 1} {_ctrl_rule(cfg, i)} skip_sw "
                      f"{_police(100)}\n")
        tmp.flush()
        res = cmd(f"tc -batch {tmp.name}", fail=False)
    if res.ret and "Command failed" not in res.stderr:
        raise KsftFailEx(f"tc -batch failed: {res.stderr.strip()}")
    if res.ret:
        ksft_pr(res.stderr.strip())
    return _count_filters(cfg)


def _wait_police_freed():
    for _ in range(50):
        if not tc("actions list action police", json=True):
            return True
        time.sleep(0.1)
    return False


def police_no_leak(cfg):
    """
    Fill the device with police rules, flush them, and check that it then
    takes exactly as many rules again.
    """
    _setup_clsact(cfg)

    # One more than a 1024-entry rule table holds
    limit = 1025
    # Each rule uses its own address, starting with the second one
    if _local_prefix(cfg).num_addresses <= limit:
        raise KsftSkipEx(f"LOCAL_PREFIX_V6 too small, need {limit + 1} "
                         "addresses")
    defer(cmd, f"tc filter del dev {cfg.ifname} ingress", fail=False)
    if not _wait_police_freed():
        raise KsftSkipEx("Police actions present before the test")
    full = _scale_fill(cfg, limit)
    if not full:
        raise KsftXfailEx("Rule not offloaded")
    if full == limit:
        raise KsftSkipEx(f"Device accepted all {limit} rules, cannot fill it")
    ksft_pr(f"Device full after {full} rules")

    tc(f"filter del dev {cfg.ifname} ingress")
    left = _count_filters(cfg)
    if left:
        raise KsftFailEx(f"{left} rules left after the flush")
    if not _wait_police_freed():
        raise KsftFailEx("Police actions still present after 5 s")
    refill = _scale_fill(cfg, full + 1)
    ksft_eq(refill, full, "Rules taken after the flush")


def link_baseline(cfg):
    """
    Measure the unpoliced UDP rate, so that the policing tests can skip if
    the link is too slow to tell policed traffic from unpoliced.
    """
    if not _get_baseline(cfg):
        raise KsftFailEx("No UDP traffic received")


def police_rate(cfg):
    """
    Check that UDP sent at twice the police rate to the destination IP of
    a rule is limited to that rate.
    """
    _setup_clsact(cfg)
    rule, dst = _dst_ip_rule(cfg)

    _check_baseline_rate(cfg)
    _add_filter(cfg, rule, _police(RATE_MBIT), pref=10)
    _check_in_hw(cfg, 10)

    got = _iperf3(cfg, dst, OFFERED_MBIT)
    _check_rate(got, RATE_MBIT, "matching flow")


def police_isolation(cfg):
    """
    Check that traffic to another address of the device is not policed.
    """
    _setup_clsact(cfg)
    rule, _ = _dst_ip_rule(cfg)

    _check_baseline_rate(cfg)
    _add_filter(cfg, rule, _police(RATE_MBIT), pref=10)

    got = _iperf3(cfg, cfg.addr_v["6"], OFFERED_MBIT)
    _check_unpoliced(got, RATE_MBIT, "other address")


def police_dst_prefix(cfg):
    """
    Check that a destination prefix rule polices traffic to an address in
    the prefix and leaves traffic to an address outside it alone.
    """
    _setup_clsact(cfg)
    if _local_prefix(cfg).prefixlen > 120:
        raise KsftSkipEx("LOCAL_PREFIX_V6 longer than /120")
    # The device gets the rule with the host bits cleared. Setting 0x80, the
    # top host bit of the /120, puts the address outside any longer mask.
    dst = _add_secondary_addr(cfg,
                              lambda a: int(ipaddress.IPv6Address(a)) & 0x80)
    rule = f"protocol ipv6 flower dst_ip {dst}/120"

    _check_baseline_rate(cfg)
    _add_filter(cfg, rule, _police(RATE_MBIT), pref=10)
    _check_in_hw(cfg, 10)

    got = _iperf3(cfg, dst, OFFERED_MBIT)
    _check_rate(got, RATE_MBIT, "matching flow")
    got = _iperf3(cfg, cfg.addr_v["6"], OFFERED_MBIT)
    _check_unpoliced(got, RATE_MBIT, "address outside the prefix")
    if _local_prefix(cfg).prefixlen < 120:
        # Just outside the /120, for a device that uses a shorter mask
        near = ipaddress.IPv6Address(int(ipaddress.IPv6Address(dst)) ^ 0x100)
        if str(near) not in _dev_addrs(cfg):
            ip(f"-6 addr add {near}/128 dev {cfg.ifname} nodad")
            defer(ip, f"-6 addr del {near}/128 dev {cfg.ifname}")
        got = _iperf3(cfg, near, OFFERED_MBIT)
        _check_unpoliced(got, RATE_MBIT, "address next to the prefix")
    else:
        ksft_pr("LOCAL_PREFIX_V6 is a /120, shorter masks not checked")


def _xfail_rejected(cfg, err, pref, what):
    reason = err.partition("\n")[0]
    if _filter_info(cfg, pref) is not None:
        raise KsftFailEx(f"Rejected {what} left behind: {reason}")
    raise KsftXfailEx(f"{what} not offloaded: {reason}")


@ksft_variants([
    KsftNamedVariant("exceed_pipe",
                     f"{_police(RATE_MBIT, exceed='pipe')} "
                     f"{_police(RATE_MBIT // 2)}",
                     RATE_MBIT + RATE_MBIT // 2),
    KsftNamedVariant("peakrate",
                     _police(OFFERED_MBIT * 2,
                             extra=f"peakrate {RATE_MBIT}mbit mtu 65535"),
                     RATE_MBIT),
    KsftNamedVariant("overhead",
                     _police(RATE_MBIT, extra=f"overhead {UDP_PAYLOAD}"),
                     RATE_MBIT * IP6_PKT_LEN / (IP6_PKT_LEN + UDP_PAYLOAD)),
    KsftNamedVariant("pkts_rate",
                     "action police pkts_rate 1000 pkts_burst 100 "
                     "conform-exceed drop/ok", 1000 * IP6_PKT_LEN * 8 / 1e6),
])
def police_params(cfg, action, expect):
    """
    Check police parameters beyond the rate and burst. A device that
    offloads the rule must limit the traffic as configured. A device may
    reject it, which is an expected failure. The test skips if tc
    cannot add the action in software.
    """
    _setup_clsact(cfg)
    rule, dst = _dst_ip_rule(cfg)

    _check_baseline_rate(cfg)
    res = cmd(f"tc filter add dev {cfg.ifname} ingress pref 9 {rule} skip_hw "
              f"{action}", fail=False)
    if res.ret:
        raise KsftSkipEx(f"tc cannot add the action: {res.stderr.strip()}")
    tc(f"filter del dev {cfg.ifname} ingress pref 9")

    added, err = _try_filter(cfg, rule, action, pref=10)
    if not added:
        _xfail_rejected(cfg, err, 10, "Police parameter")
    got = _iperf3(cfg, dst, OFFERED_MBIT)
    _check_rate(got, expect, "policed flow")


def _iperf3_flows(cfg, dsts, bw_mbit):
    runners = [Iperf3Runner(cfg, port=port, server_ip=dst)
               for dst, port in zip(dsts, rand_ports(len(dsts)))]
    servers, clients = [], []
    try:
        for runner in runners:
            servers.append(runner.start_server(json=True))
        for runner in runners:
            clients.append(runner.start_client(background=True,
                                               duration=MEASURE_SEC, omit=1,
                                               udp_mbit=_payload_mbit(bw_mbit),
                                               length=UDP_PAYLOAD))
        for proc in clients:
            proc.process(terminate=False, timeout=MEASURE_SEC + 15)
        for proc in servers:
            proc.process(terminate=False, fail=False, timeout=5)
    except CmdExitFailure as ex:
        out = f"{ex.cmd.stderr} {ex.cmd.stdout}"
        raise KsftFailEx(f"iperf3 failed: {out}") from ex
    finally:
        for proc in clients + servers:
            if proc.ret is None:
                proc.process(terminate=True, fail=False, timeout=5)
    return [_rx_mbit(server.stdout) for server in servers]


def police_independent(cfg):
    """
    Check that two rules with their own police actions each enforce their
    own rate.
    """
    _setup_clsact(cfg)
    rule1, dst1 = _dst_ip_rule(cfg)
    rule2, dst2 = _dst_ip_rule(cfg)

    _check_baseline_rate(cfg)
    _add_filter(cfg, rule1, _police(RATE_MBIT // 4), pref=10)
    _add_filter(cfg, rule2, _police(RATE_MBIT // 2), pref=11)

    got1, got2 = _iperf3_flows(cfg, [dst1, dst2], OFFERED_MBIT // 2)
    _check_rate(got1, RATE_MBIT // 4, "first filter")
    _check_rate(got2, RATE_MBIT // 2, "second filter")


def police_shared_action(cfg):
    """
    Check that two rules sharing a police action index are limited together
    to a single rate. The policer does not guarantee a fair share, so each
    flow offers less than the rate, which is then only reached if both
    rules use the policer.
    """
    _setup_clsact(cfg)
    rule1, dst1 = _dst_ip_rule(cfg)
    rule2, dst2 = _dst_ip_rule(cfg)
    index = 1
    while not cmd(f"tc actions get action police index {index}",
                  fail=False).ret:
        index += 1

    _check_baseline_rate(cfg)
    _add_filter(cfg, rule1, _police(RATE_MBIT, extra=f"index {index}"),
                pref=10)
    added, err = _try_filter(cfg, rule2, f"action police index {index}",
                             pref=11)
    if not added:
        _xfail_rejected(cfg, err, 11, "Shared police action")

    total = sum(_iperf3_flows(cfg, [dst1, dst2], RATE_MBIT * 4 // 5))
    _check_rate(total, RATE_MBIT, "aggregate of shared action")


@ksft_variants([
    KsftNamedVariant("slow_first", 10, 20, RATE_MBIT // 2),
    KsftNamedVariant("fast_first", 20, 10, RATE_MBIT),
])
def police_priority(cfg, slow_pref, fast_pref, expect):
    """
    Check that of two rules with the same match, the one with the lower
    priority value decides, whichever of them is installed first.
    """
    _setup_clsact(cfg)
    rule, dst = _dst_ip_rule(cfg)
    _check_baseline_rate(cfg)

    _add_filter(cfg, rule, _police(RATE_MBIT // 2), pref=slow_pref)
    added, err = _try_filter(cfg, rule, _police(RATE_MBIT), pref=fast_pref)
    if not added:
        _xfail_rejected(cfg, err, fast_pref, "Second rule with the same match")

    got = _iperf3(cfg, dst, OFFERED_MBIT)
    _check_rate(got, expect, "rule with the lower pref")


def police_delete(cfg):
    """
    Check that deleting a rule removes the limit in hardware.
    """
    _setup_clsact(cfg)
    rule, dst = _dst_ip_rule(cfg)

    _check_baseline_rate(cfg)
    _add_filter(cfg, rule, _police(RATE_MBIT), pref=10, dst=dst)

    tc(f"filter del dev {cfg.ifname} ingress pref 10")
    got = _iperf3(cfg, dst, OFFERED_MBIT)
    _check_unpoliced(got, RATE_MBIT, "after delete")


def main() -> None:
    """Ksft boilerplate main."""
    with NetDrvEpEnv(__file__, sw_test=False) as cfg:
        cfg.baseline = None
        ksft_run([offload_flags,
                  police_no_leak,
                  link_baseline,
                  police_rate,
                  police_isolation,
                  police_dst_prefix,
                  police_params,
                  police_independent,
                  police_shared_action,
                  police_priority,
                  police_delete],
                 args=(cfg,))
    ksft_exit()


if __name__ == "__main__":
    main()
