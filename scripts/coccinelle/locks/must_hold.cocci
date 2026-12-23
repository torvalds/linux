// SPDX-License-Identifier: GPL-2.0-only
/// Find functions that unconditionally assert that a lock is held, but lack
/// the corresponding __must_hold() annotation. The compiler's context
/// analysis does not check the callers of such functions.
///
/// Only locks that can be named in a function attribute are reported: either
/// all identifiers in the lock expression are parameters or member names, or
/// the lock is a global of the form &name or &name.member. Functions that
/// mention the lock before asserting it (e.g. to acquire it) are skipped, as
/// are functions annotated with __must_hold*(), __releases*(),
/// __cond_releases*(), __context_unsafe() or __no_context_analysis.
//
// Confidence: Moderate
// Comments: Annotations on a prototype in another file are not seen; such
//	     functions are reported with "check prototype". Annotations are
//	     detected textually and are not matched against the asserted lock.
//	     Wrappers like lockdep_assert_wiphy() are not handled, nor are
//	     lock expressions that contain a cast. Functions annotated with
//	     __cond_acquires*() or __cond_releases*() are not parsed unless a
//	     macro file defines these as MACROANNOTATION.
// Options: --no-includes --include-headers

virtual report
virtual org

@initialize:python@
@@

import re

# All of these imply that the lock is held on entry, or disable the analysis.
ATTRS = re.compile(r'__(must_hold|must_hold_shared|releases|releases_shared|'
		   r'cond_releases|cond_releases_shared|'
		   r'context_unsafe|no_context_analysis)\b')

# Parameters and linkage of the functions matched by rule r.
params = {}
static = set()
# The most recently read file: (name, text, lines).
src = (None, None, None)

def key(pf):
	return (pf[0].file, pf[0].line)

def missing_must_hold(f, a, E, pf, p):
	global src
	k = key(pf)
	# Drop whitespace, except where it separates two words.
	e = re.sub(r'\s+(?=\W)|(?<=\W)\s+', '', E)

	# Identifiers that are neither member names nor called functions.
	free = re.findall(r'(?<![\w.>])[A-Za-z_]\w*(?!\w*\()', e)
	if not (all(i in params.get(k, ()) for i in free) or
		re.fullmatch(r'&\w+(\.\w+)*', e)):
		return None	# Cannot be named in an attribute.

	if src[0] != k[0]:
		with open(k[0], errors='replace') as fp:
			text = fp.read()
		src = (k[0], text, text.splitlines(True))

	# Attributes on the definition, or on a prototype in the same file.
	hdr = ''
	for l in src[2][int(k[1]) - 1:]:
		hdr += l
		if '{' in l:
			break
	if ATTRS.search(hdr.split('{')[0]):
		return None
	for d in re.finditer(r'\b%s\s*\([^;{}]*;' % re.escape(f), src[1]):
		if ATTRS.search(d.group(0)):
			return None

	if a == 'lockdep_assert_held_read':
		want = "__must_hold_shared(%s)" % e
	elif a == 'lockdep_assert_held':
		want = "__must_hold(%s) or __must_hold_shared(%s)" % (e, e)
	else:
		want = "__must_hold(%s)" % e
	return "%s() asserts %s is held but lacks %s%s" % (
		f, e, want, "" if k in static else "; check prototype")

@r forall@
identifier f;
identifier a = {lockdep_assert_held, lockdep_assert_held_write,
		lockdep_assert_held_read, lockdep_assert_held_once,
		assert_spin_locked, assert_raw_spin_locked};
expression E;
position pf, p;
@@

f@pf(...)
{
	... when != E
	a@p(E);
	...
}

@prm@
identifier f, x;
type T;
position r.pf;
@@

f@pf(..., T x, ...) { ... }

@script:python@
x << prm.x;
pf << r.pf;
@@

params.setdefault(key(pf), set()).add(x)

@st@
identifier f;
position r.pf, ps;
@@

static f@pf@ps(...) { ... }

@script:python@
ps << st.ps;
@@

static.add(key(ps))

@script:python depends on report@
f << r.f;
a << r.a;
E << r.E;
pf << r.pf;
p << r.p;
@@

msg = missing_must_hold(f, a, E, pf, p)
if msg:
	coccilib.report.print_report(p[0], msg)

@script:python depends on org@
f << r.f;
a << r.a;
E << r.E;
pf << r.pf;
p << r.p;
@@

msg = missing_must_hold(f, a, E, pf, p)
if msg:
	coccilib.org.print_todo(p[0], msg)
