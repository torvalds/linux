#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Test HW offload of tc-flower rules with a police action on ingress."""

import ipaddress
import tempfile
import time
from lib.py import ksft_run, ksft_exit, ksft_pr
from lib.py import ksft_eq
from lib.py import CmdExitFailure, KsftSkipEx, KsftXfailEx, KsftFailEx
from lib.py import NetDrvEpEnv
from lib.py import set_ethtool_feat
from lib.py import cmd, defer, ethtool, tc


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


def _police(rate_mbit):
    return (f"action police rate {rate_mbit}mbit burst 1m "
            "conform-exceed drop/ok")


def _try_filter(cfg, rule, action, pref):
    res = cmd(f"tc filter add dev {cfg.ifname} ingress pref {pref} handle 1 "
              f"{rule} skip_sw {action}", fail=False)
    if res.ret == 0:
        defer(cmd, f"tc filter del dev {cfg.ifname} ingress pref {pref}",
              fail=False)
    return res.ret == 0, res.stderr.strip()


def _add_filter(cfg, rule, action, pref):
    added, err = _try_filter(cfg, rule, action, pref)
    if not added:
        raise KsftXfailEx(f"Rule not offloaded: {err}")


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


def main() -> None:
    """Ksft boilerplate main."""
    with NetDrvEpEnv(__file__, sw_test=False) as cfg:
        ksft_run([offload_flags,
                  police_no_leak],
                 args=(cfg,))
    ksft_exit()


if __name__ == "__main__":
    main()
