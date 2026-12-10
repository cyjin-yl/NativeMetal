#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build and test the real A650 offline compiler; never submit work to a GPU."""

import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import signal
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[3]
AIR = ROOT / "cpp" / "air-to-nir"
MESA_LIBRARIES = [
    "src/freedreno/ir3/libfreedreno_ir3.a",
    "src/freedreno/isa/libir3encode.a",
    "src/freedreno/isa/libir3decode.a",
    "src/freedreno/common/libfreedreno_common.a",
    "src/compiler/nir/libnir.a",
    "src/compiler/isaspec/libisaspec.a",
    "src/compiler/libcompiler.a",
    "src/util/libmesa_util.a",
    "src/c11/impl/libmesa_util_c11.a",
    "src/util/libmesa_util_simd.a",
    "src/util/blake3/libblake3.a",
]


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mesa-src", type=Path, required=True)
    parser.add_argument("--mesa-build", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True,
                        help="fresh directory for binaries, logs and shader artifacts")
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--timeout-seconds", type=int, default=600,
                        help="maximum duration of each build/test subprocess")
    parser.add_argument("--cxx", default="g++")
    parser.add_argument("--no-leak-check", action="store_true",
                        help="disable only LeakSanitizer for environments running under ptrace")
    args = parser.parse_args()
    check(args.jobs > 0 and args.timeout_seconds > 0, "jobs and timeout must be positive")
    source, build, output = (p.resolve() for p in
                             (args.mesa_src, args.mesa_build, args.output_dir))
    check(not output.exists() or not any(output.iterdir()), "output directory must be empty")
    output.mkdir(parents=True, exist_ok=True)
    logs, objects, artifacts = (output / name for name in ("logs", "objects", "artifacts"))
    for directory in (logs, objects, artifacts):
        directory.mkdir()
    env = {key: value for key, value in os.environ.items()
           if not key.startswith(("NM_AIR_", "NATIVE_METAL_", "IR3_"))}
    env["ASAN_OPTIONS"] = f"detect_leaks={int(not args.no_leak_check)}:halt_on_error=1"
    env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"

    def run(command, name):
        command = [str(part) for part in command]
        print("+ " + name, flush=True)
        command_text = "+ " + shlex.join(command) + "\n"
        with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True, env=env, start_new_session=True) as process:
            try:
                text, _ = process.communicate(timeout=args.timeout_seconds)
            except subprocess.TimeoutExpired:
                os.killpg(process.pid, signal.SIGKILL)
                text, _ = process.communicate()
                (logs / (name + ".log")).write_text(command_text + text)
                raise RuntimeError(f"{name} exceeded {args.timeout_seconds}s") from None
        (logs / (name + ".log")).write_text(command_text + text)
        if process.returncode:
            print(text, file=sys.stderr)
            raise RuntimeError(f"{name} failed with exit code {process.returncode}")
        return text

    pin = json.loads((ROOT / "manifests/mesa_pin.json").read_text())["mesa_commit"]
    actual = run(["git", "-C", source, "rev-parse", "HEAD"], "mesa-revision").strip()
    check(actual == pin, f"Mesa revision {actual} differs from repository pin {pin}")
    dirty = run(["git", "-C", source, "status", "--porcelain", "--untracked-files=no"],
                "mesa-worktree")
    check(not dirty.strip(), "Mesa has tracked modifications; use a clean pinned source tree")
    meson_info = json.loads((build / "meson-info/meson-info.json").read_text())
    check(Path(meson_info["directories"]["source"]).resolve() == source and
          Path(meson_info["directories"]["build"]).resolve() == build,
          "Mesa build directory was configured for a different source/build path")
    build_options = {item["name"]: item["value"] for item in
                     json.loads((build / "meson-info/intro-buildoptions.json").read_text())}
    check(build_options["buildtype"] == "release" and
          build_options["b_ndebug"] in ("true", "if-release", True),
          "Mesa release ABI is required by air_to_nir_internal.hpp")
    check(build_options["llvm"] == "disabled" and not build_options["vulkan-drivers"],
          "use the offline Mesa configuration with LLVM and Vulkan drivers disabled")
    mesa_git_header = (build / "src/git_sha1.h").read_text()
    check(f"git-{pin[:10]}" in mesa_git_header,
          "Mesa generated git_sha1.h does not match the pinned source revision")
    for library in MESA_LIBRARIES:
        check((build / library).is_file(), f"missing Mesa library: {build / library}")
    nir_members = run(["ar", "t", build / "src/compiler/nir/libnir.a"], "nir-members")
    check("nir_stub" not in nir_members and "nir.c.o" in nir_members,
          "real Mesa NIR is required; a headers-only/stub library cannot pass")
    decoder = build / "src/freedreno/isa/ir3-disasm"
    check(decoder.is_file(), "build the pinned Mesa ir3-disasm target")

    flags = [
        args.cxx, "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        "-DNM_AIR_HAS_MESA=1", "-DNDEBUG",
        "-DUTIL_ARCH_LITTLE_ENDIAN=1", "-DUTIL_ARCH_BIG_ENDIAN=0",
        "-DHAVE_PTHREAD=1", "-DHAVE_TIMESPEC_GET=1", "-DHAVE_STRUCT_TIMESPEC=1",
        "-I", AIR / "include", "-I", AIR / "src",
    ]
    for directory in ("include", "src", "src/compiler", "src/compiler/nir",
                      "src/freedreno", "src/freedreno/common", "src/freedreno/ir3"):
        flags += ["-isystem", source / directory]
    for directory in ("src", "src/compiler", "src/compiler/nir",
                      "src/freedreno/ir3", "src/freedreno/isa"):
        flags += ["-isystem", build / directory]
    libraries = ["-Wl,--start-group"] + [build / lib for lib in MESA_LIBRARIES]
    libraries += ["-Wl,--end-group", "-lpthread", "-lm", "-ldl", "-lz"]
    sources = ["mtlb_parser.cpp", "bitcode_reader.cpp", "air_metadata.cpp",
               "air_to_nir.cpp", "ir3_pipeline.cpp", "air_to_nir_cabi.cpp", "air_cache.cpp"]

    def compile_object(filename):
        target = objects / (filename + ".o")
        run(flags + ["-c", AIR / "src" / filename, "-o", target], filename)
        return target

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as executor:
        compiled = list(executor.map(compile_object, sources))
    test = output / "test_a650_offline"
    cli = output / "nm_air_precompile"
    run(flags + [AIR / "tests/test_a650_offline.cpp"] + compiled + libraries +
        ["-o", test], "link-test")
    run(flags + [AIR / "tools/nm_air_precompile.cpp"] + compiled + libraries +
        ["-o", cli], "link-cli")
    # Retain the standalone parser/C ABI build contract too.
    run([args.cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror",
         "-I", AIR / "include", "-I", AIR / "src", "-c",
         AIR / "src/air_to_nir_cabi.cpp", "-o", objects / "cabi-no-mesa.o"],
        "cabi-no-mesa")
    print(run([test, AIR / "tests/a650_compute.bc", artifacts], "offline-suite"), end="")

    expected = {
        "a650_compute": ("06050002", ("stib",)),
        "a650_half_fma": ("06050002", ("ldib", "stib", "mad.f16")),
        "a650_subgroup": ("06050002", ("shfl.xor", "stib")),
        "a650_fragment": ("06050002", ("mad.f32",)),
        "a740_compute": ("43050a01", ("stib",)),
    }
    for stem, (chip, tokens) in expected.items():
        binary = artifacts / (stem + ".ir3.bin")
        decoded = run([decoder, "-c", chip, binary], "decode-" + stem)
        (artifacts / (stem + ".independent-disasm.txt")).write_text(decoded)
        check(re.search(r"\bend\b", decoded), f"{stem}: missing end instruction")
        check(not re.search(r"unknown|invalid|unrecognized", decoded, re.IGNORECASE),
              f"{stem}: decoder rejected an instruction")
        for token in tokens:
            check(token in decoded, f"{stem}: missing {token} in independent decode")
    print("[PASS] emitted A650/A740 binaries independently decoded with their exact chip IDs")

    cli_command = [cli, artifacts / "a650_compute.metallib", "--chip", "a650",
                   "--cache-dir", artifacts / "cli-cache"]
    first = json.loads(run(cli_command, "cli-cold"))
    second = json.loads(run(cli_command, "cli-warm"))
    check(first["pass"] == 3 and first["fail"] == 0 and
          first["cache_stores"] == 3 and first["cache_hits"] == 0,
          f"CLI cold compile did not produce all real kernels: {first}")
    check(second["pass"] == 3 and second["fail"] == 0 and
          second["cache_hits"] == 3 and second["cache_stores"] == 0,
          f"CLI warm compile did not load all cached kernels: {second}")
    print("[PASS] --chip a650 CLI compiles all kernels, then loads all from cache")
    dependencies = run(["ldd", cli], "cli-dependencies")
    check(not re.search(r"llvm|vulkan|turnip|metal2vulkan|gallium|softpipe",
                        dependencies, re.IGNORECASE),
          "offline compiler linked an unexpected runtime dependency")
    summary = {
        "scope": "offline-codegen-only",
        "gpu_execution_tested": False,
        "mesa_commit": actual,
        "mesa_source_directory": str(source),
        "mesa_build_directory": str(build),
        "mesa_buildtype": build_options["buildtype"],
        "mesa_library_sha256": {
            library: hashlib.sha256((build / library).read_bytes()).hexdigest()
            for library in MESA_LIBRARIES
        },
        "a650_chip_id": "0x06050002",
        "a740_control_chip_id": "0x43050a01",
        "native_sources_sanitizers": ["address", "undefined"],
        "leak_check_enabled": not args.no_leak_check,
        "mesa_archives_sanitized": False,
        "shader_sha256": {
            path.name: hashlib.sha256(path.read_bytes()).hexdigest()
            for path in sorted(artifacts.glob("*.ir3.bin"))
        },
        "fixture_sha256": hashlib.sha256((AIR / "tests/a650_compute.bc").read_bytes()).hexdigest(),
        "cli_cold": first,
        "cli_warm": second,
    }
    (artifacts / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(f"[PASS] real A650 offline validation; artifacts: {artifacts}")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, RuntimeError, subprocess.SubprocessError, ValueError) as error:
        print(f"[FAIL] {error}", file=sys.stderr)
        sys.exit(1)
