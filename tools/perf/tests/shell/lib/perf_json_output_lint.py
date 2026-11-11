#!/usr/bin/python
# SPDX-License-Identifier: (LGPL-2.1 OR BSD-2-Clause)
# Basic sanity check of perf JSON output as specified in the man page.

import argparse
import sys
import json

ap = argparse.ArgumentParser()
ap.add_argument('--no-args', action='store_true')
ap.add_argument('--interval', action='store_true')
ap.add_argument('--system-wide-no-aggr', action='store_true')
ap.add_argument('--system-wide', action='store_true')
ap.add_argument('--event', action='store_true')
ap.add_argument('--per-core', action='store_true')
ap.add_argument('--per-thread', action='store_true')
ap.add_argument('--per-cache', action='store_true')
ap.add_argument('--per-cluster', action='store_true')
ap.add_argument('--per-die', action='store_true')
ap.add_argument('--per-node', action='store_true')
ap.add_argument('--per-socket', action='store_true')
ap.add_argument('--metric-only', action='store_true')
ap.add_argument('--file', default=None)
args = ap.parse_args()

if args.file:
  with open(args.file, encoding='utf-8') as f:
    Lines = f.readlines()
else:
  Lines = sys.stdin.readlines()

def isfloat(num):
  try:
    float(num)
    return True
  except ValueError:
    return False


def isint(num):
  try:
    int(num)
    return True
  except ValueError:
    return False

def is_counter_value(num):
  return isfloat(num) or num == '<not counted>' or num == '<not supported>'

def is_metric_value(num):
  return isfloat(num) or num == 'none'

def check_json_output(expected_count):
  checks = {
      'counters': isfloat,
      'core': lambda x: True,
      'counter-value': is_counter_value,
      'cgroup': lambda x: True,
      'cpu': isint,
      'cache': lambda x: True,
      'cluster': lambda x: True,
      'die': lambda x: True,
      'event': lambda x: True,
      'event-runtime': isfloat,
      'interval': isfloat,
      'metric-unit': lambda x: True,
      'metric-value': is_metric_value,
      'metric-threshold': lambda x: x in ['unknown', 'good', 'less good', 'nearly bad', 'bad'],
      'metricgroup': lambda x: True,
      'node': lambda x: True,
      'pcnt-running': isfloat,
      'pmu': lambda x: True,
      'socket': lambda x: True,
      'thread': lambda x: True,
      'unit': lambda x: True,
  }
  json_input = '[\n' + ','.join(Lines) + '\n]'
  for item in json.loads(json_input):
    if expected_count:
      count = len(item)
      if count not in expected_count and count >= 1 and count <= 7 and 'metric-value' in item:
        # Events that generate >1 metric may have isolated metric
        # values and possibly other prefixes like interval, core,
        # counters, or event-runtime/pcnt-running from multiplexing.
        pass
      elif count not in expected_count and count >= 1 and count <= 5 and 'metricgroup' in item:
        pass
      elif count - 1 in expected_count and 'metric-threshold' in item:
          pass
      elif count in expected_count and 'insn per cycle' in item:
          pass
      elif count not in expected_count:
        raise RuntimeError(f'wrong number of fields. counted {count} expected {expected_count}'
                           f' in \'{item}\'')
    for key, value in item.items():
      if key not in checks:
        if args.metric_only:
          continue
        raise RuntimeError(f'Unexpected key: key={key} value={value}')
      if not checks[key](value):
        raise RuntimeError(f'Check failed for: key={key} value={value}')


try:
  if args.no_args or args.system_wide or args.event:
    expected_items = [5, 7]
  elif args.interval or args.per_thread or args.system_wide_no_aggr:
    expected_items = [6, 8]
  elif args.per_core or args.per_socket or args.per_node or args.per_die or args.per_cluster or args.per_cache:
    expected_items = [7, 9]
  elif args.metric_only:
    expected_items = [1, 2]
  else:
    # If no option is specified, don't check the number of items.
    expected_items = []
  check_json_output(expected_items)
except:
  print('Test failed for input:\n' + '\n'.join(Lines))
  raise
