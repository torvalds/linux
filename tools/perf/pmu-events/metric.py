# SPDX-License-Identifier: (LGPL-2.1 OR BSD-2-Clause)
"""Parse or generate representations of perf metrics."""
import ast
import csv
import decimal
import json
import os
import re
from enum import Enum
from typing import Any, Dict, Iterator, List, Optional, Sequence, Set, Tuple, Union

all_pmus: Set[str] = set()
all_events: Set[str] = set()
experimental_events: Set[str] = set()
all_events_all_models: Set[str] = set()

# Generated JSON filenames written into the output tree rather than checked in.
GENERATED_JSON_NAMES = frozenset({
    'legacy-cache.json',
    'extra-metrics.json',
    'extra-metricgroups.json',
})

# Backup files created by git mergetool end in .json and would otherwise look
# like valid topic tables.
_MERGETOOL_BACKUP_RE = re.compile(r'_(?:BACKUP|BASE|LOCAL|REMOTE)_\d+\.json$')


def IsValidDirName(name: str) -> bool:
  """Return True if a directory under arch/ should be traversed."""
  return bool(name) and '.' not in name


def IsValidJsonFilename(name: str, skip_generated: bool = False) -> bool:
  """Return True if filename looks like a PMU event/metric JSON table.

  Skips hidden dotfiles (including Emacs '.#*' lockfiles), multi-dot backup
  copies (e.g. 'cache.bak.json', 'cache.orig.json'), git mergetool backups,
  and optionally generated filenames when scanning checked-in sources.
  """
  if name.startswith('.') or not name.endswith('.json'):
    return False
  if name.count('.') != 1 or _MERGETOOL_BACKUP_RE.search(name):
    return False
  if skip_generated and name in GENERATED_JSON_NAMES:
    return False
  return True


def _is_valid_event_json(filename: str) -> bool:
  """Return True if filename is a checked-in PMU event JSON table."""
  return (IsValidJsonFilename(filename, skip_generated=True) and
          not filename.endswith('metricgroups.json'))


def _iter_event_dicts(directory: str, filename: str) -> Iterator[Dict[str, Any]]:
  """Yield event dicts from a valid checked-in event JSON file."""
  path = os.path.join(directory, filename)
  if not (_is_valid_event_json(filename) and os.path.isfile(path)):
    return
  try:
    with open(path, encoding="utf-8") as f:
      data = json.load(f)
  except json.decoder.JSONDecodeError:
    # Ignore partially written JSON files if present.
    return
  if not isinstance(data, list):
    return
  for x in data:
    if isinstance(x, dict):
      yield x


def _read_mapfile_rows(arch_dir: str) -> List[Tuple[str, str]]:
  """Return (cpuid, model_relpath) pairs from arch_dir/mapfile.csv."""
  mapfile = os.path.join(arch_dir, "mapfile.csv")
  if not os.path.isfile(mapfile):
    return []
  rows: List[Tuple[str, str]] = []
  with open(mapfile, encoding="utf-8") as f:
    reader = csv.reader(f)
    first = True
    for row in reader:
      if first:
        first = False
        continue
      if not row or row[0].startswith("#") or len(row) < 3:
        continue
      rows.append((row[0], row[2]))
  return rows


def MapfileVendorModels(arch_dir: str, model_rel: str) -> List[str]:
  """Return model paths in arch_dir/mapfile.csv sharing model_rel's vendor.

  For vendor-subdirectory architectures (e.g. arm64 "arm/neoverse-n1"),
  matches models under the same vendor directory prefix. For flat
  architectures (e.g. x86 "skylake" or "amdzen4"), matches models whose
  CPUID prefix (e.g. "GenuineIntel" or "AuthenticAMD") matches model_rel.
  """
  rows = _read_mapfile_rows(arch_dir)
  if not rows:
    return []
  if "/" in model_rel:
    vendor_prefix = model_rel.split("/", 1)[0] + "/"
    return sorted({m for _, m in rows if m.startswith(vendor_prefix)})
  vendors = {cpuid.split("-", 1)[0] for cpuid, m in rows if m == model_rel}
  if not vendors:
    return []
  return sorted({m for cpuid, m in rows if cpuid.split("-", 1)[0] in vendors})


def _load_event_names_in_dir(path_root: str) -> Set[str]:
  """Collect EventName/ArchStdEvent entries from valid JSON files under path_root."""
  events: Set[str] = set()
  for root, dirs, files in os.walk(path_root):
    dirs[:] = [d for d in dirs if IsValidDirName(d)]
    for filename in files:
      for x in _iter_event_dicts(root, filename):
        if "EventName" in x:
          events.add(x["EventName"])
        elif "ArchStdEvent" in x:
          events.add(x["ArchStdEvent"])
  return events


def LoadAllModelEvents(arch_dir: str,
                       model_rel: Optional[str] = None) -> Set[str]:
  """Collect all event names across relevant models under arch_dir.

  When model_rel is given and arch_dir/mapfile.csv lists models for that
  vendor, only those vendor model directories are scanned (avoiding loading
  AMD models on Intel and vice versa). Otherwise scans all of arch_dir.
  """
  if model_rel:
    models = MapfileVendorModels(arch_dir, model_rel)
    if models:
      events: Set[str] = set()
      for model in models:
        model_dir = os.path.join(arch_dir, model)
        if os.path.isdir(model_dir):
          events |= _load_event_names_in_dir(model_dir)
      return events
  return _load_event_names_in_dir(arch_dir)


def LoadEvents(directory: str,
               preloaded_all_events: Optional[Set[str]] = None) -> None:
  """Populate a global set of all known events for the purpose of validating Event names"""
  global all_events
  global all_events_all_models
  all_pmus.clear()
  experimental_events.clear()
  all_events = {
      "context\\-switches",
      "cpu\\-cycles",
      "cycles",
      "duration_time",
      "instructions",
  }
  for file in os.listdir(os.fsencode(directory)):
    for x in _iter_event_dicts(directory, os.fsdecode(file)):
      if "Unit" in x:
        all_pmus.add(x["Unit"])
      if "EventName" in x:
        all_events.add(x["EventName"])
        if "Experimental" in x and x["Experimental"] == "1":
          experimental_events.add(x["EventName"])
      elif "ArchStdEvent" in x:
        all_events.add(x["ArchStdEvent"])
  if preloaded_all_events is not None:
    all_events_all_models = all_events | preloaded_all_events
  else:
    norm_dir = os.path.normpath(directory)
    parent = os.path.dirname(norm_dir)
    grandparent = os.path.dirname(parent)
    if os.path.isfile(os.path.join(parent, "mapfile.csv")):
      model_rel = os.path.basename(norm_dir)
      all_events_all_models = all_events | LoadAllModelEvents(parent, model_rel)
    elif os.path.isfile(os.path.join(grandparent, "mapfile.csv")):
      model_rel = f"{os.path.basename(parent)}/{os.path.basename(norm_dir)}"
      all_events_all_models = all_events | LoadAllModelEvents(grandparent, model_rel)
    else:
      all_events_all_models = all_events | LoadAllModelEvents(parent)


def CheckPmu(name: str) -> bool:
  return name in all_pmus


def CheckEvent(name: str) -> bool:
  """Check the event name exists in the set of all loaded events"""
  if len(all_events) == 0:
    # No events loaded so assume any event is good.
    return True

  if ':' in name:
    # Remove trailing modifier.
    name = name[:name.find(':')]
  elif '/' in name:
    # Name could begin with a PMU or an event, for now assume it is good.
    return True

  return name in all_events

def CheckEveryEvent(*names: str) -> None:
  """Check all the events exist in at least one json file"""
  if len(all_events_all_models) == 0:
    assert len(names) == 1, f"Cannot determine valid events in {names}"
    # No events loaded so assume any event is good.
    return

  for name in names:
    # Remove trailing modifier.
    if ':' in name:
      name = name[:name.find(':')]
    elif '/' in name:
      name = name[:name.find('/')]
      if any([name.startswith(x) for x in ['amd', 'arm', 'cpu', 'msr', 'power', 'cha', 'uncore']]):
        continue
    if name not in all_events_all_models:
      raise ValueError(f"Is {name} a named json event?")


def IsExperimentalEvent(name: str) -> bool:
  if ':' in name:
    # Remove trailing modifier.
    name = name[:name.find(':')]
  elif '/' in name:
    # Name could begin with a PMU or an event, for now assume it is not experimental.
    return False

  return name in experimental_events


class MetricConstraint(Enum):
  GROUPED_EVENTS = 0
  NO_GROUP_EVENTS = 1
  NO_GROUP_EVENTS_NMI = 2
  NO_GROUP_EVENTS_SMT = 3

class Expression:
  """Abstract base class of elements in a metric expression."""

  def ToPerfJson(self) -> str:
    """Returns a perf json file encoded representation."""
    raise NotImplementedError()

  def ToPython(self) -> str:
    """Returns a python expr parseable representation."""
    raise NotImplementedError()

  def Simplify(self):
    """Returns a simplified version of self."""
    raise NotImplementedError()

  def HasExperimentalEvents(self) -> bool:
    """Are experimental events used in the expression?"""
    raise NotImplementedError()

  def Equals(self, other) -> bool:
    """Returns true when two expressions are the same."""
    raise NotImplementedError()

  def Substitute(self, name: str, expression: 'Expression') -> 'Expression':
    raise NotImplementedError()

  def __str__(self) -> str:
    return self.ToPerfJson()

  def __or__(self, other: Union[int, float, 'Expression']) -> 'Operator':
    return Operator('|', self, other)

  def __ror__(self, other: Union[int, float, 'Expression']) -> 'Operator':
    return Operator('|', other, self)

  def __xor__(self, other: Union[int, float, 'Expression']) -> 'Operator':
    return Operator('^', self, other)

  def __and__(self, other: Union[int, float, 'Expression']) -> 'Operator':
    return Operator('&', self, other)

  def __rand__(self, other: Union[int, float, 'Expression']) -> 'Operator':
    return Operator('&', other, self)

  def __lt__(self, other: Union[int, float, 'Expression']) -> 'Operator':
    return Operator('<', self, other)

  def __gt__(self, other: Union[int, float, 'Expression']) -> 'Operator':
    return Operator('>', self, other)

  def __add__(self, other: Union[int, float, 'Expression']) -> 'Operator':
    return Operator('+', self, other)

  def __radd__(self, other: Union[int, float, 'Expression']) -> 'Operator':
    return Operator('+', other, self)

  def __sub__(self, other: Union[int, float, 'Expression']) -> 'Operator':
    return Operator('-', self, other)

  def __rsub__(self, other: Union[int, float, 'Expression']) -> 'Operator':
    return Operator('-', other, self)

  def __mul__(self, other: Union[int, float, 'Expression']) -> 'Operator':
    return Operator('*', self, other)

  def __rmul__(self, other: Union[int, float, 'Expression']) -> 'Operator':
    return Operator('*', other, self)

  def __truediv__(self, other: Union[int, float, 'Expression']) -> 'Operator':
    return Operator('/', self, other)

  def __rtruediv__(self, other: Union[int, float, 'Expression']) -> 'Operator':
    return Operator('/', other, self)

  def __mod__(self, other: Union[int, float, 'Expression']) -> 'Operator':
    return Operator('%', self, other)


def _Constify(val: Union[bool, int, float, Expression]) -> Expression:
  """Used to ensure that the nodes in the expression tree are all Expression."""
  if isinstance(val, bool):
    return Constant(1 if val else 0)
  if isinstance(val, (int, float)):
    return Constant(val)
  return val


# Simple lookup for operator precedence, used to avoid unnecessary
# brackets. Precedence matches that of the simple expression parser
# but differs from python where comparisons are lower precedence than
# the bitwise &, ^, | but not the logical versions that the expression
# parser doesn't have.
_PRECEDENCE = {
    '|': 0,
    '^': 1,
    '&': 2,
    '<': 3,
    '>': 3,
    '+': 4,
    '-': 4,
    '*': 5,
    '/': 5,
    '%': 5,
}


class Operator(Expression):
  """Represents a binary operator in the parse tree."""

  def __init__(self, operator: str, lhs: Union[int, float, Expression],
               rhs: Union[int, float, Expression]):
    self.operator = operator
    self.lhs = _Constify(lhs)
    self.rhs = _Constify(rhs)

  def Bracket(self,
              other: Expression,
              other_str: str,
              rhs: bool = False) -> str:
    """If necessary brackets the given other value.

    If ``other`` is an operator then a bracket is necessary when
    this/self operator has higher precedence. Consider: '(a + b) * c',
    ``other_str`` will be 'a + b'. A bracket is necessary as without
    the bracket 'a + b * c' will evaluate 'b * c' first. However, '(a
    * b) + c' doesn't need a bracket as 'a * b' will always be
    evaluated first. For 'a / (b * c)' (ie the same precedence level
    operations) then we add the bracket to best match the original
    input, but not for '(a / b) * c' where the bracket is unnecessary.

    Args:
      other (Expression): is a lhs or rhs operator
      other_str (str): ``other`` in the appropriate string form
      rhs (bool):  is ``other`` on the RHS

    Returns:
      str: possibly bracketed other_str
    """
    if isinstance(other, Operator):
      if _PRECEDENCE.get(self.operator, -1) > _PRECEDENCE.get(
          other.operator, -1):
        return f'({other_str})'
      if rhs and _PRECEDENCE.get(self.operator, -1) == _PRECEDENCE.get(
          other.operator, -1):
        return f'({other_str})'
    return other_str

  def ToPerfJson(self):
    return (f'{self.Bracket(self.lhs, self.lhs.ToPerfJson())} {self.operator} '
            f'{self.Bracket(self.rhs, self.rhs.ToPerfJson(), True)}')

  def ToPython(self):
    return (f'{self.Bracket(self.lhs, self.lhs.ToPython())} {self.operator} '
            f'{self.Bracket(self.rhs, self.rhs.ToPython(), True)}')

  def Simplify(self) -> Expression:
    lhs = self.lhs.Simplify()
    rhs = self.rhs.Simplify()
    if isinstance(lhs, Constant) and isinstance(rhs, Constant):
      l = decimal.Decimal(lhs.value)
      r = decimal.Decimal(rhs.value)
      if self.operator == '|':
        return Constant(0 if l == 0 and r == 0 else 1)
      if self.operator == '&':
        return Constant(1 if l != 0 and r != 0 else 0)
      if self.operator == '^':
        return Constant(1 if (l == 0) != (r == 0) else 0)
      if self.operator == '<':
        return Constant(1 if l < r else 0)
      if self.operator == '>':
        return Constant(1 if l > r else 0)
      if self.operator == '+':
        return Constant(l + r)
      if self.operator == '-':
        return Constant(l - r)
      if self.operator == '*':
        return Constant(l * r)
      if self.operator == '/' and r != 0:
        return Constant(l / r)
      if self.operator == '%' and int(r) != 0:
        li, ri = int(l), int(r)
        # Match C integer remainder (truncating toward zero) used by perf's expr.y.
        return Constant(li - int(li / ri) * ri)

    if isinstance(lhs, Constant):
      if self.operator in ('+', '|') and lhs.value == '0':
        return rhs

      if self.operator == '*' and lhs.value == '0':
        return Constant(0)

      if self.operator == '*' and lhs.value == '1':
        return rhs

    if isinstance(rhs, Constant):
      if self.operator in ('+', '|') and rhs.value == '0':
        return lhs

      if self.operator == '*' and rhs.value == '0':
        return Constant(0)

      if self.operator == '*' and rhs.value == '1':
        return lhs

    return Operator(self.operator, lhs, rhs)

  def HasExperimentalEvents(self) -> bool:
    return self.lhs.HasExperimentalEvents() or self.rhs.HasExperimentalEvents()

  def Equals(self, other: Expression) -> bool:
    if isinstance(other, Operator):
      return self.operator == other.operator and self.lhs.Equals(
          other.lhs) and self.rhs.Equals(other.rhs)
    return False

  def Substitute(self, name: str, expression: Expression) -> Expression:
    if self.Equals(expression):
      return Event(name)
    lhs = self.lhs.Substitute(name, expression)
    rhs = self.rhs.Substitute(name, expression)
    return Operator(self.operator, lhs, rhs)


class Select(Expression):
  """Represents a select ternary in the parse tree."""

  def __init__(self, true_val: Union[int, float, Expression],
               cond: Union[int, float, Expression],
               false_val: Union[int, float, Expression]):
    self.true_val = _Constify(true_val)
    self.cond = _Constify(cond)
    self.false_val = _Constify(false_val)

  def ToPerfJson(self):
    true_str = self.true_val.ToPerfJson()
    cond_str = self.cond.ToPerfJson()
    false_str = self.false_val.ToPerfJson()
    return f'({true_str} if {cond_str} else {false_str})'

  def ToPython(self):
    return (f'Select({self.true_val.ToPython()}, {self.cond.ToPython()}, '
            f'{self.false_val.ToPython()})')

  def Simplify(self) -> Expression:
    cond = self.cond.Simplify()
    true_val = self.true_val.Simplify()
    false_val = self.false_val.Simplify()
    if isinstance(cond, Constant):
      return false_val if cond.value == '0' else true_val

    if true_val.Equals(false_val):
      return true_val

    return Select(true_val, cond, false_val)

  def HasExperimentalEvents(self) -> bool:
    return (self.cond.HasExperimentalEvents() or self.true_val.HasExperimentalEvents() or
            self.false_val.HasExperimentalEvents())

  def Equals(self, other: Expression) -> bool:
    if isinstance(other, Select):
      return self.cond.Equals(other.cond) and self.false_val.Equals(
          other.false_val) and self.true_val.Equals(other.true_val)
    return False

  def Substitute(self, name: str, expression: Expression) -> Expression:
    if self.Equals(expression):
      return Event(name)
    true_val = self.true_val.Substitute(name, expression)
    cond = self.cond.Substitute(name, expression)
    false_val = self.false_val.Substitute(name, expression)
    return Select(true_val, cond, false_val)


class Function(Expression):
  """A function in an expression like min, max, d_ratio."""

  def __init__(self,
               fn: str,
               lhs: Union[int, float, Expression],
               rhs: Optional[Union[int, float, Expression]] = None):
    self.fn = fn
    self.lhs = _Constify(lhs)
    self.rhs = None
    if rhs is not None:
      self.rhs = _Constify(rhs)

  def ToPerfJson(self):
    if self.rhs:
      return f'{self.fn}({self.lhs.ToPerfJson()}, {self.rhs.ToPerfJson()})'
    return f'{self.fn}({self.lhs.ToPerfJson()})'

  def ToPython(self):
    if self.rhs:
      return f'{self.fn}({self.lhs.ToPython()}, {self.rhs.ToPython()})'
    return f'{self.fn}({self.lhs.ToPython()})'

  def Simplify(self) -> Expression:
    lhs = self.lhs.Simplify()
    rhs = self.rhs.Simplify() if self.rhs else None
    if isinstance(lhs, Constant) and isinstance(rhs, Constant):
      l = decimal.Decimal(lhs.value)
      r = decimal.Decimal(rhs.value)
      if self.fn == 'd_ratio':
        if r == 0:
          return Constant(0)
        return Constant(l / r)
      if self.fn == 'min':
        return lhs if l <= r else rhs
      if self.fn == 'max':
        return lhs if l >= r else rhs

    return Function(self.fn, lhs, rhs)

  def HasExperimentalEvents(self) -> bool:
    return (self.lhs.HasExperimentalEvents() or
            (self.rhs is not None and self.rhs.HasExperimentalEvents()))

  def Equals(self, other: Expression) -> bool:
    if isinstance(other, Function):
      result = self.fn == other.fn and self.lhs.Equals(other.lhs)
      if self.rhs is None or other.rhs is None:
        return result and self.rhs is other.rhs
      return result and self.rhs.Equals(other.rhs)
    return False

  def Substitute(self, name: str, expression: Expression) -> Expression:
    if self.Equals(expression):
      return Event(name)
    lhs = self.lhs.Substitute(name, expression)
    rhs = None
    if self.rhs:
      rhs = self.rhs.Substitute(name, expression)
    return Function(self.fn, lhs, rhs)


def _FixEscapes(s: str) -> str:
  s = re.sub(r'([^\\]),', r'\1\\,', s)
  return re.sub(r'([^\\])=', r'\1\\=', s)


class Event(Expression):
  """An event in an expression."""

  def __init__(self, *args: str):
    error = ""
    CheckEveryEvent(*args)
    for name in args:
      if CheckEvent(name):
        self.name = _FixEscapes(name)
        return
      if error:
        error += " or " + name
      else:
        error = name
    raise ValueError(f"No event {error} in:\n{all_events}")

  def HasExperimentalEvents(self) -> bool:
    return IsExperimentalEvent(self.name)

  def ToPerfJson(self):
    result = re.sub('/', '@', _FixEscapes(self.name))
    return result

  def ToPython(self):
    return f'Event(r"{self.name}")'

  def Simplify(self) -> Expression:
    return self

  def Equals(self, other: Expression) -> bool:
    return isinstance(other, Event) and self.name == other.name

  def Substitute(self, name: str, expression: Expression) -> Expression:
    return self


class MetricRef(Expression):
  """A metric reference in an expression."""

  def __init__(self, name: str):
    self.name = _FixEscapes(name)

  def ToPerfJson(self):
    return self.name

  def ToPython(self):
    return f'MetricRef(r"{self.name}")'

  def Simplify(self) -> Expression:
    return self

  def HasExperimentalEvents(self) -> bool:
    return False

  def Equals(self, other: Expression) -> bool:
    return isinstance(other, MetricRef) and self.name == other.name

  def Substitute(self, name: str, expression: Expression) -> Expression:
    return self


class Constant(Expression):
  """A constant within the expression tree."""

  def __init__(self, value: Union[float, str, decimal.Decimal]):
    ctx = decimal.Context()
    ctx.prec = 20
    dec = ctx.create_decimal(repr(value) if isinstance(value, float) else value)
    if dec == 0:
      dec = decimal.Decimal(0)
    self.value = dec.normalize().to_eng_string()
    self.value = self.value.replace('+', '')
    self.value = self.value.replace('E', 'e')

  def ToPerfJson(self):
    return self.value

  def ToPython(self):
    return f'Constant({self.value})'

  def Simplify(self) -> Expression:
    return self

  def HasExperimentalEvents(self) -> bool:
    return False

  def Equals(self, other: Expression) -> bool:
    return isinstance(other, Constant) and self.value == other.value

  def Substitute(self, name: str, expression: Expression) -> Expression:
    return self


class Literal(Expression):
  """A runtime literal within the expression tree."""

  def __init__(self, value: str):
    self.value = value

  def ToPerfJson(self):
    return self.value

  def ToPython(self):
    return f'Literal({self.value})'

  def Simplify(self) -> Expression:
    return self

  def HasExperimentalEvents(self) -> bool:
    return False

  def Equals(self, other: Expression) -> bool:
    return isinstance(other, Literal) and self.value == other.value

  def Substitute(self, name: str, expression: Expression) -> Expression:
    return self


def min(lhs: Union[int, float, Expression], rhs: Union[int, float,
                                                       Expression]) -> Function:
  # pylint: disable=redefined-builtin
  # pylint: disable=invalid-name
  return Function('min', lhs, rhs)


def max(lhs: Union[int, float, Expression], rhs: Union[int, float,
                                                       Expression]) -> Function:
  # pylint: disable=redefined-builtin
  # pylint: disable=invalid-name
  return Function('max', lhs, rhs)


def d_ratio(lhs: Union[int, float, Expression],
            rhs: Union[int, float, Expression]) -> Function:
  # pylint: disable=redefined-builtin
  # pylint: disable=invalid-name
  return Function('d_ratio', lhs, rhs)


def source_count(event: Event) -> Function:
  # pylint: disable=redefined-builtin
  # pylint: disable=invalid-name
  return Function('source_count', event)


def aggr_nr(event: Event) -> Function:
  # pylint: disable=invalid-name
  return Function('aggr_nr', event)


def has_event(event: Event) -> Function:
  # pylint: disable=redefined-builtin
  # pylint: disable=invalid-name
  return Function('has_event', event)

def strcmp_cpuid_str(cpuid: Event) -> Function:
  # pylint: disable=redefined-builtin
  # pylint: disable=invalid-name
  return Function('strcmp_cpuid_str', cpuid)

class Metric:
  """An individual metric that will specifiable on the perf command line."""
  groups: Set[str]
  expr: Expression
  scale_unit: str
  constraint: MetricConstraint
  threshold: Optional[Expression]

  def __init__(self,
               name: str,
               description: str,
               expr: Expression,
               scale_unit: str,
               constraint: MetricConstraint = MetricConstraint.GROUPED_EVENTS,
               threshold: Optional[Expression] = None):
    self.name = name
    self.description = description
    self.expr = expr.Simplify()
    if self.expr.HasExperimentalEvents():
      self.description += " (metric should be considered experimental as it contains experimental events)."
    # Workraound valid_only_metric hiding certain metrics based on unit.
    scale_unit = scale_unit.replace('/sec', ' per sec')
    if scale_unit[0].isdigit():
      self.scale_unit = scale_unit
    else:
      self.scale_unit = f'1{scale_unit}'
    self.constraint = constraint
    self.threshold = threshold
    self.groups = set()

  def __lt__(self, other):
    """Sort order."""
    if self.name != other.name:
      return self.name < other.name
    if not self.expr.Equals(other.expr):
      return self.expr.ToPerfJson() < other.expr.ToPerfJson()
    return self.description < other.description

  def AddToMetricGroup(self, group):
    """Callback used when being added to a MetricGroup."""
    if group.name:
      self.groups.add(group.name)

  def Flatten(self) -> Set['Metric']:
    """Return a leaf metric."""
    return set([self])

  def ToPerfJson(self) -> Dict[str, str]:
    """Return as dictionary for Json generation."""
    result = {
        'MetricName': self.name,
        'MetricGroup': ';'.join(sorted(self.groups)),
        'BriefDescription': self.description,
        'MetricExpr': self.expr.ToPerfJson(),
        'ScaleUnit': self.scale_unit
    }
    if self.constraint != MetricConstraint.GROUPED_EVENTS:
      result['MetricConstraint'] = self.constraint.name
    if self.threshold:
      result['MetricThreshold'] = self.threshold.ToPerfJson()

    return result

  def ToMetricGroupDescriptions(self, _root: bool = True) -> Dict[str, str]:
    return {}

class MetricGroup:
  """A group of metrics.

  Metric groups may be specificd on the perf command line, but within
  the json they aren't encoded. Metrics may be in multiple groups
  which can facilitate arrangements similar to trees.
  """

  def __init__(self, name: str,
               metric_list: Sequence[Union[Optional[Metric], Optional['MetricGroup']]],
               description: Optional[str] = None):
    self.name = name
    self.metric_list = []
    self.description = description
    for metric in metric_list:
      if metric:
        self.metric_list.append(metric)
        metric.AddToMetricGroup(self)

  def AddToMetricGroup(self, group):
    """Callback used when a MetricGroup is added into another."""
    for metric in self.metric_list:
      metric.AddToMetricGroup(group)

  def Flatten(self) -> Set[Metric]:
    """Returns a set of all leaf metrics."""
    result: Set[Metric] = set()
    for x in self.metric_list:
      result = result.union(x.Flatten())

    return result

  def ToPerfJson(self) -> List[Dict[str, str]]:
    result = []
    for x in sorted(self.Flatten()):
      result.append(x.ToPerfJson())
    return result

  def ToMetricGroupDescriptions(self, _root: bool = True) -> Dict[str, str]:
    result = {self.name: self.description} if self.description else {}
    for x in self.metric_list:
      result.update(x.ToMetricGroupDescriptions(False))
    return result

  def __str__(self) -> str:
    return str(self.ToPerfJson())


def JsonEncodeMetric(x: MetricGroup):
  class MetricJsonEncoder(json.JSONEncoder):
    """Special handling for Metric objects."""

    def default(self, o):
      if isinstance(o, Metric) or isinstance(o, MetricGroup):
        return o.ToPerfJson()
      return json.JSONEncoder.default(self, o)

  return json.dumps(x, indent=2, cls=MetricJsonEncoder)


def JsonEncodeMetricGroupDescriptions(x: MetricGroup):
  return json.dumps(x.ToMetricGroupDescriptions(), indent=2)


def _atomic_write_text(path: str, content: str) -> None:
  """Write content to path atomically via a sibling temporary file."""
  tmp_path = f'{path}.tmp.{os.getpid()}'
  try:
    with open(tmp_path, 'w', encoding='utf-8') as f:
      f.write(content)
    os.replace(tmp_path, path)
  except BaseException:
    if os.path.exists(tmp_path):
      os.unlink(tmp_path)
    raise


def WriteMetricsOutput(output_dir: str, rel_model_dir: str,
                       all_metrics: MetricGroup) -> None:
  """Write extra-metrics.json and extra-metricgroups.json for a model."""
  model_out = os.path.join(output_dir, rel_model_dir)
  os.makedirs(model_out, exist_ok=True)
  _atomic_write_text(os.path.join(model_out, 'extra-metrics.json'),
                     JsonEncodeMetric(all_metrics) + '\n')
  _atomic_write_text(os.path.join(model_out, 'extra-metricgroups.json'),
                     JsonEncodeMetricGroupDescriptions(all_metrics) + '\n')


class _RewriteIfExpToSelect(ast.NodeTransformer):
  """Transformer to convert if-else nodes to Select expressions."""

  def visit_IfExp(self, node):
    # pylint: disable=invalid-name
    self.generic_visit(node)
    call = ast.Call(
        func=ast.Name(id='Select', ctx=ast.Load()),
        args=[node.body, node.test, node.orelse],
        keywords=[])
    ast.copy_location(call, node.test)
    return call


def ParsePerfJson(orig: str) -> Expression:
  """A simple json metric expression decoder.

  Converts a json encoded metric expression by way of python's ast and
  eval routine. First tokens are mapped to Event calls, then
  accidentally converted keywords or literals are mapped to their
  appropriate calls. Python's ast is used to match if-else that can't
  be handled via operator overloading. Finally the ast is evaluated.

  Args:
    orig (str): String to parse.

  Returns:
    Expression: The parsed string.
  """
  # pylint: disable=eval-used
  py = orig.strip()
  # First try to convert everything that looks like a string (event name) into Event(r"EVENT_NAME").
  # This isn't very selective so is followed up by converting some unwanted conversions back again
  py = re.sub(r'([a-zA-Z][^-+/\* \\\(\),]*(?:\\.[^-+/\* \\\(\),]*)*)',
              r'Event(r"\1")', py)
  # If it started with a # it should have been a literal, rather than an event name
  py = re.sub(r'#Event\(r"([^"]*)"\)', r'Literal("#\1")', py)
  # Fix events wrongly broken at a ','
  while True:
    prev_py = py
    py = re.sub(r'Event\(r"([^"]*)"\),Event\(r"([^"]*)"\)', r'Event(r"\1,\2")', py)
    if py == prev_py:
      break
  # Convert accidentally converted hex constants ("0Event(r"xDEADBEEF)"") back to a constant,
  # but keep it wrapped in Event(), otherwise Python drops the 0x prefix and it gets interpreted as
  # a double by the Bison parser
  py = re.sub(r'0Event\(r"[xX]([0-9a-fA-F]*)"\)', r'Event("0x\1")', py)
  # Convert accidentally converted scientific notation constants back
  py = re.sub(r'([0-9]+)Event\(r"(e[0-9]*)"\)', r'\1\2', py)
  # Convert all the known keywords back from events to just the keyword
  keywords = ['if', 'else', 'min', 'max', 'd_ratio', 'source_count', 'aggr_nr', 'has_event', 'strcmp_cpuid_str']
  for kw in keywords:
    py = re.sub(rf'Event\(r"{kw}"\)', kw, py)
  try:
    parsed = ast.parse(py, mode='eval')
  except SyntaxError as e:
    raise SyntaxError(f'Parsing expression:\n{orig}') from e
  _RewriteIfExpToSelect().visit(parsed)
  parsed = ast.fix_missing_locations(parsed)
  return _Constify(eval(compile(parsed, orig, 'eval')))

def RewriteMetricsInTermsOfOthers(metrics: List[Tuple[str, str, Expression]]
                                  )-> Dict[Tuple[str, str], Expression]:
  """Shorten metrics by rewriting in terms of others.

  Args:
    metrics (list): pmus, metric names and their expressions.
  Returns:
    Dict: mapping from a pmu, metric name pair to a shortened expression.
  """
  updates: Dict[Tuple[str, str], Expression] = dict()
  for outer_pmu, outer_name, outer_expression in metrics:
    if outer_pmu is None:
      outer_pmu = 'cpu'
    updated = outer_expression
    while True:
      for inner_pmu, inner_name, inner_expression in metrics:
        if inner_pmu is None:
          inner_pmu = 'cpu'
        if inner_pmu.lower() != outer_pmu.lower():
          continue
        if inner_name.lower() == outer_name.lower():
          continue
        if (inner_pmu, inner_name) in updates:
          inner_expression = updates[(inner_pmu, inner_name)]
        updated = updated.Substitute(inner_name, inner_expression)
      if updated.Equals(outer_expression):
        break
      if (outer_pmu, outer_name) in updates and updated.Equals(updates[(outer_pmu, outer_name)]):
        break
      updates[(outer_pmu, outer_name)] = updated
  return updates
