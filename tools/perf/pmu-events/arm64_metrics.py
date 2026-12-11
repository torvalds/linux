#!/usr/bin/env python3
# SPDX-License-Identifier: (LGPL-2.1 OR BSD-2-Clause)
import argparse
import os
from metric import (JsonEncodeMetric, JsonEncodeMetricGroupDescriptions,
                    LoadAllModelEvents, LoadEvents, MetricGroup,
                    WriteMetricsOutput)
from common_metrics import Cycles

# Global command line arguments.
_args = None


def main() -> None:
    global _args

    def dir_path(path: str) -> str:
        """Validate path is a directory for argparse."""
        if os.path.isdir(path):
            return path
        raise argparse.ArgumentTypeError(
            f'\'{path}\' is not a valid directory')

    parser = argparse.ArgumentParser(description="ARM perf json generator")
    parser.add_argument(
        "-metricgroups", help="Generate metricgroups data", action='store_true')
    parser.add_argument(
        "--output-dir",
        default=None,
        help="Write both extra-metrics.json and extra-metricgroups.json under this root directory")
    parser.add_argument("vendor", help="e.g. arm")
    parser.add_argument("model", help="e.g. neoverse-n1 (comma-separated with --output-dir)")
    parser.add_argument(
        'events_path',
        type=dir_path,
        help='Root of tree containing architecture directories containing json files'
    )
    _args = parser.parse_args()
    if _args.output_dir and _args.metricgroups:
        parser.error("--output-dir cannot be combined with -metricgroups")
    if not _args.output_dir and "," in _args.model:
        parser.error("Multiple comma-separated models require --output-dir")

    def generate_model(model: str, preloaded_all_events=None) -> MetricGroup:
        assert _args is not None
        _args.model = model
        directory = f"{_args.events_path}/arm64/{_args.vendor}/{model}/"
        LoadEvents(directory, preloaded_all_events=preloaded_all_events)
        return MetricGroup("", [
            Cycles(),
        ])

    if _args.output_dir:
        models = [m.strip() for m in _args.model.split(",") if m.strip()]
        if models:
            preloaded = LoadAllModelEvents(
                f"{_args.events_path}/arm64",
                f"{_args.vendor}/{models[0]}")
            for model in models:
                WriteMetricsOutput(_args.output_dir, f"arm64/{_args.vendor}/{model}",
                                   generate_model(model, preloaded))
    else:
        all_metrics = generate_model(_args.model)
        if _args.metricgroups:
            print(JsonEncodeMetricGroupDescriptions(all_metrics))
        else:
            print(JsonEncodeMetric(all_metrics))


if __name__ == '__main__':
    main()
