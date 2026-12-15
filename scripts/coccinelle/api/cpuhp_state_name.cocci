// SPDX-License-Identifier: GPL-2.0-only
/// Check that CPU hotplug state names match their cpuhp_state phase.
//
// Confidence: Medium
// Options: --no-includes

virtual report

@r@
expression state, label, invoke, startup, teardown, multi;
position p;
@@
(
  cpuhp_setup_state@p(state, label, startup, teardown)
|
  cpuhp_setup_state_cpuslocked@p(state, label, startup, teardown)
|
  cpuhp_setup_state_nocalls@p(state, label, startup, teardown)
|
  cpuhp_setup_state_nocalls_cpuslocked@p(state, label, startup, teardown)
|
  cpuhp_setup_state_multi@p(state, label, startup, teardown)
|
  __cpuhp_setup_state@p(state, label, invoke, startup, teardown, multi)
|
  __cpuhp_setup_state_cpuslocked@p(state, label, invoke, startup, teardown, multi)
)

@script:python depends on report@
state << r.state;
label << r.label;
startup << r.startup;
teardown << r.teardown;
p << r.p;
@@
PHASE_SUFFIXES = (
    ":prepare",
    ":dead",
    ":starting",
    ":dying",
    ":online",
    ":offline",
    ":predown",
)

s = state.strip()
n = label.strip()
if n.startswith('"') and n.endswith('"'):
    n = n[1:-1]
    expected = None
    if s.endswith(("_PREPARE", "_PREP")):
        expected = (":prepare",)
    elif s == "CPUHP_BP_PREPARE_DYN":
        su = startup.strip()
        td = teardown.strip()
        if su == "NULL" and td != "NULL":
            expected = (":dead",)
        elif su != "NULL":
            expected = (":prepare",)
        else:
            expected = (":prepare", ":dead")
    elif s.endswith("_DEAD"):
        expected = (":dead",)
    elif s.endswith("_STARTING"):
        expected = (":starting",)
    elif s.endswith("_DYING"):
        expected = (":dying",)
    elif s.endswith("_ONLINE") or s == "CPUHP_AP_ONLINE_DYN":
        su = startup.strip()
        td = teardown.strip()
        if su == "NULL" and td != "NULL":
            expected = (":offline", ":online")
        else:
            expected = (":online",)

    if expected and n.endswith(PHASE_SUFFIXES) and not n.endswith(expected):
        coccilib.report.print_report(p[0],
            f"WARNING: cpuhp state {s} uses name \"{n}\" (expected suffix {expected})")
