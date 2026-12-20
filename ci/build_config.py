#!/usr/bin/env python3
"""Validate and build grblHAL RP2040/RP2350 firmware configs (in-repo CI).

Lives in ci/ inside the driver repository; builds the checkout it sits in.

Subcommands
  check                 Validate ci/toolchain.yml and every ci/configs/*.yml.
  matrix                Print the GitHub Actions job matrix as JSON.
  build --config FILE   Configure, compile and collect one firmware image.

Needs Python 3.9+ and PyYAML. Paths are resolved relative to this file, so it
can be run from any directory.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path

import yaml

CI_DIR = Path(__file__).resolve().parent
ROOT = CI_DIR.parent                      # driver repository root
CONFIG_DIR = CI_DIR / "configs"
TOOLCHAIN_FILE = CI_DIR / "toolchain.yml"
DEFAULTS_FILE = CI_DIR / "defaults.yml"     # optional shared base for every config

NAME_RE = re.compile(r"^[a-z0-9][a-z0-9._-]*$")
SYMBOL_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
CMAKE_KEY_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
REPO_RE = re.compile(r"^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$")
SHA_RE = re.compile(r"^[0-9a-f]{40}$")
DEFINE_RE = re.compile(r"^\s*#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)")

CONFIG_KEYS = {"name", "description", "pico_board", "pico_platform",
               "build_type", "cmake", "symbols",
               "inherit_driver_json", "use_my_machine_h", "unset"}
# Keys defaults.yml may set (everything except per-config identity and `unset`).
DEFAULT_KEYS = CONFIG_KEYS - {"name", "description", "unset"}
REQUIRED_CONFIG_KEYS = {"name", "pico_board", "symbols"}
BUILD_TYPES = {"Release", "Debug", "RelWithDebInfo", "MinSizeRel"}
PICO_PLATFORMS = {"rp2040", "rp2350", "rp2350-arm-s", "rp2350-riscv"}
# Set by this script; a config must not override them through `cmake:`.
RESERVED_CMAKE = {"PICO_SDK_PATH", "PICO_BOARD", "PICO_PLATFORM",
                  "CMAKE_BUILD_TYPE", "CMAKE_PROJECT_INCLUDE",
                  "picotool_DIR"}
# Outputs of the firmware target kept as artifacts, by full extension after the target name.
ARTIFACT_EXTS = (".uf2", ".elf", ".bin", ".elf.map", ".map")


class ConfigError(Exception):
    pass


# --------------------------------------------------------------------------
# Loading and validation
# --------------------------------------------------------------------------

def load_yaml(path: Path) -> dict:
    try:
        data = yaml.safe_load(path.read_text(encoding="utf-8"))
    except yaml.YAMLError as exc:
        raise ConfigError(f"{path.name}: invalid YAML: {exc}") from exc
    if not isinstance(data, dict):
        raise ConfigError(f"{path.name}: top level must be a mapping")
    return data


def load_toolchain() -> dict:
    tc = load_yaml(TOOLCHAIN_FILE)
    for section in ("pico_sdk", "picotool"):
        block = tc.get(section)
        if not isinstance(block, dict):
            raise ConfigError(f"toolchain.yml: missing `{section}:` block")
        for key in ("repo", "ref"):
            val = block.get(key)
            if not isinstance(val, str) or not val.strip():
                raise ConfigError(f"toolchain.yml: {section}.{key} must be a non-empty string")
        if not REPO_RE.match(block["repo"]):
            raise ConfigError(f"toolchain.yml: {section}.repo must be owner/name")
    bl = tc.get("flexgpio_bootloader")
    if bl is not None:
        if not isinstance(bl, dict):
            raise ConfigError("toolchain.yml: flexgpio_bootloader must be a mapping")
        for key in ("repo", "ref"):
            if not isinstance(bl.get(key), str) or not bl[key].strip():
                raise ConfigError(f"toolchain.yml: flexgpio_bootloader.{key} must be a non-empty string")
        if not REPO_RE.match(bl["repo"]):
            raise ConfigError("toolchain.yml: flexgpio_bootloader.repo must be owner/name")
        bl.setdefault("pico_board", "pico")
        if not isinstance(bl["pico_board"], str) or not bl["pico_board"]:
            raise ConfigError("toolchain.yml: flexgpio_bootloader.pico_board must be a non-empty string")
    return tc


def symbol_line(name: str, value) -> str:
    if value is True or value is None or value == "":
        return f"#define {name}"
    if isinstance(value, bool):  # False
        raise ConfigError(f"symbol {name}: `false` is ambiguous; delete the line instead")
    if isinstance(value, (int, float)):
        return f"#define {name} {value}"
    if isinstance(value, str):
        if "\n" in value:
            raise ConfigError(f"symbol {name}: value must be a single line")
        return f"#define {name} {value}"
    raise ConfigError(f"symbol {name}: unsupported value type {type(value).__name__}")


def cmake_value(key: str, value) -> str:
    if isinstance(value, bool):
        return "ON" if value else "OFF"
    if isinstance(value, (int, float, str)):
        return str(value)
    raise ConfigError(f"cmake.{key}: unsupported value type {type(value).__name__}")


def load_defaults() -> dict:
    if not DEFAULTS_FILE.is_file():
        return {}
    d = load_yaml(DEFAULTS_FILE)
    bad = set(d) - DEFAULT_KEYS
    if bad:
        raise ConfigError(f"defaults.yml: key(s) not allowed in defaults: {', '.join(sorted(bad))}")
    for k in ("cmake", "symbols"):
        if k in d and d[k] is not None and not isinstance(d[k], dict):
            raise ConfigError(f"defaults.yml: {k} must be a mapping")
    return d


def merge_with_defaults(cfg: dict, where: str) -> dict:
    """defaults.yml first, then the config on top.

    `cmake` and `symbols` merge key by key (config wins); every other key is
    replaced whole. `unset:` lists symbols to drop from the defaults.
    """
    d = load_defaults()
    merged = {k: v for k, v in d.items() if k not in ("cmake", "symbols")}
    merged["cmake"] = dict(d.get("cmake") or {})
    merged["symbols"] = dict(d.get("symbols") or {})
    unset = cfg.get("unset") or []
    if not isinstance(unset, list) or not all(isinstance(u, str) for u in unset):
        raise ConfigError(f"{where}: unset must be a list of symbol names")
    for sym in unset:
        if sym not in merged["symbols"]:
            raise ConfigError(f"{where}: unset {sym}: not set in defaults.yml (typo?)")
        if sym in (cfg.get("symbols") or {}):
            raise ConfigError(f"{where}: {sym} is both unset and set")
        del merged["symbols"][sym]
    for k, v in cfg.items():
        if k == "unset":
            continue
        if k in ("cmake", "symbols"):
            if v is not None and not isinstance(v, dict):
                raise ConfigError(f"{where}: {k} must be a mapping")
            merged[k].update(v or {})
        else:
            merged[k] = v
    merged["_unset"] = list(unset)
    own = cfg.get("symbols") or {}
    merged["_symsrc"] = {k: ("config" if k in own else "defaults.yml")
                         for k in merged["symbols"]}
    return merged


def load_config(path: Path) -> dict:
    raw = load_yaml(path)
    where = path.name
    unknown_raw = set(raw) - CONFIG_KEYS
    if unknown_raw:
        raise ConfigError(f"{where}: unknown key(s): {', '.join(sorted(unknown_raw))}")
    for k in ("name",):
        if k not in raw:
            raise ConfigError(f"{where}: missing key: {k}")
    cfg = merge_with_defaults(raw, where)

    unknown = set(cfg) - CONFIG_KEYS - {"_unset", "_symsrc"}
    if unknown:
        raise ConfigError(f"{where}: unknown key(s): {', '.join(sorted(unknown))}")
    missing = REQUIRED_CONFIG_KEYS - set(cfg)
    if missing:
        raise ConfigError(f"{where}: missing key(s): {', '.join(sorted(missing))}")

    name = cfg["name"]
    if not isinstance(name, str) or not NAME_RE.match(name):
        raise ConfigError(f"{where}: name must match {NAME_RE.pattern}")
    if path.stem != name:
        raise ConfigError(f"{where}: file name must be {name}.yml to match `name`")

    if not isinstance(cfg["pico_board"], str) or not cfg["pico_board"]:
        raise ConfigError(f"{where}: pico_board must be a non-empty string")
    plat = cfg.setdefault("pico_platform", None)
    if plat is not None and plat not in PICO_PLATFORMS:
        raise ConfigError(f"{where}: pico_platform must be one of {sorted(PICO_PLATFORMS)}")
    bt = cfg.setdefault("build_type", "Release")
    if bt not in BUILD_TYPES:
        raise ConfigError(f"{where}: build_type must be one of {sorted(BUILD_TYPES)}")
    cfg.setdefault("description", "")
    for flag, default in (("inherit_driver_json", True), ("use_my_machine_h", False)):
        val = cfg.setdefault(flag, default)
        if not isinstance(val, bool):
            raise ConfigError(f"{where}: {flag} must be true or false")

    cmake = cfg.get("cmake") or {}
    if not isinstance(cmake, dict):
        raise ConfigError(f"{where}: cmake must be a mapping")
    for key, val in cmake.items():
        if not isinstance(key, str) or not CMAKE_KEY_RE.match(key):
            raise ConfigError(f"{where}: invalid cmake option name {key!r}")
        if key in RESERVED_CMAKE:
            raise ConfigError(f"{where}: cmake.{key} is set by the builder; use the "
                              "dedicated config key instead")
        cmake_value(key, val)
    cfg["cmake"] = cmake

    symbols = cfg.get("symbols") or {}
    if not isinstance(symbols, dict):
        raise ConfigError(f"{where}: symbols must be a mapping")
    boards = [s for s in symbols if isinstance(s, str) and s.startswith("BOARD_")]
    if len(boards) > 1:
        raise ConfigError(f"{where}: more than one BOARD_ symbol: {', '.join(boards)}")
    for key, val in symbols.items():
        if not isinstance(key, str) or not SYMBOL_RE.match(key):
            raise ConfigError(f"{where}: invalid symbol name {key!r}")
        try:
            symbol_line(key, val)
        except ConfigError as exc:
            raise ConfigError(f"{where}: {exc}") from None
    cfg["symbols"] = symbols

    return cfg


def all_configs() -> list[Path]:
    paths = sorted(CONFIG_DIR.glob("*.yml")) + sorted(CONFIG_DIR.glob("*.yaml"))
    if not paths:
        raise ConfigError("configs/: no *.yml files found")
    return paths


def resolve_config_path(arg: str) -> Path:
    p = Path(arg)
    candidates = [p, ROOT / p, CONFIG_DIR / p, CONFIG_DIR / f"{arg}.yml"]
    for c in candidates:
        if c.is_file():
            return c.resolve()
    raise ConfigError(f"config not found: {arg}")


# --------------------------------------------------------------------------
# Subcommands
# --------------------------------------------------------------------------

def cmd_check(args) -> int:
    errors = []
    try:
        load_toolchain()
    except ConfigError as exc:
        errors.append(str(exc))
    try:
        paths = all_configs()
    except ConfigError as exc:
        errors.append(str(exc))
        paths = []
    try:
        load_defaults()
    except ConfigError as exc:
        errors.append(str(exc))
    seen: dict[str, str] = {}
    for path in paths:
        try:
            cfg = load_config(path)
            print(f"ok   {path.relative_to(ROOT)}")
            key = json.dumps({k: v for k, v in cfg.items()
                              if k not in ("name", "description", "_unset", "_symsrc")},
                             sort_keys=True, default=str)
            if key in seen:
                errors.append(f"{path.name}: identical build to {seen[key]} "
                              "(same settings after defaults are applied)")
            else:
                seen[key] = path.name
        except ConfigError as exc:
            errors.append(str(exc))
    for e in errors:
        print(f"FAIL {e}", file=sys.stderr)
    return 1 if errors else 0


def cmd_matrix(args) -> int:
    up = load_toolchain()
    if args.config:
        paths = [resolve_config_path(args.config)]
    else:
        paths = all_configs()
    include = []
    for path in paths:
        cfg = load_config(path)
        include.append({
            "name": cfg["name"],
            "config": str(path.relative_to(ROOT)),
        })
    out = {"include": include}
    text = json.dumps(out, separators=(",", ":"))
    gh_out = os.environ.get("GITHUB_OUTPUT")
    if gh_out and args.github_output:
        with open(gh_out, "a", encoding="utf-8") as fh:
            fh.write(f"matrix={text}\n")
            fh.write(f"pico_sdk_ref={up['pico_sdk']['ref']}\n")
            fh.write(f"pico_sdk_repo={up['pico_sdk']['repo']}\n")
            fh.write(f"picotool_ref={up['picotool']['ref']}\n")
            fh.write(f"picotool_repo={up['picotool']['repo']}\n")
            bl = up.get("flexgpio_bootloader") or {}
            fh.write(f"bootloader_repo={bl.get('repo', '')}\n")
            fh.write(f"bootloader_ref={bl.get('ref', '')}\n")
            fh.write(f"bootloader_board={bl.get('pico_board', '')}\n")
    print(json.dumps(out, indent=2))
    return 0


def git(cwd: Path, *argv: str) -> str:
    return subprocess.run(["git", "-C", str(cwd), *argv], check=True,
                          capture_output=True, text=True).stdout.strip()


def find_my_machine(driver_dir: Path) -> Path | None:
    for rel in ("my_machine.h", "src/my_machine.h", "main/my_machine.h"):
        p = driver_dir / rel
        if p.is_file():
            return p
    return None


def check_my_machine_conflicts(driver_dir: Path, symbols: dict) -> tuple[list[str], list[str]]:
    """Compare config symbols with what my_machine.h #defines.

    Returns (errors, warnings). A define at file scope that is not wrapped in
    `#ifndef SAME_SYMBOL` silently beats the config (the generated header is
    force-included first), so it is an error. A define inside some other
    conditional block may or may not be active, so it is a warning.
    Only used when a config sets use_my_machine_h: true.
    """
    mm = find_my_machine(driver_dir)
    if mm is None:
        return [], []
    text = mm.read_text(encoding="utf-8", errors="replace")
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)   # block comments
    stack: list[str | None] = []   # per open conditional: guarded symbol or None
    hard, soft = set(), set()
    for raw in text.splitlines():
        line = raw.split("//", 1)[0].strip()
        if m := re.match(r"#\s*ifndef\s+(\w+)", line):
            stack.append(m.group(1))
        elif re.match(r"#\s*if", line):
            stack.append(None)
        elif re.match(r"#\s*(elif|else)", line):
            if stack:
                stack[-1] = None
        elif re.match(r"#\s*endif", line):
            if stack:
                stack.pop()
        elif m := DEFINE_RE.match(line):
            sym = m.group(1)
            if not stack:
                hard.add(sym)
            elif stack[-1] == sym and len(stack) == 1:
                pass                    # #ifndef X / #define X: overridable
            else:
                soft.add(sym)
    boards_in_cfg = any(s.startswith("BOARD_") for s in symbols)
    errors = sorted(set(symbols) & hard)
    if boards_in_cfg:
        errors += sorted(d for d in hard if d.startswith("BOARD_") and d not in symbols)
    warnings = sorted((set(symbols) & soft) - set(errors))
    return errors, warnings


def merged_symbols(cfg: dict, driver_dir: Path) -> tuple[dict, dict, list[str]]:
    """Merge driver.json symbols (global, then board) under the config's own.

    This mirrors the Web Builder: it applies driver.json's top-level `symbols`
    (OVERRIDE_MY_MACHINE upstream) and the selected board's `symbols`.
    Returns (symbols, source_of_each, notes).
    """
    merged: dict = {}
    source: dict = {}
    notes: list[str] = []
    dj = driver_dir / "driver.json"
    if cfg["inherit_driver_json"] and dj.is_file():
        try:
            data = json.loads(dj.read_text(encoding="utf-8"))
        except json.JSONDecodeError as exc:
            raise ConfigError(f"driver.json in the driver checkout is invalid: {exc}") from exc
        for k, v in (data.get("symbols") or {}).items():
            merged[k], source[k] = v, "driver.json"
        board_syms = [s for s in cfg["symbols"] if s.startswith("BOARD_")]
        if board_syms:
            entry = next((b for b in data.get("boards", [])
                          if b.get("symbol") == board_syms[0]), None)
            if entry is None:
                notes.append(f"{board_syms[0]} has no entry in driver.json; no board "
                             "symbols inherited (fine for boards that only exist in your fork)")
            else:
                for k, v in (entry.get("symbols") or {}).items():
                    merged[k], source[k] = v, f"driver.json board {entry.get('name', board_syms[0])}"
    elif cfg["inherit_driver_json"]:
        notes.append("driver checkout has no driver.json; nothing inherited")
    for k, v in cfg["symbols"].items():
        merged[k], source[k] = v, cfg.get("_symsrc", {}).get(k, "config")
    if cfg["use_my_machine_h"]:
        if source.get("OVERRIDE_MY_MACHINE") == "config":
            raise ConfigError(f"{cfg['name']}: use_my_machine_h: true contradicts "
                              "OVERRIDE_MY_MACHINE in symbols")
        merged.pop("OVERRIDE_MY_MACHINE", None)
        source.pop("OVERRIDE_MY_MACHINE", None)
    elif "OVERRIDE_MY_MACHINE" not in merged:
        merged["OVERRIDE_MY_MACHINE"], source["OVERRIDE_MY_MACHINE"] = 1, "builder default"
    for k, v in merged.items():
        try:
            symbol_line(k, v)
        except ConfigError as exc:
            raise ConfigError(f"{cfg['name']}: {exc} (from {source[k]})") from None
    return merged, source, notes


def write_config_header(cfg: dict, symbols: dict, source: dict, path: Path) -> str:
    lines = [
        "/* Generated by grblhal-firmware-builder. Do not edit. */",
        f"/* config: {cfg['name']} */",
        "#ifndef GRBLHAL_CI_CONFIG_H",
        "#define GRBLHAL_CI_CONFIG_H",
        "",
    ]
    width = max((len(symbol_line(k, v)) for k, v in symbols.items()), default=0)
    # #undef first: the config deliberately overrides any -D from CMakeLists.txt, and
    # this keeps GCC from printing a "redefined" warning for every source file.
    for k, v in symbols.items():
        lines.append(f"#undef {k}")
        lines.append(f"{symbol_line(k, v):<{width}}  /* {source[k]} */")
    lines += ["", "#endif", ""]
    text = "\n".join(lines)
    path.write_text(text, encoding="utf-8")
    return text


def run(cmd: list[str], dry: bool, cwd: Path | None = None) -> None:
    print("+ " + shlex.join(cmd), flush=True)
    if not dry:
        subprocess.run(cmd, check=True, cwd=cwd)


def cmd_build(args) -> int:
    cfg_path = resolve_config_path(args.config)
    cfg = load_config(cfg_path)
    up = load_toolchain()

    driver_dir = Path(args.driver_dir).resolve()
    sdk_dir = Path(args.sdk_dir).resolve()
    out_dir = Path(args.out_dir).resolve() / cfg["name"]
    build_dir = Path(args.build_dir).resolve() / cfg["name"]

    if not args.dry_run:
        if not (driver_dir / "CMakeLists.txt").is_file():
            raise ConfigError(f"driver checkout has no CMakeLists.txt: {driver_dir}")
        if not (sdk_dir / "pico_sdk_init.cmake").is_file():
            raise ConfigError(f"not a Pico SDK checkout (no pico_sdk_init.cmake): {sdk_dir}")

    symbols, source, notes = merged_symbols(cfg, driver_dir)
    for n in notes:
        print(f"note: {n}", file=sys.stderr)
    if cfg["use_my_machine_h"] and driver_dir.is_dir():
        errors, warnings = check_my_machine_conflicts(driver_dir, symbols)
        for w in warnings:
            print(f"warning: my_machine.h also defines {w} inside a conditional block; "
                  "check the build log for 'redefined' warnings", file=sys.stderr)
        if errors:
            raise ConfigError(
                f"{cfg['name']}: my_machine.h in the driver unconditionally defines "
                f"{', '.join(errors)}, which would override the config. Comment those "
                "out in the fork, drop them from the config, or set use_my_machine_h: false.")

    if build_dir.exists() and not args.dry_run:
        shutil.rmtree(build_dir)
    build_dir.mkdir(parents=True, exist_ok=True)
    out_dir.mkdir(parents=True, exist_ok=True)

    header = build_dir / "ci_config.h"
    header_text = write_config_header(cfg, symbols, source, header)
    # Force-include the header in every C/C++ source via a CMake hook that runs
    # right after project(). Do NOT use CMAKE_C_FLAGS for this: setting it on the
    # command line stops CMake from seeding it with the Pico SDK toolchain's
    # CMAKE_C_FLAGS_INIT, which silently drops -mcpu=cortex-m33/-mthumb.
    inject = build_dir / "ci_inject.cmake"
    inject.write_text(
        "# Generated by grblhal-firmware-builder. Do not edit.\n"
        "# Force-includes ci_config.h in C and C++ sources (not assembler).\n"
        f'add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:SHELL:-include {header}>")\n',
        encoding="utf-8")

    configure = [
        "cmake", "-S", str(driver_dir), "-B", str(build_dir), "-G", "Ninja",
        f"-DPICO_SDK_PATH={sdk_dir}",
        f"-DPICO_BOARD={cfg['pico_board']}",
        f"-DCMAKE_BUILD_TYPE={cfg['build_type']}",
        f"-DCMAKE_PROJECT_INCLUDE={inject}",
    ]
    if cfg["pico_platform"]:
        configure.append(f"-DPICO_PLATFORM={cfg['pico_platform']}")
    if args.picotool_dir:
        configure.append(f"-Dpicotool_DIR={Path(args.picotool_dir).resolve()}")
    for key, val in cfg["cmake"].items():
        configure.append(f"-D{key}={cmake_value(key, val)}")

    build = ["cmake", "--build", str(build_dir), "--parallel"]

    run(configure, args.dry_run)
    run(build, args.dry_run)

    if args.dry_run:
        print("\n--- ci_config.h ---\n" + header_text)
        return 0

    # Provenance -------------------------------------------------------------
    driver_sha = git(driver_dir, "rev-parse", "HEAD")
    short = driver_sha[:10]
    try:
        dirty = bool(git(driver_dir, "status", "--porcelain", "--ignore-submodules=none"))
    except subprocess.CalledProcessError:
        dirty = None
    submodules = git(driver_dir, "submodule", "status", "--recursive").splitlines()
    repo_name = os.environ.get("GITHUB_REPOSITORY") or driver_dir.name
    try:
        branch = git(driver_dir, "rev-parse", "--abbrev-ref", "HEAD")
    except subprocess.CalledProcessError:
        branch = None
    sdk_sha = git(sdk_dir, "rev-parse", "HEAD") if (sdk_dir / ".git").exists() else None

    # Collect only the firmware target's outputs (<target>.uf2, <target>.elf.map, ...),
    # keeping the full extension so e.g. .elf.map and a stray .map never collide.
    uf2s = sorted(build_dir.glob("*.uf2"))
    if len(uf2s) != 1:
        raise ConfigError(f"{cfg['name']}: expected exactly one .uf2 in {build_dir}, "
                          f"found {[u.name for u in uf2s] or 'none'}")
    target = uf2s[0].name[:-len(".uf2")]
    artifacts = []
    for ext in ARTIFACT_EXTS:
        f = build_dir / f"{target}{ext}"
        if not f.is_file():
            continue
        dest = out_dir / f"{cfg['name']}-{short}{ext}"
        shutil.copy2(f, dest)
        artifacts.append({"file": dest.name, "from": f.name,
                          "sha256": hashlib.sha256(dest.read_bytes()).hexdigest(),
                          "bytes": dest.stat().st_size})

    shutil.copy2(header, out_dir / f"{cfg['name']}-{short}.ci_config.h")
    shutil.copy2(cfg_path, out_dir / f"{cfg['name']}-{short}.config.yml")

    manifest = {
        "config": cfg["name"],
        "description": cfg["description"],
        "built_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "builder_commit": os.environ.get("GITHUB_SHA"),
        "builder_run": (f"{os.environ['GITHUB_SERVER_URL']}/{os.environ['GITHUB_REPOSITORY']}"
                        f"/actions/runs/{os.environ['GITHUB_RUN_ID']}"
                        if os.environ.get("GITHUB_RUN_ID") else None),
        "driver": {"repo": repo_name,
                   "ref": os.environ.get("GITHUB_REF_NAME") or branch,
                   "sha": driver_sha, "dirty": dirty,
                   "submodules": submodules},
        "pico_sdk": {"ref": up["pico_sdk"]["ref"], "sha": sdk_sha},
        "picotool": {"ref": up["picotool"]["ref"]},
        "pico_board": cfg["pico_board"],
        "pico_platform": cfg["pico_platform"],
        "build_type": cfg["build_type"],
        "cmake": {k: cmake_value(k, v) for k, v in cfg["cmake"].items()},
        "unset_from_defaults": cfg["_unset"],
        "inherit_driver_json": cfg["inherit_driver_json"],
        "use_my_machine_h": cfg["use_my_machine_h"],
        "symbols": {k: {"value": v, "from": source[k]} for k, v in symbols.items()},
        "configure_command": shlex.join(configure),
        "artifacts": artifacts,
    }
    (out_dir / f"{cfg['name']}-{short}.manifest.json").write_text(
        json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    print(f"\nBuilt {cfg['name']} from {repo_name}@{short}")
    for a in artifacts:
        print(f"  {a['file']:48s} {a['bytes']:>9d} B  {a['sha256'][:16]}")
    return 0


# --------------------------------------------------------------------------

def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("check", help="validate toolchain.yml and all configs")
    p.set_defaults(func=cmd_check)

    p = sub.add_parser("matrix", help="print the CI job matrix")
    p.add_argument("--config", help="only this config (name or path)")
    p.add_argument("--github-output", action="store_true",
                   help="also write matrix and SDK pins to $GITHUB_OUTPUT")
    p.set_defaults(func=cmd_matrix)

    p = sub.add_parser("build", help="build one config")
    p.add_argument("--config", required=True, help="config name or path")
    p.add_argument("--driver-dir", default=str(ROOT),
                   help="driver checkout (default: the repository containing ci/)")
    p.add_argument("--sdk-dir", required=True, help="Pico SDK checkout (with submodules)")
    p.add_argument("--picotool-dir", help="dir holding picotoolConfig.cmake")
    p.add_argument("--build-dir", default=str(CI_DIR / "build"),
                   help="CMake build root (default: ci/build, git-ignored)")
    p.add_argument("--out-dir", default=str(CI_DIR / "dist"),
                   help="artifact root (default: ci/dist, git-ignored)")
    p.add_argument("--dry-run", action="store_true",
                   help="validate and print the commands without running them")
    p.set_defaults(func=cmd_build)

    args = ap.parse_args()
    try:
        return args.func(args)
    except ConfigError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    except subprocess.CalledProcessError as exc:
        print(f"error: command failed with exit code {exc.returncode}", file=sys.stderr)
        return exc.returncode or 1


if __name__ == "__main__":
    sys.exit(main())
