#!/usr/bin/env python3
# SPDX-License-Identifier: (LGPL-2.1 OR BSD-2-Clause)
import os
import tempfile
import unittest
import metric
from metric import Constant
from metric import Event
from metric import Expression
from metric import Function
from metric import LoadAllModelEvents
from metric import LoadEvents
from metric import MapfileVendorModels
from metric import ParsePerfJson
from metric import RewriteMetricsInTermsOfOthers


class TestMetricExpressions(unittest.TestCase):

  def test_Operators(self):
    a = Event('a')
    b = Event('b')
    self.assertEqual((a | b).ToPerfJson(), 'a | b')
    self.assertEqual((a ^ b).ToPerfJson(), 'a ^ b')
    self.assertEqual((a & b).ToPerfJson(), 'a & b')
    self.assertEqual((a < b).ToPerfJson(), 'a < b')
    self.assertEqual((a > b).ToPerfJson(), 'a > b')
    self.assertEqual((a + b).ToPerfJson(), 'a + b')
    self.assertEqual((a - b).ToPerfJson(), 'a - b')
    self.assertEqual((a * b).ToPerfJson(), 'a * b')
    self.assertEqual((a / b).ToPerfJson(), 'a / b')
    self.assertEqual((a % b).ToPerfJson(), 'a % b')
    one = Constant(1)
    self.assertEqual((a + one).ToPerfJson(), 'a + 1')

  def test_Brackets(self):
    a = Event('a')
    b = Event('b')
    c = Event('c')
    self.assertEqual((a * b + c).ToPerfJson(), 'a * b + c')
    self.assertEqual((a + b * c).ToPerfJson(), 'a + b * c')
    self.assertEqual(((a + a) + a).ToPerfJson(), 'a + a + a')
    self.assertEqual(((a + b) * c).ToPerfJson(), '(a + b) * c')
    self.assertEqual((a + (b * c)).ToPerfJson(), 'a + b * c')
    self.assertEqual(((a / b) * c).ToPerfJson(), 'a / b * c')
    self.assertEqual((a / (b * c)).ToPerfJson(), 'a / (b * c)')

  def test_ParsePerfJson(self):
    # Based on an example of a real metric.
    before = '(a + b + c + d) / (2 * e)'
    after = before
    self.assertEqual(ParsePerfJson(before).ToPerfJson(), after)

    # Parsing should handle events with '-' in their name. Note, in
    # the json file the '\' are doubled to '\\'.
    before = r'topdown\-fe\-bound / topdown\-slots - 1'
    after = before
    self.assertEqual(ParsePerfJson(before).ToPerfJson(), after)

    # Parsing should handle escaped modifiers. Note, in the json file
    # the '\' are doubled to '\\'.
    before = r'arb@event\=0x81\,umask\=0x1@ + arb@event\=0x84\,umask\=0x1@'
    after = before
    self.assertEqual(ParsePerfJson(before).ToPerfJson(), after)

    # Parsing should handle exponents in numbers.
    before = r'a + 1e12 + b'
    after = before
    self.assertEqual(ParsePerfJson(before).ToPerfJson(), after)

    before = r'a + 3e-12 + b'
    after = before
    self.assertEqual(ParsePerfJson(before).ToPerfJson(), after)

  def test_ParseAggrNr(self):
    before = 'aggr_nr(UNC_CHA_CLOCKTICKS)'
    self.assertEqual(ParsePerfJson(before).ToPerfJson(), before)

    before = 'a / pcu_0@UNC_P_CLOCKTICKS@ * aggr_nr(pcu_0@UNC_P_CLOCKTICKS@)'
    self.assertEqual(ParsePerfJson(before).ToPerfJson(), before)

    before = 'a / (b / aggr_nr(c))'
    self.assertEqual(ParsePerfJson(before).ToPerfJson(), before)

  def test_IfElseTests(self):
    # if-else needs rewriting to Select and back.
    before = r'Event1 if #smt_on else Event2'
    after = f'({before})'
    self.assertEqual(ParsePerfJson(before).ToPerfJson(), after)

    before = r'Event1 if 0 else Event2'
    after = f'({before})'
    self.assertEqual(ParsePerfJson(before).ToPerfJson(), after)

    before = r'Event1 if 1 else Event2'
    after = f'({before})'
    self.assertEqual(ParsePerfJson(before).ToPerfJson(), after)

    # Ensure the select is evaluate last.
    before = r'Event1 + 1 if Event2 < 2 else Event3 + 3'
    after = (r'Select(Event(r"Event1") + Constant(1), Event(r"Event2") < '
             r'Constant(2), Event(r"Event3") + Constant(3))')
    self.assertEqual(ParsePerfJson(before).ToPython(), after)

    before = r'Event1 > 1 if Event2 < 2 else Event3 > 3'
    after = (r'Select(Event(r"Event1") > Constant(1), Event(r"Event2") < '
             r'Constant(2), Event(r"Event3") > Constant(3))')
    self.assertEqual(ParsePerfJson(before).ToPython(), after)

    before = r'min(a + b if c > 1 else c + d, e + f)'
    after = r'min((a + b if c > 1 else c + d), e + f)'
    self.assertEqual(ParsePerfJson(before).ToPerfJson(), after)

    before = r'a if b else c if d else e'
    after = r'(a if b else (c if d else e))'
    self.assertEqual(ParsePerfJson(before).ToPerfJson(), after)

  def test_ToPython(self):
    # pylint: disable=eval-used
    # Based on an example of a real metric.
    before = '(a + b + c + d) / (2 * e)'
    py = ParsePerfJson(before).ToPython()
    after = eval(py).ToPerfJson()
    self.assertEqual(before, after)

  def test_Simplify(self):
    before = '1 + 2 + 3'
    after = '6'
    self.assertEqual(ParsePerfJson(before).Simplify().ToPerfJson(), after)

    before = 'a + 0'
    after = 'a'
    self.assertEqual(ParsePerfJson(before).Simplify().ToPerfJson(), after)

    before = '0 + a'
    after = 'a'
    self.assertEqual(ParsePerfJson(before).Simplify().ToPerfJson(), after)

    before = 'a | 0'
    after = 'a'
    self.assertEqual(ParsePerfJson(before).Simplify().ToPerfJson(), after)

    before = '0 | a'
    after = 'a'
    self.assertEqual(ParsePerfJson(before).Simplify().ToPerfJson(), after)

    before = 'a * 0'
    after = '0'
    self.assertEqual(ParsePerfJson(before).Simplify().ToPerfJson(), after)

    before = '0 * a'
    after = '0'
    self.assertEqual(ParsePerfJson(before).Simplify().ToPerfJson(), after)

    before = 'a * 1'
    after = 'a'
    self.assertEqual(ParsePerfJson(before).Simplify().ToPerfJson(), after)

    before = '1 * a'
    after = 'a'
    self.assertEqual(ParsePerfJson(before).Simplify().ToPerfJson(), after)

    before = 'a if 0 else b'
    after = 'b'
    self.assertEqual(ParsePerfJson(before).Simplify().ToPerfJson(), after)

    before = 'a if 1 else b'
    after = 'a'
    self.assertEqual(ParsePerfJson(before).Simplify().ToPerfJson(), after)

    before = 'a if b else a'
    after = 'a'
    self.assertEqual(ParsePerfJson(before).Simplify().ToPerfJson(), after)

    # Constant folding for non-add/sub operators and simplified lhs.
    self.assertEqual((Constant(2) * Constant(3)).Simplify().ToPerfJson(), '6')
    self.assertEqual((Constant(6) / Constant(4)).Simplify().ToPerfJson(), '1.5')
    self.assertEqual((Constant(7) % Constant(4)).Simplify().ToPerfJson(), '3')
    self.assertEqual((Constant(1) < Constant(2)).Simplify().ToPerfJson(), '1')
    self.assertEqual((Constant(1) > Constant(2)).Simplify().ToPerfJson(), '0')
    self.assertEqual((Constant(2) & Constant(3)).Simplify().ToPerfJson(), '1')
    self.assertEqual((Constant(2) & Constant(0)).Simplify().ToPerfJson(), '0')
    self.assertEqual((Constant(0) | Constant(5)).Simplify().ToPerfJson(), '1')
    self.assertEqual((Constant(2) ^ Constant(3)).Simplify().ToPerfJson(), '0')
    self.assertEqual((Constant(2) ^ Constant(0)).Simplify().ToPerfJson(), '1')
    self.assertEqual((Constant(1) / Constant(0)).Simplify().ToPerfJson(), '1 / 0')
    self.assertEqual(ParsePerfJson('(0 if 1 else b) + a').Simplify().ToPerfJson(), 'a')
    self.assertEqual(ParsePerfJson('(1 if 1 else b) * a').Simplify().ToPerfJson(), 'a')

    # Constant folding in Function.Simplify().
    self.assertEqual(ParsePerfJson('d_ratio(6, 4)').Simplify().ToPerfJson(), '1.5')
    self.assertEqual(ParsePerfJson('d_ratio(6, 0)').Simplify().ToPerfJson(), '0')
    self.assertEqual(ParsePerfJson('min(3, 5)').Simplify().ToPerfJson(), '3')
    self.assertEqual(ParsePerfJson('max(3, 5)').Simplify().ToPerfJson(), '5')

  def test_FunctionEquals(self):
    f1 = Function('f', Event('a'))
    f2 = Function('f', Event('a'), Event('b'))
    self.assertFalse(f1.Equals(f2))
    self.assertFalse(f2.Equals(f1))
    self.assertTrue(f1.Equals(Function('f', Event('a'))))
    self.assertTrue(f2.Equals(Function('f', Event('a'), Event('b'))))

  def test_RewriteMetricsInTermsOfOthers(self):
    Expression.__eq__ = lambda e1, e2: e1.Equals(e2)
    before = [('cpu', 'm1', ParsePerfJson('a + b + c + d')),
              ('cpu', 'm2', ParsePerfJson('a + b + c'))]
    after = {('cpu', 'm1'): ParsePerfJson('m2 + d')}
    self.assertEqual(RewriteMetricsInTermsOfOthers(before), after)
    Expression.__eq__ = None

  def test_MapfileVendorScoping(self):
    with tempfile.TemporaryDirectory() as tmp:
      x86 = os.path.join(tmp, 'x86')
      for d in ('amdzen1', 'amdzen2', 'skylake', 'icelake'):
        os.makedirs(os.path.join(x86, d))
      with open(os.path.join(x86, 'mapfile.csv'), 'w', encoding='utf-8') as f:
        f.write('Family-model,Version,Filename,EventType\n')
        f.write('AuthenticAMD-23-01,v1,amdzen1,core\n')
        f.write('AuthenticAMD-23-31,v1,amdzen2,core\n')
        f.write('GenuineIntel-6-4E,v1,skylake,core\n')
        f.write('GenuineIntel-6-6A,v1,icelake,core\n')
      with open(os.path.join(x86, 'amdzen1', 'core.json'), 'w', encoding='utf-8') as f:
        f.write('[{"EventName": "AMD_EVT_1", "Unit": "amd_pmu", "Experimental": "1"}]\n')
      with open(os.path.join(x86, 'amdzen2', 'core.json'), 'w', encoding='utf-8') as f:
        f.write('[{"EventName": "AMD_EVT_2"}]\n')
      with open(os.path.join(x86, 'skylake', 'core.json'), 'w', encoding='utf-8') as f:
        f.write('[{"EventName": "INTEL_EVT_1", "Unit": "intel_pmu"}]\n')
      with open(os.path.join(x86, 'icelake', 'core.json'), 'w', encoding='utf-8') as f:
        f.write('[{"EventName": "INTEL_EVT_2"}]\n')

      self.assertEqual(MapfileVendorModels(x86, 'amdzen1'), ['amdzen1', 'amdzen2'])
      self.assertEqual(MapfileVendorModels(x86, 'skylake'), ['icelake', 'skylake'])
      self.assertEqual(LoadAllModelEvents(x86, 'amdzen1'), {'AMD_EVT_1', 'AMD_EVT_2'})
      self.assertEqual(LoadAllModelEvents(x86, 'skylake'), {'INTEL_EVT_1', 'INTEL_EVT_2'})

      arm64 = os.path.join(tmp, 'arm64')
      for d in ('arm/neoverse-n1', 'arm/neoverse-v1', 'ampere/ampereone'):
        os.makedirs(os.path.join(arm64, d))
      with open(os.path.join(arm64, 'mapfile.csv'), 'w', encoding='utf-8') as f:
        f.write('MIDR,Version,JSON/file/pathname,Type\n')
        f.write('0x410fd0c0,v1,arm/neoverse-n1,core\n')
        f.write('0x410fd400,v1,arm/neoverse-v1,core\n')
        f.write('0xc00fac30,v1,ampere/ampereone,core\n')
      self.assertEqual(
          MapfileVendorModels(arm64, 'arm/neoverse-n1'),
          ['arm/neoverse-n1', 'arm/neoverse-v1'])

      saved = (metric.all_events, metric.all_events_all_models,
               set(metric.all_pmus), set(metric.experimental_events))
      try:
        LoadEvents(os.path.join(x86, 'amdzen1'))
        self.assertIn('AMD_EVT_2', metric.all_events_all_models)
        self.assertNotIn('INTEL_EVT_1', metric.all_events_all_models)
        self.assertIn('amd_pmu', metric.all_pmus)
        self.assertIn('AMD_EVT_1', metric.experimental_events)

        LoadEvents(os.path.join(x86, 'skylake'))
        self.assertIn('INTEL_EVT_2', metric.all_events_all_models)
        self.assertNotIn('AMD_EVT_1', metric.all_events_all_models)
        self.assertNotIn('amd_pmu', metric.all_pmus)
        self.assertIn('intel_pmu', metric.all_pmus)
        self.assertEqual(metric.experimental_events, set())
      finally:
        metric.all_events, metric.all_events_all_models = saved[0], saved[1]
        metric.all_pmus.clear()
        metric.all_pmus.update(saved[2])
        metric.experimental_events.clear()
        metric.experimental_events.update(saved[3])

if __name__ == '__main__':
  unittest.main()
