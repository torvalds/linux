#!/usr/bin/env python3
# SPDX-License-Identifier: (LGPL-2.1 OR BSD-2-Clause)
"""Convert directories of JSON events to C code."""
import argparse
import collections
import csv
import importlib
import json
import metric
import os
import sys
from typing import (Callable, Dict, NamedTuple, Optional, Sequence, Set, TextIO,
                    Tuple)

# Global command line arguments.
_args: Optional[argparse.Namespace] = None
# List of regular event tables.
_event_tables: list[str] = []
# List of event tables generated from "/sys" directories.
_sys_event_tables: list[str] = []
# List of regular metric tables.
_metric_tables: list[str] = []
# List of metric tables generated from "/sys" directories.
_sys_metric_tables: list[str] = []
# Mapping between sys event table names and sys metric table names.
_sys_event_table_to_metric_table_mapping: Dict[str, str] = {}
# Map from an event name to an architecture standard
# JsonEvent. Architecture standard events are in json files in the top
# f'{_args.starting_dir}/{_args.arch}' directory.
_arch_std_events: Dict[str, "JsonEvent"] = {}
# The ELF machine of the CPUIDs in each architecture's mapfile.csv.
_arch_e_machine: Dict[str, str] = {
    'arm64': 'EM_AARCH64',
    'nds32': 'EM_NDS32',
    'powerpc': 'EM_PPC64',
    'riscv': 'EM_RISCV',
    's390': 'EM_S390',
    'x86': 'EM_X86_64',
}
# Events to write out when the table is closed
_pending_events: list["JsonEvent"] = []
# Name of events table to be written out
_pending_events_tblname: Optional[str] = None
# Metrics to write out when the table is closed
_pending_metrics: list["JsonEvent"] = []
# Name of metrics table to be written out
_pending_metrics_tblname: Optional[str] = None
# Global BigCString shared by all structures.
_bcs: "BigCString"
# Map from metric table name (e.g. 'pmu_metrics__skylake') to its
# metric group name -> description map.
_metricgroups: Dict[str, Dict[bytes, bytes]] = collections.defaultdict(dict)
# Map from metric table name to the emitted C symbol name of its
# deduplicated metricgroup array.
_metricgroup_tables: Dict[str, str] = {}
# Order specific JsonEvent attributes will be visited.
_json_event_attributes = [
    # cmp_sevent related attributes.
    'name', 'topic', 'desc',
    # Seems useful, put it early.
    'event',
    # Short things in alphabetical order.
    'compat', 'deprecated', 'perpkg', 'unit',
    # Retirement latency specific to Intel granite rapids currently.
    'retirement_latency_mean', 'retirement_latency_min',
    'retirement_latency_max',
    # Longer things (the last won't be iterated over during decompress).
    'long_desc'
]

# Attributes that are in pmu_metric rather than pmu_event.
_json_metric_attributes = [
    'metric_name', 'metric_group', 'metric_expr', 'metric_threshold',
    'desc', 'long_desc', 'unit', 'compat', 'metricgroup_no_group',
    'default_metricgroup_name', 'aggr_mode', 'event_grouping',
    'default_show_events'
]
# Attributes that are bools or enum int values, encoded as '0', '1',...
_json_enum_attributes = ['aggr_mode', 'deprecated', 'event_grouping', 'perpkg',
                         'default_show_events']
# Keys a table under arch/ may carry.  jevents.py takes the fields it wants by
# name and drops the rest without a word, so a key that is spelled differently
# is only visible as a field that went missing; a table carrying anything else
# is an error.  The list holds the keys jevents.py reads, plus the ones the
# tables carry and it does not read: Counter, CountersNumFixed and
# CountersNumGeneric (read by nothing) and Experimental (read by metric.py).
_valid_keys: Set[str] = {
    'AggregationMode', 'AnyThread', 'ArchStdEvent', 'BriefDescription',
    'Compat', 'ConfigCode', 'Counter', 'CounterMask',
    'CountersNumFixed', 'CountersNumGeneric', 'Data_LA', 'DefaultMetricgroupName',
    'DefaultShowEvents', 'Deprecated', 'EdgeDetect', 'EnAllCores',
    'EnAllSlices', 'Errata', 'EventCode', 'EventidCode',
    'EventName', 'Experimental', 'ExtSel', 'FCMask',
    'Filter', 'Invert', 'LegacyCacheCode', 'LegacyConfigCode',
    'MetricConstraint', 'MetricExpr', 'MetricGroup', 'MetricgroupNoGroup',
    'MetricName', 'MetricThreshold', 'MSRIndex', 'MSRValue',
    'NodeType', 'PEBS', 'PerPkg', 'PortMask',
    'PublicDescription', 'RdWrMask', 'RetirementLatencyMax', 'RetirementLatencyMean',
    'RetirementLatencyMin', 'SampleAfterValue', 'ScaleUnit', 'SliceId',
    'ThreadMask', 'UMask', 'Unit',
}


def _parents_match_model(parents: Sequence[str], model_arg: str) -> bool:
  """Return True if directory components match the --model filter."""
  if model_arg == 'all':
    return True
  models = model_arg.split(',')
  check_depth = models[0].count('/')
  if len(parents) <= check_depth:
    return True
  prefix = '/'.join(parents[:check_depth + 1])
  return 'test' in prefix or 'common' in prefix or prefix in models


def file_name_to_table_name(prefix: str, parents: Sequence[str],
                            dirname: str) -> str:
  """Generate a C table name from directory names."""
  tblname = prefix
  for p in parents:
    tblname += '_' + p
  tblname += '_' + dirname
  return tblname.replace('-', '_')


_C_ESCAPE_TABLE = str.maketrans({
    '\\': '\\\\',
    '"': '\\"',
    '\n': '\\n',
    '\r': '\\r',
    '\t': '\\t',
    **{chr(c): f'\\{c:03o}' for c in range(32) if chr(c) not in ('\n', '\r', '\t')},
    chr(127): '\\177',
})


_BYTE_TO_C_OCTAL = tuple(
    chr(b) if 32 <= b <= 126 and b not in (0x22, 0x3f, 0x5c) else f'\\{b:03o}'
    for b in range(256)
)

# Block-indexed string compression splits BigCString into ~8 KiB record-aligned
# blocks compressed independently (often with a shared preset/trained
# dictionary) so pmu_events__get_string() only decompresses touched blocks on
# demand rather than decompressing all architectures/models upfront.
# Each uint32_t offset is encoded as (block_id << 16) | sub_offset:
# - low 16 bits hold the intra-block byte offset (0..65535)
# - high 16 bits hold the block index (0..65535)
_BIG_C_STRING_BLOCK_SHIFT = 16
# 8 KiB sits at the knee of the compression vs. random-access curve: smaller
# blocks (1-4 KiB) pay 22-128% more .rodata for per-block entropy headers and
# index entries, while larger blocks (16-64 KiB) yield diminishing compression
# gains (<15%) at 2-8x higher decompression CPU and heap page-fault cost per
# O(log N) binary-search probe, and 8 KiB leaves ample headroom below 64 KiB
# so multi-KiB records never need splitting across blocks.
_BIG_C_STRING_TARGET_BLOCK_SIZE = 8192


def bytes_to_c_literal(b: bytes) -> str:
  """Convert UTF-8 bytes (with NUL terminators) to a C string literal body."""
  return b.decode('utf-8').translate(_C_ESCAPE_TABLE)


def write_c_octal_array(out_file: TextIO, name: str, data: bytes) -> None:
  """Emit a static const unsigned char array initialized as octal string literals."""
  out_file.write(f'static const unsigned char {name}[] =\n')
  if not data:
    out_file.write('\t"";\n')
    return
  for i in range(0, len(data), 64):
    chunk = data[i:i + 64]
    escaped = ''.join(_BYTE_TO_C_OCTAL[b] for b in chunk)
    out_file.write(f'\t"{escaped}"\n')
  out_file.write(';\n')


class CompressedStringOutput(NamedTuple):
  """Artifacts produced by a block compression backend for pmu-events-string.c."""
  name: str
  c_headers: Sequence[str]
  compressed_blocks: Sequence[bytes]
  extra_c_decls: str
  decompress_c_fn: str
  cleanup_c_stmt: str = ''


def _build_zlib_dict(blocks: Sequence[bytes], max_dict_bytes: int = 32768) -> bytes:
  """Build up to a 32 KiB preset Deflate dictionary from frequent substrings."""
  counts: Dict[bytes, int] = collections.Counter()
  for block in blocks:
    for field in block.split(b'\x00'):
      if not field:
        continue
      item = field + b'\x00'
      if 4 <= len(item) <= 128:
        counts[item] += 1
      if len(field) > 24:
        words = field.split(b' ')
        for i in range(len(words) - 2):
          phrase = b' '.join(words[i:i + 3]) + b' '
          if 8 <= len(phrase) <= 96:
            counts[phrase] += 1

  scored = [
      ((cnt - 1) * len(tok), tok)
      for tok, cnt in counts.items()
      if cnt >= 3
  ]
  scored.sort(reverse=True)

  selected: list[bytes] = []
  selected_blob = bytearray()
  for _, tok in scored:
    if len(selected_blob) + len(tok) > max_dict_bytes:
      continue
    if tok in selected_blob:
      continue
    selected.append(tok)
    selected_blob.extend(tok)
    if len(selected_blob) >= max_dict_bytes:
      break

  # Deflate assigns shorter distance codes to matches near the end of zdict.
  selected.reverse()
  return b''.join(selected)


def _compress_blocks_zlib(blocks: Sequence[bytes]) -> Optional[CompressedStringOutput]:
  """Compress blocks using stdlib zlib raw Deflate with a preset dictionary."""
  try:
    zlib_mod = importlib.import_module('zlib')
  except ImportError:
    return None

  zdict = _build_zlib_dict(blocks)
  compressed_blocks: list[bytes] = []
  for block in blocks:
    cobj = zlib_mod.compressobj(level=9, wbits=-zlib_mod.MAX_WBITS, zdict=zdict)
    compressed_blocks.append(cobj.compress(block) + cobj.flush())

  dict_lines = [f'#define BIG_C_STRING_ZDICT_LEN {len(zdict)}U\n']
  if zdict:
    dict_lines.append('/* clang-format off */\n')
    dict_lines.append('static const unsigned char big_c_string_zdict[] =\n')
    for i in range(0, len(zdict), 64):
      chunk = zdict[i:i + 64]
      escaped = ''.join(_BYTE_TO_C_OCTAL[b] for b in chunk)
      dict_lines.append(f'\t"{escaped}"\n')
    dict_lines.append(';\n/* clang-format on */\n')
  else:
    dict_lines.append('static const unsigned char big_c_string_zdict[] = "";\n')

  decompress_fn = """static bool decompress_block(const unsigned char *src, uint32_t src_len,
\t\t\t     char *dst, uint32_t dst_len)
{
\tz_stream zs = {
\t\t.next_in = (Bytef *)(uintptr_t)src,
\t\t.avail_in = src_len,
\t\t.next_out = (Bytef *)dst,
\t\t.avail_out = dst_len,
\t};
\tint ret;

\tif (inflateInit2(&zs, -MAX_WBITS) != Z_OK)
\t\treturn false;

\tif (BIG_C_STRING_ZDICT_LEN > 0 &&
\t    inflateSetDictionary(&zs, big_c_string_zdict,
\t\t\t\t BIG_C_STRING_ZDICT_LEN) != Z_OK) {
\t\tinflateEnd(&zs);
\t\treturn false;
\t}

\tret = inflate(&zs, Z_FINISH);
\tinflateEnd(&zs);
\treturn ret == Z_STREAM_END && zs.avail_out == 0;
}
"""
  return CompressedStringOutput(
      name='zlib',
      c_headers=['<zlib.h>'],
      compressed_blocks=compressed_blocks,
      extra_c_decls=''.join(dict_lines),
      decompress_c_fn=decompress_fn,
  )


def _compress_blocks_lzma(blocks: Sequence[bytes]) -> Optional[CompressedStringOutput]:
  """Compress blocks using stdlib lzma raw LZMA2 streams."""
  try:
    lzma_mod = importlib.import_module('lzma')
  except ImportError:
    return None

  dict_size = 1 << _BIG_C_STRING_BLOCK_SHIFT
  filters = [{'id': lzma_mod.FILTER_LZMA2, 'preset': 6, 'dict_size': dict_size}]
  compressed_blocks = [
      lzma_mod.compress(block, format=lzma_mod.FORMAT_RAW, filters=filters)
      for block in blocks
  ]

  decompress_fn = f"""static bool decompress_block(const unsigned char *src, uint32_t src_len,
\t\t\t     char *dst, uint32_t dst_len)
{{
\tlzma_options_lzma opt = {{
\t\t.dict_size = {dict_size}U,
\t\t.preset_dict = NULL,
\t\t.preset_dict_size = 0,
\t}};
\tconst lzma_filter filters[] = {{
\t\t{{ .id = LZMA_FILTER_LZMA2, .options = &opt }},
\t\t{{ .id = LZMA_VLI_UNKNOWN, .options = NULL }},
\t}};
\tsize_t in_pos = 0, out_pos = 0;
\tlzma_ret ret;

\tret = lzma_raw_buffer_decode(filters, NULL, src, &in_pos, src_len,
\t\t\t\t     (uint8_t *)dst, &out_pos, dst_len);
\treturn ret == LZMA_OK && in_pos == src_len && out_pos == dst_len;
}}
"""
  return CompressedStringOutput(
      name='lzma',
      c_headers=['<lzma.h>'],
      compressed_blocks=compressed_blocks,
      extra_c_decls='',
      decompress_c_fn=decompress_fn,
  )


def _zstd_compress_via_ctypes(
    blocks: Sequence[bytes], dict_capacity: int, level: int
) -> Optional[Tuple[Sequence[bytes], bytes, bytes]]:
  """Compress blocks and dictionary via ctypes binding to libzstd."""
  try:
    ctypes = importlib.import_module('ctypes')
    ctypes_util = importlib.import_module('ctypes.util')
    lib_name = ctypes_util.find_library('zstd') or 'libzstd.so.1'
    lib = ctypes.CDLL(lib_name)
  except (ImportError, OSError):
    return None

  c_size_t = ctypes.c_size_t
  c_void_p = ctypes.c_void_p
  c_uint = ctypes.c_uint
  c_int = ctypes.c_int

  try:
    lib.ZSTD_isError.argtypes = [c_size_t]
    lib.ZSTD_isError.restype = c_uint
    lib.ZDICT_isError.argtypes = [c_size_t]
    lib.ZDICT_isError.restype = c_uint
    lib.ZDICT_trainFromBuffer.argtypes = [
        c_void_p, c_size_t, c_void_p, ctypes.POINTER(c_size_t), c_uint
    ]
    lib.ZDICT_trainFromBuffer.restype = c_size_t
    lib.ZSTD_compressBound.argtypes = [c_size_t]
    lib.ZSTD_compressBound.restype = c_size_t
    lib.ZSTD_compress.argtypes = [c_void_p, c_size_t, c_void_p, c_size_t, c_int]
    lib.ZSTD_compress.restype = c_size_t
    lib.ZSTD_createCCtx.argtypes = []
    lib.ZSTD_createCCtx.restype = c_void_p
    lib.ZSTD_freeCCtx.argtypes = [c_void_p]
    lib.ZSTD_freeCCtx.restype = c_size_t
    lib.ZSTD_createCDict.argtypes = [c_void_p, c_size_t, c_int]
    lib.ZSTD_createCDict.restype = c_void_p
    lib.ZSTD_freeCDict.argtypes = [c_void_p]
    lib.ZSTD_freeCDict.restype = c_size_t
    lib.ZSTD_compress_usingCDict.argtypes = [
        c_void_p, c_void_p, c_size_t, c_void_p, c_size_t, c_void_p
    ]
    lib.ZSTD_compress_usingCDict.restype = c_size_t
  except AttributeError:
    return None

  raw_dict = b''
  total_bytes = sum(len(b) for b in blocks)
  if total_bytes >= 16384:
    full_blob = b''.join(blocks)
    sample_step = 2048
    sample_lens = [
        min(sample_step, len(full_blob) - off)
        for off in range(0, len(full_blob), sample_step)
    ]
    if len(sample_lens) >= 8:
      sizes_arr = (c_size_t * len(sample_lens))(*sample_lens)
      dict_buf = ctypes.create_string_buffer(dict_capacity)
      dsize = lib.ZDICT_trainFromBuffer(
          dict_buf, dict_capacity, full_blob, sizes_arr, len(sample_lens)
      )
      if not lib.ZDICT_isError(dsize) and dsize > 0:
        raw_dict = dict_buf.raw[:dsize]

  cctx = lib.ZSTD_createCCtx()
  if not cctx:
    return None
  cdict = None
  try:
    if raw_dict:
      cdict = lib.ZSTD_createCDict(raw_dict, len(raw_dict), level)
      if not cdict:
        raw_dict = b''

    max_block_len = max(len(b) for b in blocks)
    dst_cap = lib.ZSTD_compressBound(max(max_block_len, len(raw_dict)))
    dst_buf = ctypes.create_string_buffer(dst_cap)
    compressed_blocks: list[bytes] = []

    for block in blocks:
      if cdict:
        res = lib.ZSTD_compress_usingCDict(
            cctx, dst_buf, dst_cap, block, len(block), cdict
        )
      else:
        res = lib.ZSTD_compress(dst_buf, dst_cap, block, len(block), level)
      if lib.ZSTD_isError(res):
        return None
      compressed_blocks.append(dst_buf.raw[:res])

    comp_dict = b''
    if raw_dict:
      dres = lib.ZSTD_compress(dst_buf, dst_cap, raw_dict, len(raw_dict), level)
      if lib.ZSTD_isError(dres):
        return None
      comp_dict = dst_buf.raw[:dres]

    return compressed_blocks, raw_dict, comp_dict
  finally:
    if cdict:
      lib.ZSTD_freeCDict(cdict)
    lib.ZSTD_freeCCtx(cctx)


def _compress_blocks_zstd(blocks: Sequence[bytes]) -> Optional[CompressedStringOutput]:
  """Compress ~8 KiB blocks independently with zstd and a shared trained dictionary.

  Trains a single 64 KiB Zstandard dictionary across all blocks (itself stored
  zstd-compressed in .rodata and digested once on demand into a shared
  ZSTD_DDict) so each ~8 KiB block achieves high compression ratios while
  remaining independently decompressible via (block_id << 16) | sub_offset.
  Probes Python 3.14+ compression.zstd, python-zstandard, or ctypes libzstd.
  """
  dict_capacity = 65536
  level = 9
  result: Optional[Tuple[Sequence[bytes], bytes, bytes]] = None

  # 1. Try Python 3.14+ standard library compression.zstd.
  try:
    py_zstd = importlib.import_module('compression.zstd')
    raw_dict = b''
    zdict_obj = None
    full_blob = b''.join(blocks)
    if len(full_blob) >= 16384:
      samples = [full_blob[i:i + 2048] for i in range(0, len(full_blob), 2048)]
      try:
        zdict_obj = py_zstd.train_dict(samples, dict_capacity)
        raw_dict = bytes(zdict_obj.dict_content)
      except Exception:
        raw_dict = b''
        zdict_obj = None
    if zdict_obj is not None:
      cblocks = [py_zstd.compress(b, level=level, zstd_dict=zdict_obj) for b in blocks]
      cdict_bytes = py_zstd.compress(raw_dict, level=level)
    else:
      cblocks = [py_zstd.compress(b, level=level) for b in blocks]
      cdict_bytes = b''
    result = (cblocks, raw_dict, cdict_bytes)
  except ImportError:
    pass

  # 2. Try third-party zstandard module if installed.
  if result is None:
    try:
      zstd_pkg = importlib.import_module('zstandard')
      raw_dict = b''
      pkg_dict = None
      full_blob = b''.join(blocks)
      if len(full_blob) >= 16384:
        samples = [full_blob[i:i + 2048] for i in range(0, len(full_blob), 2048)]
        try:
          pkg_dict = zstd_pkg.train_dictionary(dict_capacity, samples)
          raw_dict = pkg_dict.as_bytes()
        except Exception:
          raw_dict = b''
          pkg_dict = None
      comp = zstd_pkg.ZstdCompressor(level=level, dict_data=pkg_dict)
      cblocks = [comp.compress(b) for b in blocks]
      cdict_bytes = (
          zstd_pkg.ZstdCompressor(level=level).compress(raw_dict)
          if raw_dict else b''
      )
      result = (cblocks, raw_dict, cdict_bytes)
    except ImportError:
      pass

  # 3. Fall back to ctypes binding to system libzstd.
  if result is None:
    result = _zstd_compress_via_ctypes(blocks, dict_capacity, level)

  if result is None:
    return None

  compressed_blocks, raw_dict, comp_dict = result
  if raw_dict:
    dict_lines = [
        f'#define BIG_C_STRING_ZDICT_RAW_LEN {len(raw_dict)}U\n',
        f'#define BIG_C_STRING_ZDICT_COMP_LEN {len(comp_dict)}U\n',
        '/* clang-format off */\n',
        'static const unsigned char big_c_string_zdict[] =\n',
    ]
    for i in range(0, len(comp_dict), 64):
      chunk = comp_dict[i:i + 64]
      escaped = ''.join(_BYTE_TO_C_OCTAL[b] for b in chunk)
      dict_lines.append(f'\t"{escaped}"\n')
    dict_lines.append(';\n/* clang-format on */\n\n')
    dict_lines.append('static ZSTD_DDict *big_c_string_ddict;\n')
    extra_c_decls = ''.join(dict_lines)

    decompress_fn = """static const ZSTD_DDict *get_zstd_ddict(void)
{
\tZSTD_DDict *ddict = __atomic_load_n(&big_c_string_ddict, __ATOMIC_ACQUIRE);

\tif (!ddict) {
\t\tZSTD_DDict *expected = NULL;
\t\tvoid *dict_buf = malloc(BIG_C_STRING_ZDICT_RAW_LEN);

\t\tif (!dict_buf)
\t\t\treturn NULL;
\t\tif (ZSTD_decompress(dict_buf, BIG_C_STRING_ZDICT_RAW_LEN,
\t\t\t\t    big_c_string_zdict,
\t\t\t\t    BIG_C_STRING_ZDICT_COMP_LEN) !=
\t\t    BIG_C_STRING_ZDICT_RAW_LEN) {
\t\t\tfree(dict_buf);
\t\t\treturn NULL;
\t\t}
\t\tddict = ZSTD_createDDict(dict_buf, BIG_C_STRING_ZDICT_RAW_LEN);
\t\tfree(dict_buf);
\t\tif (!ddict)
\t\t\treturn NULL;
\t\tif (!__atomic_compare_exchange_n(&big_c_string_ddict, &expected,
\t\t\t\t\t\t ddict, false,
\t\t\t\t\t\t __ATOMIC_RELEASE,
\t\t\t\t\t\t __ATOMIC_ACQUIRE)) {
\t\t\tZSTD_freeDDict(ddict);
\t\t\tddict = expected;
\t\t}
\t}
\treturn ddict;
}

static bool decompress_block(const unsigned char *src, uint32_t src_len,
\t\t\t     char *dst, uint32_t dst_len)
{
\tconst ZSTD_DDict *ddict = get_zstd_ddict();
\tZSTD_DCtx *dctx;
\tsize_t ret;

\tif (!ddict)
\t\treturn false;
\tdctx = ZSTD_createDCtx();
\tif (!dctx)
\t\treturn false;
\tret = ZSTD_decompress_usingDDict(dctx, dst, dst_len, src, src_len, ddict);
\tZSTD_freeDCtx(dctx);
\treturn !ZSTD_isError(ret) && ret == dst_len;
}
"""
    cleanup_stmt = (
        '\tif (big_c_string_ddict) {\n'
        '\t\tZSTD_freeDDict(big_c_string_ddict);\n'
        '\t\tbig_c_string_ddict = NULL;\n'
        '\t}\n'
    )
  else:
    extra_c_decls = ''
    decompress_fn = """static bool decompress_block(const unsigned char *src, uint32_t src_len,
\t\t\t     char *dst, uint32_t dst_len)
{
\tsize_t ret = ZSTD_decompress(dst, dst_len, src, src_len);

\treturn !ZSTD_isError(ret) && ret == dst_len;
}
"""
    cleanup_stmt = ''

  return CompressedStringOutput(
      name='zstd',
      c_headers=['<zstd.h>'],
      compressed_blocks=compressed_blocks,
      extra_c_decls=extra_c_decls,
      decompress_c_fn=decompress_fn,
      cleanup_c_stmt=cleanup_stmt,
  )


_COMPRESS_BACKENDS: Dict[
    str, Optional[Callable[[Sequence[bytes]], Optional[CompressedStringOutput]]]
] = {
    'none': None,
    'lzma': _compress_blocks_lzma,
    'zlib': _compress_blocks_zlib,
    'zstd': _compress_blocks_zstd,
}


def _parse_compress_candidates(spec: str) -> Sequence[str]:
  """Validate and split a comma-separated --compress preference list."""
  candidates = [c.strip() for c in spec.split(',') if c.strip()]
  if not candidates:
    raise argparse.ArgumentTypeError('--compress must not be empty')
  for name in candidates:
    if name not in _COMPRESS_BACKENDS:
      known = ', '.join(sorted(_COMPRESS_BACKENDS))
      raise argparse.ArgumentTypeError(
          f"Unknown compression format '{name}' (expected one of: {known})")
  return candidates


def _select_compressor(
    candidates: Sequence[str], blocks: Sequence[bytes]
) -> Optional[CompressedStringOutput]:
  """Run the first available compressor in candidates, or None for 'none'."""
  if not blocks:
    return None
  for name in candidates:
    if name == 'none':
      return None
    backend = _COMPRESS_BACKENDS[name]
    assert backend is not None
    result = backend(blocks)
    if result is not None:
      return result
  raise RuntimeError(
      f"None of the requested compression formats ({', '.join(candidates)}) are available"
  )


def write_compressed_string_file(out_file: TextIO, blocks: Sequence[bytes],
                                 comp: CompressedStringOutput) -> None:
  """Emit pmu-events-string.c with compressed blocks and a lock-free block cache."""
  num_blocks = len(blocks)
  assert len(comp.compressed_blocks) == num_blocks
  out_file.write('/* SPDX-License-Identifier: GPL-2.0 */\n')
  out_file.write(f'/* Autogenerated by jevents.py (compress={comp.name}) */\n')
  out_file.write("""/*
 * Block-indexed string compression:
 * Instead of a single monolithic compressed blob (which would force
 * decompressing megabytes of unused CPU models' strings on startup) or
 * per-string compression (which degrades compression ratios), event and metric
 * records are packed into ~8 KiB blocks without splitting records across block
 * boundaries and each block is compressed independently into big_c_string_blob.
 *
 * Every uint32_t string offset passed to pmu_events__get_string() encodes
 * (block_id << 16) | sub_offset. On lookup, only the referenced block is
 * decompressed on demand and memoized in the lock-free big_c_string_cache[]
 * array; untouched blocks remain compressed in .rodata.
 */
""")
  headers = ['<stdbool.h>', '<stddef.h>', '<stdint.h>', '<stdlib.h>'] + list(comp.c_headers)
  for hdr in headers:
    out_file.write(f'#include {hdr}\n')
  out_file.write('\nconst char *pmu_events__get_string(uint32_t offset);\n\n')
  out_file.write(f'#define BIG_C_STRING_NUM_BLOCKS {num_blocks}U\n')
  out_file.write(f'#define BIG_C_STRING_BLOCK_SHIFT {_BIG_C_STRING_BLOCK_SHIFT}U\n')
  out_file.write('#define BIG_C_STRING_SUB_MASK ((1U << BIG_C_STRING_BLOCK_SHIFT) - 1U)\n\n')
  if comp.extra_c_decls:
    out_file.write(comp.extra_c_decls)
    out_file.write('\n')

  blob = b''.join(comp.compressed_blocks)
  out_file.write('/* clang-format off */\n')
  write_c_octal_array(out_file, 'big_c_string_blob', blob)
  out_file.write('\nstatic const uint32_t big_c_string_block_offsets[BIG_C_STRING_NUM_BLOCKS + 1] = {\n')
  pos = 0
  offset_strs = ['0U']
  for cblock in comp.compressed_blocks:
    pos += len(cblock)
    offset_strs.append(f'{pos}U')
  for i in range(0, len(offset_strs), 12):
    out_file.write('\t' + ', '.join(offset_strs[i:i + 12]) + ',\n')
  out_file.write('};\n\n')

  out_file.write('static const uint16_t big_c_string_raw_lens[BIG_C_STRING_NUM_BLOCKS] = {\n')
  len_strs = [f'{len(b)}U' for b in blocks]
  for i in range(0, len(len_strs), 12):
    out_file.write('\t' + ', '.join(len_strs[i:i + 12]) + ',\n')
  out_file.write('};\n')
  out_file.write('/* clang-format on */\n\n')

  out_file.write('static char *big_c_string_cache[BIG_C_STRING_NUM_BLOCKS];\n\n')
  out_file.write(comp.decompress_c_fn)
  out_file.write('\n__attribute__((destructor)) static void big_c_string_cache_free(void)\n{\n')
  out_file.write('\tfor (size_t i = 0; i < BIG_C_STRING_NUM_BLOCKS; i++) {\n')
  out_file.write('\t\tfree(big_c_string_cache[i]);\n')
  out_file.write('\t\tbig_c_string_cache[i] = NULL;\n')
  out_file.write('\t}\n')
  if comp.cleanup_c_stmt:
    out_file.write(comp.cleanup_c_stmt)
  out_file.write('}\n\n')

  out_file.write("""const char *pmu_events__get_string(uint32_t offset)
{
\tuint32_t block_id = offset >> BIG_C_STRING_BLOCK_SHIFT;
\tuint32_t sub_offset = offset & BIG_C_STRING_SUB_MASK;
\tchar *block;

\tif (block_id >= BIG_C_STRING_NUM_BLOCKS)
\t\treturn NULL;

\tblock = __atomic_load_n(&big_c_string_cache[block_id], __ATOMIC_ACQUIRE);
\tif (!block) {
\t\tuint32_t comp_off = big_c_string_block_offsets[block_id];
\t\tuint32_t comp_len = big_c_string_block_offsets[block_id + 1] - comp_off;
\t\tuint32_t raw_len = big_c_string_raw_lens[block_id];
\t\tchar *expected = NULL;

\t\tif (sub_offset >= raw_len)
\t\t\treturn NULL;

\t\tblock = malloc(raw_len);
\t\tif (!block)
\t\t\treturn NULL;

\t\tif (!decompress_block(&big_c_string_blob[comp_off], comp_len,
\t\t\t\t      block, raw_len)) {
\t\t\tfree(block);
\t\t\treturn NULL;
\t\t}

\t\tif (!__atomic_compare_exchange_n(&big_c_string_cache[block_id],
\t\t\t\t\t\t &expected, block, false,
\t\t\t\t\t\t __ATOMIC_RELEASE,
\t\t\t\t\t\t __ATOMIC_ACQUIRE)) {
\t\t\tfree(block);
\t\t\tblock = expected;
\t\t}
\t} else if (sub_offset >= big_c_string_raw_lens[block_id]) {
\t\treturn NULL;
\t}

\treturn &block[sub_offset];
}
""")


class BigCString:
  """A class to hold many byte strings concatenated or packed into blocks.

  Generating a large number of stand-alone C strings creates a large
  number of relocations in position independent code. The BigCString
  is a helper for this case. In uncompressed mode (blocked=False), it
  builds a single string containing all C strings and records flat byte
  offsets that require no relocations. To reduce size further, identical
  strings are merged and shorter strings that match the suffix of a
  longer string are suffix-folded into the longer entry.

  In block-indexed compression mode (blocked=True), non-folded byte
  records are packed sequentially into ~8 KiB blocks without splitting a
  record across block boundaries, and each offset is encoded as
  (block_id << 16) | sub_offset so individual blocks can be compressed
  independently and decompressed on demand at runtime.
  """
  strings: Set[bytes]
  big_string: Sequence[str]
  blocks: Sequence[bytes]
  offsets: Dict[bytes, int]
  metrics: Set[bytes]

  def __init__(self):
    self.strings = set()
    self.metrics = set()

  def add(self, b: bytes, is_metric: bool) -> None:
    """Called to add NUL-terminated UTF-8 bytes to the big string."""
    if b not in self.strings:
      self.strings.add(b)
      if is_metric:
        self.metrics.add(b)

  def compute(self, blocked: bool = False) -> None:
    """Called once all strings are added to compute the string and offsets."""

    folded_strings: Dict[bytes, bytes] = {}
    # Determine if two strings can be folded, ie. let 1 string use the
    # end of another. First reverse all byte strings and sort them.
    sorted_reversed_strings = sorted([x[::-1] for x in self.strings])

    # Strings 'xyz' and 'yz' will now be [ 'zy', 'zyx' ]. Scan forward
    # for each string to see if there is a better candidate to fold it
    # into, in the example rather than using 'yz' we can use'xyz' at
    # an offset of 1. We record which string can be folded into which
    # in folded_strings, we don't need to record the offset as it is
    # trivially computed from the byte lengths.
    for pos, b in enumerate(sorted_reversed_strings):
      best_pos = pos
      for check_pos in range(pos + 1, len(sorted_reversed_strings)):
        if sorted_reversed_strings[check_pos].startswith(b):
          best_pos = check_pos
        else:
          break
      if pos != best_pos:
        folded_strings[b[::-1]] = sorted_reversed_strings[best_pos][::-1]

    # Compute reverse mappings for debugging.
    fold_into_strings = collections.defaultdict(set)
    for key, val in folded_strings.items():
      if key != val:
        fold_into_strings[val].add(key)

    self.big_string = []
    self.blocks = []
    self.offsets = {}

    def string_cmp_key(b: bytes) -> Tuple[bool, bytes]:
      return (b in self.metrics, b)

    if blocked:
      blocks: list[bytes] = []
      cur_parts: list[bytes] = []
      cur_len = 0
      max_sub_len = 1 << _BIG_C_STRING_BLOCK_SHIFT
      for b in sorted(self.strings, key=string_cmp_key):
        if b in folded_strings:
          continue
        assert len(b) <= max_sub_len, f'Oversized string ({len(b)} bytes)'
        if cur_len > 0 and cur_len + len(b) > _BIG_C_STRING_TARGET_BLOCK_SIZE:
          blocks.append(b''.join(cur_parts))
          cur_parts = []
          cur_len = 0
        block_id = len(blocks)
        self.offsets[b] = (block_id << _BIG_C_STRING_BLOCK_SHIFT) | cur_len
        cur_parts.append(b)
        cur_len += len(b)
      if cur_parts:
        blocks.append(b''.join(cur_parts))
      assert len(blocks) <= max_sub_len, f'Too many blocks ({len(blocks)})'
      self.blocks = blocks
    else:
      # big_string_offset is the current byte location within the C string
      # being appended to - comments, etc. don't count. big_string is
      # the C string literal contents represented as a list.
      big_string_offset = 0
      # Emit all strings that aren't folded in a sorted manner.
      for b in sorted(self.strings, key=string_cmp_key):
        if b not in folded_strings:
          self.offsets[b] = big_string_offset
          self.big_string.append(f'/* offset={big_string_offset} */\n"')
          self.big_string.append(bytes_to_c_literal(b))
          self.big_string.append('"')
          if b in fold_into_strings:
            also = [bytes_to_c_literal(x).replace('*/', r'\*\/')
                    for x in sorted(fold_into_strings[b])]
            self.big_string.append(' /* also: ' + ', '.join(also) + ' */')
          self.big_string.append('\n')
          big_string_offset += len(b)

    # Compute the offsets of the folded strings. In blocked=True mode, folded_b
    # resides wholly within a single <= 64 KiB block, so adding the non-negative
    # delta (len(folded_b) - len(b)) advances the low 16-bit sub_offset without
    # overflowing into block_id.
    for b, folded_b in folded_strings.items():
      assert b not in self.offsets
      self.offsets[b] = self.offsets[folded_b] + len(folded_b) - len(b)

_bcs = BigCString()

class JsonEvent:
  """Representation of an event loaded from a json file dictionary."""

  def __init__(self, jd: dict):
    """Constructor passed the dictionary of parsed json values."""

    if extra := set(jd) - _valid_keys:
      raise ValueError(f'Unknown keys: {sorted(extra)}')

    def llx(x: int) -> str:
      """Convert an int to a string similar to a printf modifier of %#llx."""
      return str(x) if x >= 0 and x < 10 else hex(x)

    def fixdesc(s: Optional[str]) -> Optional[str]:
      """Fix formatting issue for the desc string."""
      if s is None:
        return None
      return s.removesuffix('.  ').removesuffix('. ').removesuffix('.')

    def convert_aggr_mode(aggr_mode: Optional[str]) -> Optional[str]:
      """Returns the aggr_mode_class enum value associated with the JSON string."""
      if not aggr_mode:
        return None
      aggr_mode_to_enum = {
          'PerChip': '1',
          'PerCore': '2',
      }
      return aggr_mode_to_enum[aggr_mode]

    def convert_metric_constraint(metric_constraint: Optional[str]) -> Optional[str]:
      """Returns the metric_event_groups enum value associated with the JSON string."""
      if not metric_constraint:
        return None
      metric_constraint_to_enum = {
          'NO_GROUP_EVENTS': '1',
          'NO_GROUP_EVENTS_NMI': '2',
          'NO_NMI_WATCHDOG': '2',
          'NO_GROUP_EVENTS_SMT': '3',
          'NO_THRESHOLD_AND_NMI': '4',
      }
      return metric_constraint_to_enum[metric_constraint]

    def lookup_msr(num: Optional[str]) -> Optional[str]:
      """Converts the msr number, or first in a list to the appropriate event field."""
      if not num:
        return None
      msrmap = {
          0x3F6: 'ldlat=',
          0x1A6: 'offcore_rsp=',
          0x1A7: 'offcore_rsp=',
          0x3E0: 'offmodule_rsp=',
          0x3E1: 'offmodule_rsp=',
          0x3E2: 'offmodule_rsp=',
          0x3E3: 'offmodule_rsp=',
          0x3F7: 'frontend=',
      }
      return msrmap[int(num.split(',', 1)[0], 0)]

    def real_event(name: Optional[str], event: Optional[str]) -> Optional[str]:
      """Convert well known event names to an event string otherwise use the event argument."""
      fixed = {
          'inst_retired.any': 'event=0xc0,period=2000003',
          'inst_retired.any_p': 'event=0xc0,period=2000003',
          'cpu_clk_unhalted.ref': 'event=0x0,umask=0x03,period=2000003',
          'cpu_clk_unhalted.thread': 'event=0x3c,period=2000003',
          'cpu_clk_unhalted.core': 'event=0x3c,period=2000003',
          'cpu_clk_unhalted.thread_any': 'event=0x3c,any=1,period=2000003',
      }
      if not name:
        return None
      if name.lower() in fixed:
        return fixed[name.lower()]
      return event

    def unit_to_pmu(unit: Optional[str]) -> str:
      """Convert a JSON Unit to Linux PMU name."""
      if not unit:
        return 'default_core'
      # Comment brought over from jevents.c:
      # it's not realistic to keep adding these, we need something more scalable ...
      table = {
          'CBO': 'uncore_cbox',
          'QPI LL': 'uncore_qpi',
          'SBO': 'uncore_sbox',
          'iMPH-U': 'uncore_arb',
          'CPU-M-CF': 'cpum_cf',
          'CPU-M-SF': 'cpum_sf',
          'PAI-CRYPTO' : 'pai_crypto',
          'PAI-EXT' : 'pai_ext',
          'UPI LL': 'uncore_upi',
          'hisi_sicl,cpa': 'hisi_sicl,cpa',
          'hisi_sccl,ddrc': 'hisi_sccl,ddrc',
          'hisi_sccl,hha': 'hisi_sccl,hha',
          'hisi_sccl,l3c': 'hisi_sccl,l3c',
          'imx8_ddr': 'imx8_ddr',
          'imx9_ddr': 'imx9_ddr',
          'L3PMC': 'amd_l3',
          'DFPMC': 'amd_df',
          'UMCPMC': 'amd_umc',
          'cpu_core': 'cpu_core',
          'cpu_atom': 'cpu_atom',
          'cpu_lowpower': 'cpu_lowpower',
          'ali_drw': 'ali_drw',
          'arm_cmn': 'arm_cmn',
          'software': 'software',
          'tool': 'tool',
      }
      return table[unit] if unit in table else f'uncore_{unit.lower()}'

    def is_zero(val: str) -> bool:
      try:
        if val.startswith(('0x', '0X')):
          return int(val, 16) == 0
        else:
          return int(val) == 0
      except ValueError:
        return False

    def canonicalize_value(val: str) -> str:
      try:
        if val.startswith(('0x', '0X')):
          return llx(int(val, 16))
        return str(int(val))
      except ValueError:
        return val

    eventcode = 0
    if 'EventCode' in jd:
      eventcode = int(jd['EventCode'].split(',', 1)[0], 0)
    if 'ExtSel' in jd:
      eventcode |= int(jd['ExtSel']) << 8
    configcode = int(jd['ConfigCode'], 0) if 'ConfigCode' in jd else None
    eventidcode = int(jd['EventidCode'], 0) if 'EventidCode' in jd else None
    legacy_hw_config = int(jd['LegacyConfigCode'], 0) if 'LegacyConfigCode' in jd else None
    legacy_cache_config = int(jd['LegacyCacheCode'], 0) if 'LegacyCacheCode' in jd else None
    self.name = jd['EventName'].lower() if 'EventName' in jd else None
    self.topic = ''
    self.source_path = ''
    self.compat = jd.get('Compat')
    self.desc = fixdesc(jd.get('BriefDescription'))
    self.long_desc = fixdesc(jd.get('PublicDescription'))
    precise = jd.get('PEBS')
    msr = lookup_msr(jd.get('MSRIndex'))
    msrval = jd.get('MSRValue')
    extra_desc = ''
    if 'Data_LA' in jd:
      extra_desc += '  Supports address when precise'
      if 'Errata' in jd:
        extra_desc += '.'
    if 'Errata' in jd:
      extra_desc += '  Spec update: ' + jd['Errata']
    self.pmu = unit_to_pmu(jd.get('Unit'))
    filter = jd.get('Filter')
    self.unit = jd.get('ScaleUnit')
    self.perpkg = jd.get('PerPkg')
    self.aggr_mode = convert_aggr_mode(jd.get('AggregationMode'))
    self.deprecated = jd.get('Deprecated')
    self.retirement_latency_mean = jd.get('RetirementLatencyMean')
    self.retirement_latency_min = jd.get('RetirementLatencyMin')
    self.retirement_latency_max = jd.get('RetirementLatencyMax')
    self.metric_name = jd.get('MetricName')
    self.metric_group = jd.get('MetricGroup')
    self.metricgroup_no_group = jd.get('MetricgroupNoGroup')
    self.default_metricgroup_name = jd.get('DefaultMetricgroupName')
    self.event_grouping = convert_metric_constraint(jd.get('MetricConstraint'))
    self.default_show_events = jd.get('DefaultShowEvents')
    self.metric_expr = None
    if 'MetricExpr' in jd:
      self.metric_expr = metric.ParsePerfJson(jd['MetricExpr']).Simplify()
    # Note, the metric formula for the threshold isn't parsed as the &
    # and > have incorrect precedence.
    self.metric_threshold = jd.get('MetricThreshold')

    arch_std = jd.get('ArchStdEvent')
    if precise and self.desc and '(Precise Event)' not in self.desc:
      extra_desc += ' (Must be precise)' if precise == '2' else (' (Precise '
                                                                 'event)')
    self.event: Optional[str] = None
    event: Optional[str] = None
    if configcode is not None:
      event = f'config={llx(configcode)}'
    elif eventidcode is not None:
      event = f'eventid={llx(eventidcode)}'
    elif legacy_hw_config is not None:
      event = f'legacy-hardware-config={llx(legacy_hw_config)}'
    elif legacy_cache_config is not None:
      event = f'legacy-cache-config={llx(legacy_cache_config)}'
    else:
      event = f'event={llx(eventcode)}'
    event_fields = [
        ('AnyThread', 'any='),
        ('PortMask', 'ch_mask='),
        ('CounterMask', 'cmask='),
        ('EdgeDetect', 'edge='),
        ('FCMask', 'fc_mask='),
        ('Invert', 'inv='),
        ('SampleAfterValue', 'period='),
        ('UMask', 'umask='),
        ('NodeType', 'type='),
        ('RdWrMask', 'rdwrmask='),
        ('EnAllCores', 'enallcores='),
        ('EnAllSlices', 'enallslices='),
        ('SliceId', 'sliceid='),
        ('ThreadMask', 'threadmask='),
        ('CounterIDMask', 'counterid_mask='),
    ]
    for key, value in event_fields:
      if key in jd and not is_zero(jd[key]):
        event += f',{value}{canonicalize_value(jd[key])}'
    if filter:
      event += f',{filter}'
    if msr and msrval:
      event += f',{msr}{msrval}'
    if self.desc and extra_desc:
      self.desc += extra_desc
    if self.long_desc and extra_desc:
      self.long_desc += extra_desc
    if self.desc and self.long_desc and self.desc == self.long_desc:
        # Avoid duplicated descriptions.
        self.long_desc = None
    if arch_std:
      if arch_std.lower() in _arch_std_events:
        # Inherit the arch-standard encoding only if this event defines no
        # explicit encoding of its own. Events with explicit EventCode,
        # ConfigCode, etc. may carry alternate encodings and appended modifiers
        # that must survive.
        if ('EventCode' not in jd and 'ExtSel' not in jd and
            configcode is None and eventidcode is None and
            legacy_hw_config is None and legacy_cache_config is None):
          event = _arch_std_events[arch_std.lower()].event
        # Copy from the architecture standard event to self for undefined fields.
        for attr, value in _arch_std_events[arch_std.lower()].__dict__.items():
          if hasattr(self, attr) and not getattr(self, attr):
            setattr(self, attr, value)
      else:
        raise argparse.ArgumentTypeError('Cannot find arch std event:', arch_std)

    self.event = real_event(self.name, event)

  def __repr__(self) -> str:
    """String representation primarily for debugging."""
    s = '{\n'
    for attr, value in self.__dict__.items():
      if value:
        s += f'\t{attr} = {value},\n'
    return s + '}'

  def build_bytes(self, is_metric: bool) -> bytes:
    """Encode the event or metric attributes as NUL-delimited UTF-8 bytes."""
    s = ''
    for attr in _json_metric_attributes if is_metric else _json_event_attributes:
      x = getattr(self, attr)
      if is_metric and x and attr == 'metric_expr':
        # Convert parsed metric expressions into a string.
        x = x.ToPerfJson()
      if attr in _json_enum_attributes:
        s += x if x else '0'
      else:
        s += f'{x}\0' if x else '\0'
    return s.encode('utf-8')

  def to_c_string(self, is_metric: bool) -> str:
    """Representation of the event as a C struct initializer."""

    def make_comment(s: str) -> str:
        s = s.replace('*/', r'\*\/')
        return f'\t/* {s} */\n' if len(s) < 80 else f'\t/* {s[0:80]}... */\n'

    b = self.build_bytes(is_metric)
    s = bytes_to_c_literal(b)
    assert _bcs is not None
    return f'{make_comment(s)}\t{{ { _bcs.offsets[b] } }},\n'


_json_cache: Dict[Tuple[str, str], Sequence[JsonEvent]] = {}
def _read_json_events_impl(path: str, topic: str) -> Sequence[JsonEvent]:
  """Read json events from the specified file."""
  try:
    with open(path, encoding='utf-8') as f:
      events = json.load(f, object_hook=JsonEvent)
  except BaseException:
    print(f"Exception processing {path}")
    raise
  metrics: list[Tuple[str, str, metric.Expression]] = []
  for event in events:
    event.topic = topic
    event.source_path = path
    if event.metric_name and '-' not in event.metric_name:
      metrics.append((event.pmu, event.metric_name, event.metric_expr))
  updates = metric.RewriteMetricsInTermsOfOthers(metrics)
  if updates:
    for event in events:
      if event.metric_name in updates:
        event.metric_expr = updates[event.metric_name]

  return events

def read_json_events(path: str, topic: str) -> Sequence[JsonEvent]:
  key = (path, topic)
  if key not in _json_cache:
    _json_cache[key] = _read_json_events_impl(path, topic)
  return _json_cache[key]

def preprocess_arch_std_files(arch_std_files: Dict[str, str], arch: str) -> None:
  """Read in all architecture standard events."""
  for filename, full_path in sorted(arch_std_files.items()):
    try:
      for event in read_json_events(full_path, topic=''):
        if event.name:
          _arch_std_events[event.name.lower()] = event
        if event.metric_name:
          _arch_std_events[event.metric_name.lower()] = event
    except Exception as e:
      raise RuntimeError(f"Failure processing '{filename}' in arch '{arch}'") from e


def add_events_table_entries(path: str, topic: str) -> None:
  """Add contents of file to _pending_events table."""
  for e in read_json_events(path, topic):
    if e.name:
      _pending_events.append(e)
    if e.metric_name and not any(e.metric_name == x.metric_name and
                                 e.pmu == x.pmu for x in _pending_metrics):
      _pending_metrics.append(e)


def print_pending_events() -> None:
  """Optionally close events table."""

  def event_cmp_key(j: JsonEvent) -> Tuple[str, str, bool, str, str]:
    def fix_none(s: Optional[str]) -> str:
      if s is None:
        return ''
      return s

    return (fix_none(j.pmu).replace(',','_'), fix_none(j.name), j.desc is not None, fix_none(j.topic),
            fix_none(j.metric_name))

  global _pending_events
  if not _pending_events:
    return

  assert _pending_events_tblname is not None
  if _pending_events_tblname.endswith('_sys'):
    _sys_event_tables.append(_pending_events_tblname)
  else:
    _event_tables.append(_pending_events_tblname)

  first = True
  last_pmu = None
  last_name = None
  last_path = None
  pmus: Set[Tuple[str, str]] = set()
  assert _args is not None
  for event in sorted(_pending_events, key=event_cmp_key):
    if last_pmu and last_pmu == event.pmu:
      assert event.name != last_name, (
          f"Duplicate event: {last_pmu}/{last_name}/ in {_pending_events_tblname} "
          f"(from '{last_path}' and '{event.source_path}')"
      )
    if event.pmu != last_pmu:
      if not first:
        _args.output_file.write('};\n')
      pmu_name = event.pmu.replace(',', '_')
      _args.output_file.write(
          f'static const struct compact_pmu_event {_pending_events_tblname}_{pmu_name}[] = {{\n')
      first = False
      last_pmu = event.pmu
      pmus.add((event.pmu, pmu_name))

    _args.output_file.write(event.to_c_string(is_metric=False))
    last_name = event.name
    last_path = event.source_path
  _pending_events = []

  _args.output_file.write(f"""
}};

static const struct pmu_table_entry {_pending_events_tblname}[] = {{
""")
  for (pmu, tbl_pmu) in sorted(pmus):
    pmu_lit = bytes_to_c_literal(pmu.encode('utf-8'))
    _args.output_file.write(f"""\t{{
\t\t.entries = {_pending_events_tblname}_{tbl_pmu},
\t\t.pmu_name = "{pmu_lit}",
\t\t.num_entries = ARRAY_SIZE({_pending_events_tblname}_{tbl_pmu}),
\t}},
""")
  _args.output_file.write('};\n\n')

def print_pending_metrics() -> None:
  """Optionally close metrics table."""

  def metric_cmp_key(j: JsonEvent) -> Tuple[str, str, str, str]:
    def fix_none(s: Optional[str]) -> str:
      if s is None:
        return ''
      return s

    assert j.metric_expr is not None
    return (fix_none(j.pmu), fix_none(j.metric_name), j.metric_expr.ToPerfJson(),
            fix_none(j.desc))

  global _pending_metrics
  if not _pending_metrics:
    return

  assert _pending_metrics_tblname is not None
  if _pending_metrics_tblname.endswith('_sys'):
    _sys_metric_tables.append(_pending_metrics_tblname)
  else:
    _metric_tables.append(_pending_metrics_tblname)

  first = True
  last_pmu = None
  pmus: Set[Tuple[str, str]] = set()
  assert _args is not None
  for m in sorted(_pending_metrics, key=metric_cmp_key):
    if m.pmu != last_pmu:
      if not first:
        _args.output_file.write('};\n')
      pmu_name = m.pmu.replace(',', '_')
      _args.output_file.write(
          f'static const struct compact_pmu_event {_pending_metrics_tblname}_{pmu_name}[] = {{\n')
      first = False
      last_pmu = m.pmu
      pmus.add((m.pmu, pmu_name))

    _args.output_file.write(m.to_c_string(is_metric=True))
  _pending_metrics = []

  _args.output_file.write(f"""
}};

static const struct pmu_table_entry {_pending_metrics_tblname}[] = {{
""")
  for (pmu, tbl_pmu) in sorted(pmus):
    pmu_lit = bytes_to_c_literal(pmu.encode('utf-8'))
    _args.output_file.write(f"""\t{{
\t\t.entries = {_pending_metrics_tblname}_{tbl_pmu},
\t\t.pmu_name = "{pmu_lit}",
\t\t.num_entries = ARRAY_SIZE({_pending_metrics_tblname}_{tbl_pmu}),
\t}},
""")
  _args.output_file.write('};\n\n')

def get_topic(topic: str) -> str:
  if topic.endswith('metrics.json'):
    return 'metrics'
  return topic.removesuffix('.json').replace('-', ' ')

def preprocess_one_file(parents: Sequence[str], filename: str, path: str) -> None:
  """Add strings and metricgroup descriptions from a JSON file to BigCString."""
  assert _bcs is not None
  if filename.endswith('metricgroups.json'):
    metric_tblname = file_name_to_table_name('pmu_metrics_', parents[:-1], parents[-1])
    with open(path, encoding='utf-8') as f:
      metricgroup_descriptions = json.load(f)
    for mgroup in metricgroup_descriptions:
      assert len(mgroup) > 1, parents
      description = (metricgroup_descriptions[mgroup] + '\0').encode('utf-8')
      mgroup_bytes = (mgroup + '\0').encode('utf-8')
      _bcs.add(mgroup_bytes, is_metric=True)
      _bcs.add(description, is_metric=True)
      _metricgroups[metric_tblname][mgroup_bytes] = description
    return

  topic = get_topic(filename)
  for event in read_json_events(path, topic):
    if event.name:
      _bcs.add(event.build_bytes(is_metric=False), is_metric=False)
    if event.metric_name:
      _bcs.add(event.build_bytes(is_metric=True), is_metric=True)


def process_model_files(parents: Sequence[str], files: Dict[str, str]) -> None:
  """Emit event and metric tables for one model (or sys) directory."""
  global _pending_events_tblname
  global _pending_metrics_tblname
  _pending_events_tblname = file_name_to_table_name('pmu_events_', parents[:-1], parents[-1])
  _pending_metrics_tblname = file_name_to_table_name('pmu_metrics_', parents[:-1], parents[-1])
  if parents[-1] == 'sys':
    _sys_event_table_to_metric_table_mapping[_pending_events_tblname] = _pending_metrics_tblname

  for filename, path in sorted(files.items()):
    if filename.endswith('metricgroups.json'):
      continue
    add_events_table_entries(path, get_topic(filename))

  print_pending_events()
  print_pending_metrics()


def _metricgroup_table_fields(metric_tblname: str) -> Tuple[str, str]:
  """Return (symbol, size_expr) for a metric table's metricgroup descriptions."""
  sym = _metricgroup_tables.get(metric_tblname)
  if sym:
    return sym, f'ARRAY_SIZE({sym})'
  return 'NULL', '0'


def print_metricgroup_tables() -> None:
  """Emit deduplicated per-table metricgroup description arrays."""
  assert _args is not None
  _args.output_file.write("""
struct pmu_metricgroup_entry {
\tuint32_t name_offset;
\tuint32_t desc_offset;
};
""")
  seen_tables: Dict[Tuple[Tuple[bytes, bytes], ...], str] = {}
  for metric_tblname in sorted(_metricgroups):
    mgroups = _metricgroups[metric_tblname]
    if not mgroups:
      continue
    entries = tuple(sorted(mgroups.items()))
    if entries in seen_tables:
      _metricgroup_tables[metric_tblname] = seen_tables[entries]
      continue
    sym_name = metric_tblname.replace('pmu_metrics__', 'pmu_metricgroups__', 1)
    seen_tables[entries] = sym_name
    _metricgroup_tables[metric_tblname] = sym_name
    _args.output_file.write(f"""
static const struct pmu_metricgroup_entry {sym_name}[] = {{
""")
    for mgroup, description in entries:
      mgroup_comment = bytes_to_c_literal(mgroup).replace('*/', r'\*\/')
      desc_comment = bytes_to_c_literal(description).replace('*/', r'\*\/')
      _args.output_file.write(
          f'\t{{ {_bcs.offsets[mgroup]}, {_bcs.offsets[description]} }}, /* {mgroup_comment} => {desc_comment} */\n'
      )
    _args.output_file.write('};\n')


def print_mapping_table(archs: Sequence[str]) -> None:
  """Read the mapfile and generate the struct from cpuid string to event table."""
  assert _args is not None
  _args.output_file.write("""
/* Struct used to make the PMU event table implementation opaque to callers. */
struct pmu_events_table {
\tconst struct pmu_table_entry *pmus;
\tuint32_t num_pmus;
};

/* Struct used to make the PMU metric table implementation opaque to callers. */
struct pmu_metrics_table {
\tconst char *name;
\tconst struct pmu_table_entry *pmus;
\tuint32_t num_pmus;
\tconst struct pmu_metricgroup_entry *metricgroups;
\tuint32_t num_metricgroups;
};

/*
 * Map a CPU to its table of PMU events. The CPU is identified by the
 * cpuid field, which is an arch-specific identifier for the CPU.
 * The identifier specified in tools/perf/pmu-events/arch/xxx/mapfile
 * must match the get_cpuid_str() in tools/perf/arch/xxx/util/header.c)
 *
 * The  cpuid can contain any character other than the comma.
 */
struct pmu_events_map {
\tconst char *arch;
\tconst char *cpuid;
\t/* The ELF machine of the architecture's CPUIDs, EM_NONE for test and common. */
\tuint16_t e_machine;
\tstruct pmu_events_table event_table;
\tstruct pmu_metrics_table metric_table;
};

/*
 * Global table mapping each known CPU for the architecture to its
 * table of PMU events.
 */
static const struct pmu_events_map pmu_events_map[] = {
""")
  for arch in archs:
    if arch == 'test':
      mg_tblname, mg_size = _metricgroup_table_fields('pmu_metrics__test_soc_cpu')
      _args.output_file.write(f"""{{
\t.arch = "testarch",
\t.cpuid = "testcpu",
\t.e_machine = EM_NONE,
\t.event_table = {{
\t\t.pmus = pmu_events__test_soc_cpu,
\t\t.num_pmus = ARRAY_SIZE(pmu_events__test_soc_cpu),
\t}},
\t.metric_table = {{
\t\t.name = "test_soc_cpu",
\t\t.pmus = pmu_metrics__test_soc_cpu,
\t\t.num_pmus = ARRAY_SIZE(pmu_metrics__test_soc_cpu),
\t\t.metricgroups = {mg_tblname},
\t\t.num_metricgroups = {mg_size},
\t}}
}},
""")
    elif arch == 'common':
      mg_tblname, mg_size = _metricgroup_table_fields('pmu_metrics__common')
      _args.output_file.write(f"""{{
\t.arch = "common",
\t.cpuid = "common",
\t.e_machine = EM_NONE,
\t.event_table = {{
\t\t.pmus = pmu_events__common,
\t\t.num_pmus = ARRAY_SIZE(pmu_events__common),
\t}},
\t.metric_table = {{
\t\t.name = "common",
\t\t.pmus = pmu_metrics__common,
\t\t.num_pmus = ARRAY_SIZE(pmu_metrics__common),
\t\t.metricgroups = {mg_tblname},
\t\t.num_metricgroups = {mg_size},
\t}},
}},
""")
    else:
      e_machine = _arch_e_machine[arch]
      with open(f'{_args.starting_dir}/{arch}/mapfile.csv', encoding='utf-8') as csvfile:
        table = csv.reader(csvfile)
        first = True
        for row in table:
          # Skip the first row or any row beginning with #.
          if not first and len(row) > 0 and not row[0].startswith('#'):
            event_tblname = file_name_to_table_name('pmu_events_', [], row[2].replace('/', '_'))
            if event_tblname in _event_tables:
              event_size = f'ARRAY_SIZE({event_tblname})'
            else:
              event_tblname = 'NULL'
              event_size = '0'
            metric_tblname_raw = file_name_to_table_name('pmu_metrics_', [], row[2].replace('/', '_'))
            mg_tblname, mg_size = _metricgroup_table_fields(metric_tblname_raw)
            if metric_tblname_raw in _metric_tables:
              metric_name = f'"{metric_tblname_raw.replace("pmu_metrics__", "")}"'
              metric_tblname = metric_tblname_raw
              metric_size = f'ARRAY_SIZE({metric_tblname_raw})'
            else:
              metric_name = 'NULL'
              metric_tblname = 'NULL'
              metric_size = '0'
            if event_size == '0' and metric_size == '0' and mg_size == '0':
              continue
            cpuid = row[0].replace('\\', '\\\\')
            _args.output_file.write(f"""{{
\t.arch = "{arch}",
\t.cpuid = "{cpuid}",
\t.e_machine = {e_machine},
\t.event_table = {{
\t\t.pmus = {event_tblname},
\t\t.num_pmus = {event_size}
\t}},
\t.metric_table = {{
\t\t.name = {metric_name},
\t\t.pmus = {metric_tblname},
\t\t.num_pmus = {metric_size},
\t\t.metricgroups = {mg_tblname},
\t\t.num_metricgroups = {mg_size},
\t}}
}},
""")
          first = False

  _args.output_file.write("""{
\t.arch = 0,
\t.cpuid = 0,
\t.e_machine = EM_NONE,
\t.event_table = { 0, 0 },
\t.metric_table = { 0 },
}
};
""")


def print_metric_table_functions() -> None:
  assert _args is not None
  _args.output_file.write("""
const char *pmu_metrics_table__name(const struct pmu_metrics_table *table)
{
\treturn table ? table->name : NULL;
}

int pmu_metrics_table__iterate_tables(pmu_metrics_table_iter_t fn, void *data)
{
\tsize_t i;
\tint ret;

\tfor (i = 0; pmu_events_map[i].cpuid; i++) {
\t\tsize_t j;
\t\tbool found = false;

\t\tif (!pmu_events_map[i].metric_table.pmus)
\t\t\tcontinue;
\t\tfor (j = 0; j < i; j++) {
\t\t\tif (pmu_events_map[j].metric_table.pmus ==
\t\t\t    pmu_events_map[i].metric_table.pmus) {
\t\t\t\tfound = true;
\t\t\t\tbreak;
\t\t\t}
\t\t}
\t\tif (found)
\t\t\tcontinue;
\t\tret = fn(&pmu_events_map[i].metric_table, data);
\t\tif (ret)
\t\t\treturn ret;
\t}
\tfor (i = 0; pmu_sys_event_tables[i].name; i++) {
\t\tif (!pmu_sys_event_tables[i].metric_table.pmus)
\t\t\tcontinue;
\t\tret = fn(&pmu_sys_event_tables[i].metric_table, data);
\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
}
""")


def print_system_mapping_table() -> None:
  """C struct mapping table array for tables from /sys directories."""
  assert _args is not None
  _args.output_file.write("""
struct pmu_sys_events {
\tconst char *name;
\tstruct pmu_events_table event_table;
\tstruct pmu_metrics_table metric_table;
};

static const struct pmu_sys_events pmu_sys_event_tables[] = {
""")
  printed_metric_tables = []
  for tblname in _sys_event_tables:
    _args.output_file.write(f"""\t{{
\t\t.event_table = {{
\t\t\t.pmus = {tblname},
\t\t\t.num_pmus = ARRAY_SIZE({tblname})
\t\t}},""")
    metric_tblname = _sys_event_table_to_metric_table_mapping[tblname]
    if metric_tblname in _sys_metric_tables:
      mg_tblname, mg_size = _metricgroup_table_fields(metric_tblname)
      _args.output_file.write(f"""
\t\t.metric_table = {{
\t\t\t.name = "{metric_tblname.replace('pmu_metrics__', '')}",
\t\t\t.pmus = {metric_tblname},
\t\t\t.num_pmus = ARRAY_SIZE({metric_tblname}),
\t\t\t.metricgroups = {mg_tblname},
\t\t\t.num_metricgroups = {mg_size},
\t\t}},""")
      printed_metric_tables.append(metric_tblname)
    _args.output_file.write(f"""
\t\t.name = \"{tblname}\",
\t}},
""")
  for tblname in _sys_metric_tables:
    if tblname in printed_metric_tables:
      continue
    mg_tblname, mg_size = _metricgroup_table_fields(tblname)
    _args.output_file.write(f"""\t{{
\t\t.metric_table = {{
\t\t\t.name = "{tblname.replace('pmu_metrics__', '')}",
\t\t\t.pmus = {tblname},
\t\t\t.num_pmus = ARRAY_SIZE({tblname}),
\t\t\t.metricgroups = {mg_tblname},
\t\t\t.num_metricgroups = {mg_size},
\t\t}},
\t\t.name = \"{tblname}\",
\t}},
""")
  _args.output_file.write("""\t{
\t\t.event_table = { 0, 0 },
\t\t.metric_table = { 0 },
\t},
};

static void decompress_event(uint32_t offset, struct pmu_event *pe)
{
\tconst char *p = pmu_events__get_string(offset);

\tif (!p) {
\t\tconst char *pmu = pe->pmu;

\t\tmemset(pe, 0, sizeof(*pe));
\t\tpe->pmu = pmu;
\t\treturn;
\t}
""")
  for attr in _json_event_attributes:
    _args.output_file.write(f'\n\tpe->{attr} = ')
    if attr in _json_enum_attributes:
      _args.output_file.write("*p - '0';\n")
    else:
      _args.output_file.write("(*p == '\\0' ? NULL : p);\n")
    if attr == _json_event_attributes[-1]:
      continue
    if attr in _json_enum_attributes:
      _args.output_file.write('\tp++;')
    else:
      _args.output_file.write('\twhile (*p++);')
  _args.output_file.write("""}

static void decompress_metric(uint32_t offset, struct pmu_metric *pm)
{
\tconst char *p = pmu_events__get_string(offset);

\tif (!p) {
\t\tconst char *pmu = pm->pmu;

\t\tmemset(pm, 0, sizeof(*pm));
\t\tpm->pmu = pmu;
\t\treturn;
\t}
""")
  for attr in _json_metric_attributes:
    _args.output_file.write(f'\n\tpm->{attr} = ')
    if attr in _json_enum_attributes:
      _args.output_file.write("*p - '0';\n")
    else:
      _args.output_file.write("(*p == '\\0' ? NULL : p);\n")
    if attr == _json_metric_attributes[-1]:
      continue
    if attr in _json_enum_attributes:
      _args.output_file.write('\tp++;')
    else:
      _args.output_file.write('\twhile (*p++);')
  _args.output_file.write("""}

static int pmu_events_table__for_each_event_pmu(const struct pmu_events_table *table,
\t\t\t\t\t\tconst struct pmu_table_entry *pmu,
\t\t\t\t\t\tpmu_event_iter_fn fn,
\t\t\t\t\t\tvoid *data)
{
\tint ret;
\tstruct pmu_event pe = {
\t\t.pmu = pmu->pmu_name,
\t};

\tfor (uint32_t i = 0; i < pmu->num_entries; i++) {
\t\tdecompress_event(pmu->entries[i].offset, &pe);
\t\tif (!pe.name)
\t\t\tcontinue;
\t\tret = fn(&pe, table, data);
\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
 }

static int pmu_events_table__find_event_pmu(const struct pmu_events_table *table,
\t\t\t\t\t    const struct pmu_table_entry *pmu,
\t\t\t\t\t    const char *name,
\t\t\t\t\t    pmu_event_iter_fn fn,
\t\t\t\t\t    void *data)
{
\tstruct pmu_event pe = {
\t\t.pmu = pmu->pmu_name,
\t};
\tint low = 0, high = pmu->num_entries - 1;

\twhile (low <= high) {
\t\tint cmp, mid = (low + high) / 2;

\t\tdecompress_event(pmu->entries[mid].offset, &pe);

\t\tif (!pe.name && !name)
\t\t\tgoto do_call;

\t\tif (!pe.name && name) {
\t\t\tlow = mid + 1;
\t\t\tcontinue;
\t\t}
\t\tif (pe.name && !name) {
\t\t\thigh = mid - 1;
\t\t\tcontinue;
\t\t}

\t\tcmp = strcasecmp(pe.name, name);
\t\tif (cmp < 0) {
\t\t\tlow = mid + 1;
\t\t\tcontinue;
\t\t}
\t\tif (cmp > 0) {
\t\t\thigh = mid - 1;
\t\t\tcontinue;
\t\t}
  do_call:
\t\treturn fn ? fn(&pe, table, data) : 0;
\t}
\treturn PMU_EVENTS__NOT_FOUND;
}

int pmu_events_table__for_each_event(const struct pmu_events_table *table,
\t\t\t\t    struct perf_pmu *pmu,
\t\t\t\t    pmu_event_iter_fn fn,
\t\t\t\t    void *data)
{
\tif (!table)
\t\treturn 0;
\tfor (size_t i = 0; i < table->num_pmus; i++) {
\t\tconst struct pmu_table_entry *table_pmu = &table->pmus[i];
\t\tint ret;

\t\tif (pmu && !perf_pmu__name_wildcard_match(pmu, table_pmu->pmu_name))
\t\t\tcontinue;

\t\tret = pmu_events_table__for_each_event_pmu(table, table_pmu, fn, data);
\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
}

int pmu_events_table__find_event(const struct pmu_events_table *table,
\t\t\t\t struct perf_pmu *pmu,
\t\t\t\t const char *name,
\t\t\t\t pmu_event_iter_fn fn,
\t\t\t\t void *data)
{
\tif (!table)
\t\treturn PMU_EVENTS__NOT_FOUND;
\tfor (size_t i = 0; i < table->num_pmus; i++) {
\t\tconst struct pmu_table_entry *table_pmu = &table->pmus[i];
\t\tint ret;

\t\tif (pmu && !perf_pmu__name_wildcard_match(pmu, table_pmu->pmu_name))
\t\t\tcontinue;

\t\tret = pmu_events_table__find_event_pmu(table, table_pmu, name, fn, data);
\t\tif (ret != PMU_EVENTS__NOT_FOUND)
\t\t\treturn ret;
\t}
\treturn PMU_EVENTS__NOT_FOUND;
}

size_t pmu_events_table__num_events(const struct pmu_events_table *table, struct perf_pmu *pmu)
{
\tsize_t count = 0;

\tif (!table)
\t\treturn 0;
\tfor (size_t i = 0; i < table->num_pmus; i++) {
\t\tconst struct pmu_table_entry *table_pmu = &table->pmus[i];

\t\tif (perf_pmu__name_wildcard_match(pmu, table_pmu->pmu_name))
\t\t\tcount += table_pmu->num_entries;
\t}
\treturn count;
}

static int pmu_metrics_table__for_each_metric_pmu(const struct pmu_metrics_table *table,
\t\t\t\t\t\tconst struct pmu_table_entry *pmu,
\t\t\t\t\t\tpmu_metric_iter_fn fn,
\t\t\t\t\t\tvoid *data)
{
\tint ret;
\tstruct pmu_metric pm = {
\t\t.pmu = pmu->pmu_name,
\t};

\tfor (uint32_t i = 0; i < pmu->num_entries; i++) {
\t\tdecompress_metric(pmu->entries[i].offset, &pm);
\t\tif (!pm.metric_expr)
\t\t\tcontinue;
\t\tret = fn(&pm, table, data);
\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
}

static int pmu_metrics_table__find_metric_pmu(const struct pmu_metrics_table *table,
\t\t\t\t\t    const struct pmu_table_entry *pmu,
\t\t\t\t\t    const char *metric,
\t\t\t\t\t    pmu_metric_iter_fn fn,
\t\t\t\t\t    void *data)
{
\tstruct pmu_metric pm = {
\t\t.pmu = pmu->pmu_name,
\t};
\tint low = 0, high = pmu->num_entries - 1;

\twhile (low <= high) {
\t\tint cmp, mid = (low + high) / 2;

\t\tdecompress_metric(pmu->entries[mid].offset, &pm);

\t\tif (!pm.metric_name && !metric)
\t\t\tgoto do_call;

\t\tif (!pm.metric_name && metric) {
\t\t\tlow = mid + 1;
\t\t\tcontinue;
\t\t}
\t\tif (pm.metric_name && !metric) {
\t\t\thigh = mid - 1;
\t\t\tcontinue;
\t\t}

\t\tcmp = strcmp(pm.metric_name, metric);
\t\tif (cmp < 0) {
\t\t\tlow = mid + 1;
\t\t\tcontinue;
\t\t}
\t\tif (cmp > 0) {
\t\t\thigh = mid - 1;
\t\t\tcontinue;
\t\t}
  do_call:
\t\treturn fn ? fn(&pm, table, data) : 0;
\t}
\treturn PMU_METRICS__NOT_FOUND;
}

int pmu_metrics_table__for_each_metric(const struct pmu_metrics_table *table,
\t\t\t\t     pmu_metric_iter_fn fn,
\t\t\t\t     void *data)
{
\tif (!table)
\t\treturn 0;
\tfor (size_t i = 0; i < table->num_pmus; i++) {
\t\tint ret = pmu_metrics_table__for_each_metric_pmu(table, &table->pmus[i], fn, data);

\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
}

int pmu_metrics_table__find_metric(const struct pmu_metrics_table *table,
\t\t\t\t struct perf_pmu *pmu,
\t\t\t\t const char *metric,
\t\t\t\t pmu_metric_iter_fn fn,
\t\t\t\t void *data)
{
\tif (!table)
\t\treturn 0;
\tfor (size_t i = 0; i < table->num_pmus; i++) {
\t\tconst struct pmu_table_entry *table_pmu = &table->pmus[i];
\t\tint ret;

\t\tif (pmu && !perf_pmu__name_wildcard_match(pmu, table_pmu->pmu_name))
\t\t\tcontinue;

\t\tret = pmu_metrics_table__find_metric_pmu(table, table_pmu, metric, fn, data);
\t\tif (ret != PMU_METRICS__NOT_FOUND)
\t\t\treturn ret;
\t}
\treturn PMU_METRICS__NOT_FOUND;
}

static bool pmu_events_map__e_machine_matches(const struct pmu_events_map *map,
\t\t\t\t\t      uint16_t e_machine)
{
\tif (e_machine == EM_NONE)
\t\treturn map->e_machine == EM_NONE;
\treturn e_machine__same_arch(map->e_machine, e_machine);
}

static bool pmu_events_map__is_host_arch(const struct pmu_events_map *map)
{
\treturn map->e_machine != EM_NONE &&
\t       pmu_events_map__e_machine_matches(map, EM_HOST);
}

static const struct pmu_events_map *map_for_cpu(struct perf_cpu cpu)
{
\tstatic struct {
\t\tconst struct pmu_events_map *map;
\t\tstruct perf_cpu cpu;
\t\tbool from_env;
\t} last_result;
\tstatic struct {
\t\tconst struct pmu_events_map *map;
\t\tchar *cpuid;
\t\tbool from_env;
\t} last_map_search;
\tstatic bool has_last_result, has_last_map_search;
\tconst struct pmu_events_map *map = NULL;
\tbool from_env = getenv("PERF_CPUID");
\tchar *cpuid = NULL;
\tsize_t i;

\tif (has_last_result && !from_env && !last_result.from_env &&
\t    last_result.cpu.cpu == cpu.cpu)
\t\treturn last_result.map;

\tcpuid = get_cpuid_allow_env_override(cpu);

\t/*
\t * On some platforms which uses cpus map, cpuid can be NULL for
\t * PMUs other than CORE PMUs.
\t */
\tif (!cpuid)
\t\tgoto out_update_last_result;

\tif (has_last_map_search && last_map_search.from_env == from_env &&
\t    !strcmp(last_map_search.cpuid, cpuid)) {
\t\tmap = last_map_search.map;
\t\tfree(cpuid);
\t} else {
\t\ti = 0;
\t\tfor (;;) {
\t\t\tmap = &pmu_events_map[i++];

\t\t\tif (!map->arch) {
\t\t\t\tmap = NULL;
\t\t\t\tbreak;
\t\t\t}

\t\t\tif (pmu_events_map__is_host_arch(map) &&
\t\t\t    !strcmp_cpuid_str(map->e_machine, map->cpuid, cpuid))
\t\t\t\tbreak;
\t\t}
\t\tif (!map && from_env) {
\t\t\ti = 0;
\t\t\tfor (;;) {
\t\t\t\tmap = &pmu_events_map[i++];

\t\t\t\tif (!map->arch) {
\t\t\t\t\tmap = NULL;
\t\t\t\t\tbreak;
\t\t\t\t}

\t\t\t\tif (strcmp(map->arch, "common") != 0 &&
\t\t\t\t    !pmu_events_map__is_host_arch(map) &&
\t\t\t\t    !strcmp_cpuid_str(map->e_machine, map->cpuid, cpuid))
\t\t\t\t\tbreak;
\t\t\t}
\t\t}
\t\tfree(last_map_search.cpuid);
\t\tlast_map_search.cpuid = cpuid;
\t\tlast_map_search.map = map;
\t\tlast_map_search.from_env = from_env;
\t\thas_last_map_search = true;
\t}
out_update_last_result:
\tlast_result.cpu = cpu;
\tlast_result.map = map;
\tlast_result.from_env = from_env;
\thas_last_result = true;
\treturn map;
}

static const struct pmu_events_map *map_for_pmu(struct perf_pmu *pmu)
{
\tstruct perf_cpu cpu = { -1 };

\tif (pmu) {
\t\tfor (size_t i = 0; i < ARRAY_SIZE(pmu_events__common); i++) {
\t\t\tif (!strcmp(pmu_events__common[i].pmu_name, pmu->name)) {
\t\t\t\tconst struct pmu_events_map *map = &pmu_events_map[0];

\t\t\t\twhile (strcmp("common", map->arch))
\t\t\t\t\tmap++;
\t\t\t\treturn map;
\t\t\t}
\t\t}
\t\tcpu = perf_cpu_map__min(pmu->cpus);
\t}
\treturn map_for_cpu(cpu);
}

const struct pmu_events_table *perf_pmu__find_events_table(struct perf_pmu *pmu)
{
\tconst struct pmu_events_map *map = map_for_pmu(pmu);

\tif (!map)
\t\treturn NULL;

\tif (!pmu)
\t\treturn &map->event_table;

\tfor (size_t i = 0; i < map->event_table.num_pmus; i++) {
\t\tconst struct pmu_table_entry *table_pmu = &map->event_table.pmus[i];

\t\tif (perf_pmu__name_wildcard_match(pmu, table_pmu->pmu_name))
\t\t\treturn &map->event_table;
\t}
\treturn NULL;
}

const struct pmu_events_table *perf_pmu__default_core_events_table(void)
{
\tint i = 0;

\tfor (;;) {
\t\tconst struct pmu_events_map *map = &pmu_events_map[i++];

\t\tif (!map->arch)
\t\t\tbreak;

\t\tif (!strcmp(map->cpuid, "common"))
\t\t\treturn &map->event_table;
\t}
\treturn NULL;
}

const struct pmu_metrics_table *pmu_metrics_table__find(void)
{
\tstruct perf_cpu cpu = { -1 };
\tconst struct pmu_events_map *map = map_for_cpu(cpu);

\treturn map ? &map->metric_table : NULL;
}

const struct pmu_metrics_table *pmu_metrics_table__default(void)
{
\tint i = 0;

\tfor (;;) {
\t\tconst struct pmu_events_map *map = &pmu_events_map[i++];

\t\tif (!map->arch)
\t\t\tbreak;

\t\tif (!strcmp(map->cpuid, "common"))
\t\t\treturn &map->metric_table;
\t}
\treturn NULL;
}

uint16_t pmu_metrics_table__find_e_machine(void)
{
\tstruct perf_cpu cpu = { -1 };
\tconst struct pmu_events_map *map = map_for_cpu(cpu);

\treturn map ? map->e_machine : EM_HOST;
}

const struct pmu_events_table *find_core_events_table(uint16_t e_machine, const char *cpuid)
{
\tfor (const struct pmu_events_map *tables = &pmu_events_map[0];
\t     tables->arch;
\t     tables++) {
\t\tif (pmu_events_map__e_machine_matches(tables, e_machine) &&
\t\t    !strcmp_cpuid_str(tables->e_machine, tables->cpuid, cpuid))
\t\t\treturn &tables->event_table;
\t}
\treturn NULL;
}

const struct pmu_metrics_table *find_core_metrics_table(uint16_t e_machine, const char *cpuid)
{
\tfor (const struct pmu_events_map *tables = &pmu_events_map[0];
\t     tables->arch;
\t     tables++) {
\t\tif (pmu_events_map__e_machine_matches(tables, e_machine) &&
\t\t    !strcmp_cpuid_str(tables->e_machine, tables->cpuid, cpuid))
\t\t\treturn &tables->metric_table;
\t}
\treturn NULL;
}

int pmu_for_each_core_event(pmu_event_iter_fn fn, void *data)
{
\tfor (const struct pmu_events_map *tables = &pmu_events_map[0];
\t     tables->arch;
\t     tables++) {
\t\tint ret = pmu_events_table__for_each_event(&tables->event_table,
\t\t\t\t\t\t\t   /*pmu=*/NULL, fn, data);

\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
}

int pmu_for_each_core_metric(pmu_metric_iter_fn fn, void *data)
{
\tfor (const struct pmu_events_map *tables = &pmu_events_map[0];
\t     tables->arch;
\t     tables++) {
\t\tint ret = pmu_metrics_table__for_each_metric(&tables->metric_table, fn, data);

\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
}

const struct pmu_events_table *find_sys_events_table(const char *name)
{
\tfor (const struct pmu_sys_events *tables = &pmu_sys_event_tables[0];
\t     tables->name;
\t     tables++) {
\t\tif (!strcmp(tables->name, name))
\t\t\treturn &tables->event_table;
\t}
\treturn NULL;
}

int pmu_for_each_sys_event(pmu_event_iter_fn fn, void *data)
{
\tfor (const struct pmu_sys_events *tables = &pmu_sys_event_tables[0];
\t     tables->name;
\t     tables++) {
\t\tint ret = pmu_events_table__for_each_event(&tables->event_table,
\t\t\t\t\t\t\t   /*pmu=*/NULL, fn, data);

\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
}

int pmu_for_each_sys_metric(pmu_metric_iter_fn fn, void *data)
{
\tfor (const struct pmu_sys_events *tables = &pmu_sys_event_tables[0];
\t     tables->name;
\t     tables++) {
\t\tint ret = pmu_metrics_table__for_each_metric(&tables->metric_table, fn, data);

\t\tif (ret)
\t\t\treturn ret;
\t}
\treturn 0;
}
""")

def print_metricgroups() -> None:
  assert _args is not None
  _args.output_file.write("""
const char *pmu_metrics_table__describe_metricgroup(const struct pmu_metrics_table *table,
\t\t\t\t\t\t    const char *group)
{
\tsize_t low = 0, high;

\tif (!table || !table->metricgroups || !group)
\t\treturn NULL;

\thigh = table->num_metricgroups;
\twhile (low < high) {
\t\tsize_t mid = low + (high - low) / 2;
\t\tconst char *mgroup = pmu_events__get_string(table->metricgroups[mid].name_offset);
\t\tint cmp;

\t\tif (!mgroup)
\t\t\treturn NULL;

\t\tcmp = strcmp(mgroup, group);

\t\tif (cmp == 0)
\t\t\treturn pmu_events__get_string(table->metricgroups[mid].desc_offset);
\t\telse if (cmp < 0)
\t\t\tlow = mid + 1;
\t\telse
\t\t\thigh = mid;
\t}
\treturn NULL;
}

const char *describe_metricgroup(const char *group)
{
\tconst char *desc = pmu_metrics_table__describe_metricgroup(pmu_metrics_table__find(),
\t\t\t\t\t\t\t\t   group);

\tif (desc)
\t\treturn desc;

\treturn pmu_metrics_table__describe_metricgroup(pmu_metrics_table__default(), group);
}
""")

# Upper bound on the number of workers reading JSON files in parallel.
_max_parallel_workers = 32

def _parallel_worker_count(num_tasks: int) -> int:
  return max(1, min(getattr(os, 'process_cpu_count', os.cpu_count)() or 1,
                    _max_parallel_workers, num_tasks))

def _parallel_read_json_events(task: Tuple[str, str]) -> Tuple[str, str, Sequence[JsonEvent]]:
  path, topic = task
  return path, topic, _read_json_events_impl(path, topic)

def _init_worker(std_events: dict) -> None:
  global _arch_std_events
  _arch_std_events = std_events

def main() -> None:
  global _args

  def dir_path(path: str) -> str:
    """Validate path is a directory for argparse."""
    if os.path.isdir(path):
      return path
    raise argparse.ArgumentTypeError(f'\'{path}\' is not a valid directory')

  ap = argparse.ArgumentParser()
  ap.add_argument(
      '--compress',
      default='none',
      type=_parse_compress_candidates,
      help=(
          'Comma-separated preference list for block-indexed string '
          'compression, packing strings into independently compressed ~8 KiB '
          'blocks indexed by (block_id << 16) | sub_offset (e.g. zlib,none)'
      ),
  )
  ap.add_argument(
      '--gen-dir',
      type=dir_path,
      default=None,
      help=(
          'Optional root directory of generated JSON files laid out in the '
          'same <arch>/... hierarchy as starting_dir, overlaid without copying '
          'checked-in source JSON files'
      ),
  )
  ap.add_argument(
      '--gen-manifest',
      default=None,
      help=(
          'Optional file listing generated JSON paths relative to --gen-dir '
          '(whitespace-separated); when given, only listed files are read '
          'from --gen-dir so stale files are ignored'
      ),
  )
  ap.add_argument(
      '--gen-file',
      action='append',
      default=[],
      help=(
          'Generated JSON path relative to --gen-dir (may be repeated); '
          'behaves like entries in --gen-manifest'
      ),
  )
  ap.add_argument('arch', help='Architecture name like x86')
  ap.add_argument('model', help='''Select a model such as skylake to
reduce the code size.  Normally set to "all". For architectures like
ARM64 with an implementor/model, the model must include the implementor
such as "arm/cortex-a34".''',
                  default='all')
  ap.add_argument(
      'starting_dir',
      type=dir_path,
      help='Root of tree containing architecture directories containing json files'
  )
  ap.add_argument('output_file', nargs='?', default=None)
  ap.add_argument('output_string_file', nargs='?', default=None)
  _args = ap.parse_args()
  if (_args.gen_manifest or _args.gen_file) and not _args.gen_dir:
    ap.error('--gen-manifest and --gen-file require --gen-dir')

  if _args.output_file:
    _args.output_file = open(_args.output_file, 'w', encoding='utf-8')
  else:
    _args.output_file = sys.stdout
  if _args.output_string_file:
    _args.output_string_file = open(_args.output_string_file, 'w', encoding='utf-8')

  _args.output_file.write(f"""/* SPDX-License-Identifier: GPL-2.0 */
/* THIS FILE WAS AUTOGENERATED BY `jevents.py arch={_args.arch} model={_args.model}` ! */
""")
  _args.output_file.write("""
#include <pmu-events/pmu-events.h>
#include "util/header.h"
#include "util/pmu.h"
#include <dwarf-regs.h>
#include <elf.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/*
 * Offset passed to pmu_events__get_string(): a flat byte offset into
 * big_c_string[] when uncompressed, or (block_id << 16) | sub_offset into
 * ~8 KiB compressed blocks when built with block-indexed string compression.
 */
struct compact_pmu_event {
\tuint32_t offset;
};

struct pmu_table_entry {
\tconst struct compact_pmu_event *entries;
\tconst char *pmu_name;
\tuint32_t num_entries;
};

""")
  archs = []
  for item in os.scandir(_args.starting_dir):
    if not item.is_dir() or not metric.IsValidDirName(item.name):
      continue
    if item.name == _args.arch or _args.arch == 'all' or item.name == 'test' or item.name == 'common':
      archs.append(item.name)

  if len(archs) < 2 and _args.arch != 'none':
    raise IOError(f'Missing architecture directory \'{_args.arch}\'')

  archs.sort()
  arch_std_files: Dict[str, Dict[str, str]] = {arch: {} for arch in archs}
  arch_model_files: Dict[str, Dict[Tuple[str, ...], Dict[str, str]]] = {
      arch: collections.defaultdict(dict) for arch in archs
  }

  def scan_arch_tree(arch: str, path: str, parents: Tuple[str, ...],
                     skip_generated: bool) -> None:
    """Populate arch_std_files and arch_model_files from a directory tree."""
    assert _args is not None
    for item in sorted(os.scandir(path), key=lambda e: e.name):
      if item.is_dir():
        if not metric.IsValidDirName(item.name):
          continue
        next_parents = parents + (item.name,)
        if len(next_parents) > 4 or not _parents_match_model(next_parents, _args.model):
          continue
        scan_arch_tree(arch, item.path, next_parents, skip_generated)
      elif item.is_file() and metric.IsValidJsonFilename(
          item.name, skip_generated=skip_generated):
        if len(parents) == 0:
          arch_std_files[arch][item.name] = item.path
        elif len(parents) <= 4:
          arch_model_files[arch][parents][item.name] = item.path

  skip_src_generated = bool(_args.gen_dir)
  for arch in archs:
    scan_arch_tree(arch, f'{_args.starting_dir}/{arch}', (), skip_src_generated)

  if _args.gen_dir:
    if _args.gen_manifest or _args.gen_file:
      gen_rel_paths: list[str] = []
      if _args.gen_manifest:
        with open(_args.gen_manifest, encoding='utf-8') as f:
          gen_rel_paths.extend(f.read().split())
      gen_rel_paths.extend(_args.gen_file)
      for raw_rel in gen_rel_paths:
        rel_path = raw_rel.strip().replace('\\', '/')
        if not rel_path:
          continue
        parts = rel_path.split('/')
        if len(parts) < 2:
          raise ValueError(f"Invalid generated JSON relative path '{rel_path}'")
        arch = parts[0]
        if not metric.IsValidDirName(arch):
          raise ValueError(f"Invalid generated JSON architecture in '{rel_path}'")
        if arch not in arch_model_files:
          continue
        parents = tuple(parts[1:-1])
        if any(not metric.IsValidDirName(p) for p in parents):
          raise ValueError(f"Invalid generated JSON directory in '{rel_path}'")
        filename = parts[-1]
        if not metric.IsValidJsonFilename(filename):
          continue
        full_path = os.path.join(_args.gen_dir, rel_path)
        if not os.path.isfile(full_path):
          raise FileNotFoundError(f"Missing generated JSON file '{full_path}'")
        if len(parents) == 0:
          arch_std_files[arch][filename] = full_path
        elif len(parents) <= 4 and _parents_match_model(parents, _args.model):
          arch_model_files[arch][parents][filename] = full_path
    else:
      for arch in archs:
        gen_arch_path = f'{_args.gen_dir}/{arch}'
        if os.path.isdir(gen_arch_path):
          scan_arch_tree(arch, gen_arch_path, (), skip_generated=False)

  import concurrent.futures
  tasks: list[Tuple[str, str]] = []
  for arch in archs:
    preprocess_arch_std_files(arch_std_files[arch], arch)
    for parents in sorted(arch_model_files[arch]):
      for filename, full_path in sorted(arch_model_files[arch][parents].items()):
        if not filename.endswith('metricgroups.json'):
          tasks.append((full_path, get_topic(filename)))

  with concurrent.futures.ProcessPoolExecutor(max_workers=_parallel_worker_count(len(tasks)),
                                              initializer=_init_worker,
                                              initargs=(_arch_std_events,)) as executor:
    for path, topic, events in executor.map(_parallel_read_json_events, tasks):
      _json_cache[(path, topic)] = events

  for arch in archs:
    for parents in sorted(arch_model_files[arch]):
      for filename, full_path in sorted(arch_model_files[arch][parents].items()):
        try:
          preprocess_one_file(parents, filename, full_path)
        except Exception as e:
          raise RuntimeError(f"Action failure for '{filename}' in {list(parents)}") from e

  assert _bcs is not None
  use_blocks = bool(_args.output_string_file) and _args.compress[0] != 'none'
  comp_output: Optional[CompressedStringOutput] = None
  if use_blocks:
    _bcs.compute(blocked=True)
    comp_output = _select_compressor(_args.compress, _bcs.blocks)
    if comp_output is None:
      _bcs.compute(blocked=False)
  else:
    _bcs.compute(blocked=False)
  _args.output_file.write('/* clang-format off */\n')
  if not _args.output_string_file:
    _args.output_file.write('static const char big_c_string[] =\n')
    if _bcs.big_string:
      for s in _bcs.big_string:
        _args.output_file.write(s)
    else:
      _args.output_file.write('""\n')
    _args.output_file.write(';\n\n')
    _args.output_file.write("""static inline const char *pmu_events__get_string(uint32_t offset)
{
\treturn &big_c_string[offset];
}

""")
  else:
    if comp_output is not None:
      write_compressed_string_file(_args.output_string_file, _bcs.blocks, comp_output)
    else:
      _args.output_string_file.write('/* SPDX-License-Identifier: GPL-2.0 */\n')
      _args.output_string_file.write('/* Autogenerated by jevents.py */\n')
      _args.output_string_file.write('#include <stdint.h>\n\n')
      _args.output_string_file.write('const char *pmu_events__get_string(uint32_t offset);\n\n')
      _args.output_string_file.write('/* clang-format off */\n')
      _args.output_string_file.write('static const char big_c_string[] =\n')
      if _bcs.big_string:
        for s in _bcs.big_string:
          _args.output_string_file.write(s)
      else:
        _args.output_string_file.write('""\n')
      _args.output_string_file.write(';\n')
      _args.output_string_file.write('/* clang-format on */\n\n')
      _args.output_string_file.write("""const char *pmu_events__get_string(uint32_t offset)
{
\treturn &big_c_string[offset];
}
""")
    _args.output_file.write('const char *pmu_events__get_string(uint32_t offset);\n\n')
  for arch in archs:
    for parents in sorted(arch_model_files[arch]):
      process_model_files(parents, arch_model_files[arch][parents])

  print_metricgroup_tables()
  print_mapping_table(archs)
  print_system_mapping_table()
  _args.output_file.write('/* clang-format on */\n')
  print_metric_table_functions()
  print_metricgroups()
  _args.output_file.close()
  if _args.output_string_file:
    _args.output_string_file.close()

if __name__ == '__main__':
  main()
