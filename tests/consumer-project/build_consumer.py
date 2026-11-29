#!/usr/bin/env python3
"""Configure, build, and run an independent CMake consumer of magpie."""

import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from typing import List


def run(command: List[str], env=None) -> int:
    print("$ " + " ".join(command), flush=True)
    return subprocess.run(command, check=False, env=env).returncode


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--consumer-source", required=True)
    parser.add_argument("--magpie-source", required=True)
    parser.add_argument("--binary-dir", required=True)
    parser.add_argument("--generator", required=True)
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--configuration", required=True)
    parser.add_argument("--sanitizer", required=True)
    parser.add_argument("--cache-line", required=True)
    parser.add_argument("--shared", choices=("ON", "OFF"), required=True)
    parser.add_argument("--queue-backend", choices=("mutex", "mpmc"), default="mutex")
    parser.add_argument("--work-stealing", choices=("ON", "OFF"), default="OFF")
    parser.add_argument("--parking-backend", choices=("cv", "eventcount"), default="cv")
    parser.add_argument("--eventcount-backend", choices=("auto", "generic", "futex"), default="auto")
    parser.add_argument("--installed", action="store_true")
    args = parser.parse_args()

    common = ["-G", args.generator, f"-DCMAKE_CXX_COMPILER={args.compiler}"]
    library_options = [
        f"-DCMAKE_BUILD_TYPE={args.configuration}",
        f"-DMAGPIE_SANITIZER={args.sanitizer}",
        f"-DMAGPIE_CACHE_LINE={args.cache_line}",
        f"-DMAGPIE_BUILD_SHARED={args.shared}",
        f"-DMAGPIE_QUEUE_BACKEND={args.queue_backend}",
        f"-DMAGPIE_ENABLE_WORK_STEALING={args.work_stealing}",
        f"-DMAGPIE_PARKING_BACKEND={args.parking_backend}",
        f"-DMAGPIE_EVENTCOUNT_BACKEND={args.eventcount_backend}",
        "-DBUILD_TESTING=OFF",
    ]
    if args.installed:
        workspace = Path(args.binary_dir).resolve()
        workspace.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=workspace) as temp:
            temp = Path(temp)
            library = temp / "library"
            staged = temp / "staged"
            relocated = temp / "relocated"
            config_args = ["--config", args.configuration] if args.configuration else []
            install_prefix = f"-DCMAKE_INSTALL_PREFIX={staged}"
            if run(["cmake", "-S", args.magpie_source, "-B", str(library), *common,
                    *library_options, install_prefix]) != 0:
                return 1
            if run(["cmake", "--build", str(library), "--parallel", "2", *config_args]) != 0:
                return 1
            if run(["cmake", "--install", str(library), *config_args]) != 0:
                return 1
            staged.rename(relocated)
            env = os.environ.copy()
            if os.name == "nt":
                env["PATH"] = str(relocated / "bin") + os.pathsep + env.get("PATH", "")
            configure = [*common, f"-DCMAKE_PREFIX_PATH={relocated}",
                         f"-DMAGPIE_EXPECT_BUILD_TYPE={args.configuration}"]
            # Mixing debug and release CRTs is unsupported by MSVC.
            consumer_config = args.configuration if os.name == "nt" else "Debug"
            return consume(args, str(temp / "consumer"), consumer_config, configure, env)
    configure = [*common, *library_options, f"-DMAGPIE_SOURCE_DIR={args.magpie_source}"]
    return consume(args, args.binary_dir, args.configuration, configure)


def consume(args, binary_dir: str, configuration: str, options: List[str], env=None) -> int:
    configure = ["cmake", "-S", args.consumer_source, "-B", binary_dir, *options,
                 f"-DMAGPIE_EXPECT_SHARED={args.shared}", f"-DCMAKE_BUILD_TYPE={configuration}"]
    if run(configure) != 0:
        return 1

    build = ["cmake", "--build", binary_dir, "--target", "magpie_external_consumer", "--parallel", "2"]
    if configuration:
        build.extend(["--config", configuration])
    if run(build) != 0:
        return 1

    ctest = ["ctest", "--test-dir", binary_dir, "--output-on-failure"]
    if configuration:
        ctest.extend(["-C", configuration])
    return run(ctest, env)


if __name__ == "__main__":
    sys.exit(main())
