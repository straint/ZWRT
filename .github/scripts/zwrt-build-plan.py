#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""ZWRT GitHub Actions build planner, .config generator, and artifact collector.

Auto-discovers all device profiles across ZWRT targets (zte/zx279133,
zte/zx279132, zx279131/generic, zx279128/generic) directly from
target/linux/*/image/*.mk without requiring any static configs/ or
*.defconfig files in the repository.
"""

from __future__ import annotations

import argparse
import dataclasses
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

TARGETS: tuple[tuple[str, str, str], ...] = (
    ("zte", "zx279133", "target/linux/zte/image"),
    ("zte", "zx279132", "target/linux/zte/image"),
    ("zx279131", "generic", "target/linux/zx279131/image"),
    ("zx279128", "generic", "target/linux/zx279128/image"),
)

DEV_BLOCK_RE = re.compile(
    r"^define\s+Device/([A-Za-z0-9_-]+)\s*$(.*?)^endef\s*$",
    re.MULTILINE | re.DOTALL,
)
DEV_REF_RE = re.compile(r"\$\(\s*Device/([A-Za-z0-9_-]+)\s*\)")
TARGET_DEV_RE = re.compile(r"^\s*TARGET_DEVICES\s*\+=\s*(.+)$", re.MULTILINE)
PKG_TOKEN_RE = re.compile(r"^[A-Za-z0-9._+-]+$")
CONFIG_LINE_RE = re.compile(r"^(?:CONFIG_[A-Za-z0-9_]+=.*|#\s*CONFIG_[A-Za-z0-9_]+\s+is not set)$")

FIRMWARE_SUFFIXES: tuple[str, ...] = (
    ".bin",
    ".itb",
    ".uImage",
    ".img",
    ".img.gz",
    ".tar",
    ".tar.gz",
    ".ubi",
    ".trx",
    ".chk",
)
META_FILES: tuple[str, ...] = (
    "profiles.json",
    "config.buildinfo",
    "feeds.buildinfo",
    "version.buildinfo",
)

@dataclasses.dataclass(frozen=True)
class DeviceInfo:
    target: str
    subtarget: str
    slug: str
    title: str
    dts: str
    role: str
    initramfs_only: bool
    external_blobs: bool
    mk_file: str


def _parse_field(body: str, key: str) -> str:
    m = re.search(rf"^[ \t]*{re.escape(key)}[ \t]*:=[ \t]*([^\n]*)$", body, re.MULTILINE)
    return m.group(1).strip() if m else ""


def _resolve_images_value(
    name: str,
    defined: dict[str, tuple[Path, str]],
    seen: set[str] | None = None,
) -> str | None:
    seen = set() if seen is None else set(seen)
    if name in seen or name not in defined:
        return None
    seen.add(name)
    raw = defined[name][1]
    # Last IMAGES := assignment inside this device block wins.
    matches = list(re.finditer(r"^[ \t]*IMAGES[ \t]*:=[ \t]*([^\n]*)$", raw, re.MULTILINE))
    if matches:
        val = matches[-1].group(1).split("#", 1)[0].strip()
        return val
    # Otherwise inspect inherited templates in reverse order.
    for parent in reversed(DEV_REF_RE.findall(raw)):
        val = _resolve_images_value(parent, defined, seen)
        if val is not None:
            return val
    return None


def _expand_body(
    name: str,
    defined: dict[str, tuple[Path, str]],
    seen: set[str] | None = None,
) -> str:
    seen = set() if seen is None else set(seen)
    if name in seen or name not in defined:
        return ""
    seen.add(name)
    raw = defined[name][1]
    parts = [raw]
    for parent in DEV_REF_RE.findall(raw):
        parts.append(_expand_body(parent, defined, seen))
    return "\n".join(parts)


SUBTARGET_IFEQ_RE = re.compile(r"^\s*ifeq\s*\(\s*\$\(SUBTARGET\)\s*,\s*([A-Za-z0-9_-]+)\s*\)\s*$")
SUBTARGET_IF_RE = re.compile(r"^\s*(?:ifeq|ifneq|ifdef|ifndef)\b")
SUBTARGET_ELSE_RE = re.compile(r"^\s*else\s*$")
SUBTARGET_ENDIF_RE = re.compile(r"^\s*endif\s*$")


def _filter_subtarget_lines(txt: str, subtarget: str) -> str:
    """Keep only lines active for `subtarget` across ifeq ($(SUBTARGET),...) blocks."""
    out: list[str] = []
    # Stack entries: (is_subtarget_cond, branch_active)
    stack: list[tuple[bool, bool]] = []
    for line in txt.splitlines():
        m_sub = SUBTARGET_IFEQ_RE.match(line)
        if m_sub:
            parent_active = all(active for _, active in stack)
            stack.append((True, parent_active and (m_sub.group(1) == subtarget)))
            continue
        if SUBTARGET_IF_RE.match(line):
            stack.append((False, True))
            if all(active for _, active in stack[:-1]):
                out.append(line)
            continue
        if SUBTARGET_ELSE_RE.match(line) and stack:
            is_sub, was_active = stack[-1]
            if is_sub:
                parent_active = all(active for _, active in stack[:-1])
                stack[-1] = (True, parent_active and not was_active)
                continue
            if all(active for _, active in stack[:-1]):
                out.append(line)
            continue
        if SUBTARGET_ENDIF_RE.match(line) and stack:
            is_sub, _ = stack.pop()
            if is_sub:
                continue
            if all(active for _, active in stack):
                out.append(line)
            continue
        if all(active for _, active in stack):
            out.append(line)
    return "\n".join(out)


def _parse_zx279132_community_mks(top_makefile: Path, root: Path) -> set[Path]:
    """Parse ZX279132_COMMUNITY_MKS from target/linux/zte/image/Makefile."""
    if not top_makefile.is_file():
        return set()
    txt = top_makefile.read_text(encoding="utf-8", errors="ignore")
    # Join backslash-continued lines inside the assignment.
    lines = txt.splitlines()
    collecting = False
    raw_tokens: list[str] = []
    for line in lines:
        stripped = line.strip()
        if not collecting:
            if stripped.startswith("ZX279132_COMMUNITY_MKS") and ":=" in stripped:
                collecting = True
                rhs = stripped.split(":=", 1)[1].strip()
                cont = rhs.endswith("\\")
                raw_tokens.extend(rhs.rstrip("\\").split())
                if not cont:
                    collecting = False
        else:
            cont = stripped.endswith("\\")
            raw_tokens.extend(stripped.rstrip("\\").split())
            if not cont:
                collecting = False
    mks: set[Path] = set()
    for tok in raw_tokens:
        rel = tok.replace("$(TOPDIR)/", "").strip()
        if rel.endswith(".mk"):
            mks.add((root / rel).resolve())
    return mks


def discover_devices(root: Path = ROOT) -> list[DeviceInfo]:
    devices: list[DeviceInfo] = []
    for target, subtarget, rel_img_dir in TARGETS:
        img_dir = root / rel_img_dir
        if not img_dir.is_dir():
            continue

        mk_files: list[Path] = []
        top_makefile = img_dir / "Makefile"
        if top_makefile.is_file():
            mk_files.append(top_makefile)
        if target == "zte":
            zx279132_mks = _parse_zx279132_community_mks(top_makefile, root)
            if subtarget != "zx279132":
                routers_mk = img_dir / "routers.mk"
                if routers_mk.is_file():
                    mk_files.append(routers_mk)
            pon_onus_mk = img_dir / "pon-onus.mk"
            if pon_onus_mk.is_file():
                mk_files.append(pon_onus_mk)
            board_mks = sorted(
                p for p in img_dir.rglob("*.mk")
                if p.name not in ("Makefile", "routers.mk", "pon-onus.mk")
            )
            if subtarget == "zx279132":
                mk_files.extend(p for p in board_mks if p.resolve() in zx279132_mks)
            else:
                mk_files.extend(p for p in board_mks if p.resolve() not in zx279132_mks)
        else:
            mk_files.extend(
                p for p in sorted(img_dir.rglob("*.mk")) if p.name != "Makefile"
            )

        defined: dict[str, tuple[Path, str]] = {}
        target_slugs: list[str] = []
        seen_slugs: set[str] = set()

        for mk in mk_files:
            raw_txt = mk.read_text(encoding="utf-8", errors="ignore")
            txt = _filter_subtarget_lines(raw_txt, subtarget)
            for m in DEV_BLOCK_RE.finditer(txt):
                defined[m.group(1)] = (mk, m.group(2))
            for m in TARGET_DEV_RE.finditer(txt):
                for tok in m.group(1).split():
                    if tok not in seen_slugs:
                        seen_slugs.add(tok)
                        target_slugs.append(tok)

        for slug in sorted(target_slugs):
            if slug not in defined:
                continue
            mk_path, own_body = defined[slug]
            full_body = _expand_body(slug, defined)

            title = _parse_field(own_body, "DEVICE_TITLE")
            if not title:
                vendor = _parse_field(own_body, "DEVICE_VENDOR") or _parse_field(full_body, "DEVICE_VENDOR")
                model = _parse_field(own_body, "DEVICE_MODEL")
                variant = _parse_field(own_body, "DEVICE_VARIANT")
                title = " ".join(part for part in (vendor, model, variant) if part).strip() or slug

            dts = _parse_field(own_body, "DEVICE_DTS") or _parse_field(full_body, "DEVICE_DTS")

            if target == "zte":
                if "ZTE_SR1010_COMMON_PACKAGES" in full_body or "kmod-zte-rtl8372n" in full_body:
                    role = "router"
                elif (
                    "Device/zte-xgpon-onu" in full_body
                    or "ZTE_ONU_COMMON_PACKAGES" in full_body
                    or "kmod-zte-npu-pon" in full_body
                ):
                    role = "pon-onu"
                else:
                    role = "other"
            elif target == "zx279131":
                role = "pon-onu"
            else:
                role = "router"

            images_val = _resolve_images_value(slug, defined)
            initramfs_only = not bool(images_val)
            external_blobs = "SR7420_UBOOT_BIN" in own_body

            devices.append(
                DeviceInfo(
                    target=target,
                    subtarget=subtarget,
                    slug=slug,
                    title=title,
                    dts=dts,
                    role=role,
                    initramfs_only=initramfs_only,
                    external_blobs=external_blobs,
                    mk_file=str(mk_path.relative_to(root)),
                )
            )
    return devices


def _split_tokens(raw: str) -> list[str]:
    return [tok.strip() for tok in re.split(r"[\s,;]+", raw or "") if tok.strip()]


def _parse_device_slugs(raw: str) -> list[str]:
    """Parse device slug(s), stripping optional dropdown labels like `slug (Model Name)`."""
    cleaned = re.sub(r"\([^)]*\)", "", raw or "")
    return _split_tokens(cleaned)


def _sanitize_id(text: str) -> str:
    return re.sub(r"[^A-Za-z0-9._-]+", "-", text).strip("-")


def _append_file(path: str | None, content: str) -> None:
    if not path:
        return
    with open(path, "a", encoding="utf-8") as fh:
        fh.write(content)


def cmd_list(args: argparse.Namespace) -> int:
    devices = discover_devices()
    if args.json:
        print(json.dumps([dataclasses.asdict(d) for d in devices], indent=2, ensure_ascii=False))
        return 0

    print(f"Discovered {len(devices)} ZWRT device profile(s):\n")
    print(f"{'Target/Subtarget':20s} {'Slug':26s} {'Role':10s} {'Type':15s} {'Title'}")
    print("-" * 105)
    for d in devices:
        kind = "initramfs-only" if d.initramfs_only else ("ext-blobs" if d.external_blobs else "sysupgrade")
        print(f"{d.target + '/' + d.subtarget:20s} {d.slug:26s} {d.role:10s} {kind:15s} {d.title}")
    return 0


def _select_devices(all_devices: list[DeviceInfo], raw_devices: str) -> list[DeviceInfo]:
    by_slug = {d.slug: d for d in all_devices}
    requested = _parse_device_slugs(raw_devices)
    if not requested:
        raise ValueError("At least one device slug must be provided via `target` or `devices`.")

    unknown = [s for s in requested if s not in by_slug]
    if unknown:
        avail_lines = []
        for t, st, _ in TARGETS:
            slugs = [d.slug for d in all_devices if d.target == t and d.subtarget == st]
            avail_lines.append(f"  - {t}/{st} ({len(slugs)}): {', '.join(slugs)}")
        raise ValueError(
            f"Unknown device slug(s): {', '.join(unknown)}\n"
            f"Available device slugs:\n" + "\n".join(avail_lines)
        )

    selected: list[DeviceInfo] = []
    seen: set[str] = set()
    for slug in requested:
        if slug not in seen:
            seen.add(slug)
            selected.append(by_slug[slug])
    return selected


def cmd_plan(args: argparse.Namespace) -> int:
    all_devices = discover_devices()
    # Multi-device `devices` input takes precedence over single-device `target` dropdown when non-empty.
    raw_devices = (args.devices or "").strip() or (args.target or "").strip() or (args.selector or "").strip()
    try:
        selected = _select_devices(all_devices, raw_devices)
    except ValueError as exc:
        print(f"[ERROR] {exc}", file=sys.stderr)
        return 1

    scope = "single" if len(selected) == 1 else "multi"
    include: list[dict[str, object]] = []
    if args.mode == "per-device":
        if len(selected) > args.max_jobs:
            print(
                f"[ERROR] build_mode=per-device selected {len(selected)} devices, "
                f"exceeding the safety cap of {args.max_jobs} concurrent jobs. "
                f"Use build_mode=auto (grouped multi-profile per target) or narrow the device list.",
                file=sys.stderr,
            )
            return 1
        for d in selected:
            include.append(
                {
                    "job_id": _sanitize_id(f"{d.target}-{d.subtarget}-{d.slug}"),
                    "label": f"{d.title} ({d.slug})",
                    "target": d.target,
                    "subtarget": d.subtarget,
                    "profile_mode": "single",
                    "devices": d.slug,
                    "device_count": 1,
                    "has_sr7420": d.external_blobs,
                }
            )
    elif args.mode == "auto":
        grouped: dict[tuple[str, str], list[DeviceInfo]] = {}
        for d in selected:
            grouped.setdefault((d.target, d.subtarget), []).append(d)
        for (target, subtarget), devs in grouped.items():
            if len(devs) == 1:
                d = devs[0]
                include.append(
                    {
                        "job_id": _sanitize_id(f"{target}-{subtarget}-{d.slug}"),
                        "label": f"{d.title} ({d.slug})",
                        "target": target,
                        "subtarget": subtarget,
                        "profile_mode": "single",
                        "devices": d.slug,
                        "device_count": 1,
                        "has_sr7420": d.external_blobs,
                    }
                )
            else:
                include.append(
                    {
                        "job_id": _sanitize_id(f"{target}-{subtarget}-multi"),
                        "label": f"{target}/{subtarget} ({len(devs)} devices)",
                        "target": target,
                        "subtarget": subtarget,
                        "profile_mode": "multi",
                        "devices": ",".join(d.slug for d in devs),
                        "device_count": len(devs),
                        "has_sr7420": any(d.external_blobs for d in devs),
                    }
                )
    else:
        print(f"[ERROR] Unsupported build_mode: {args.mode}", file=sys.stderr)
        return 1

    matrix_obj = {"include": include}
    matrix_json = json.dumps(matrix_obj, separators=(",", ":"))

    _append_file(
        args.github_output,
        f"matrix={matrix_json}\n"
        f"job_count={len(include)}\n"
        f"total_devices={len(selected)}\n"
        f"resolved_scope={scope}\n",
    )

    summary_lines = [
        "### ZWRT Firmware Build Plan",
        f"- **Selection**: `{scope}` (`{len(selected)}` device(s) across `{len(include)}` job(s))",
        f"- **Build Mode**: `{args.mode}`",
        "",
        "| Job ID | Target | Mode | Count | Devices |",
        "| :--- | :--- | :--- | ---: | :--- |",
    ]
    for item in include:
        dev_str = str(item["devices"])
        if len(dev_str) > 90:
            dev_list = dev_str.split(",")
            dev_display = f"`{', '.join(dev_list[:4])}` ... (+{len(dev_list) - 4} more)"
        else:
            dev_display = f"`{dev_str}`"
        summary_lines.append(
            f"| `{item['job_id']}` | `{item['target']}/{item['subtarget']}` | "
            f"`{item['profile_mode']}` | {item['device_count']} | {dev_display} |"
        )
    summary_lines.append("")
    _append_file(args.github_summary, "\n".join(summary_lines) + "\n")

    print(json.dumps(matrix_obj, indent=2))
    return 0


def cmd_gen_config(args: argparse.Namespace) -> int:
    all_devices = discover_devices()
    by_slug = {d.slug: d for d in all_devices}

    slugs = _parse_device_slugs(args.devices)
    if not slugs:
        print("[ERROR] --devices must contain at least one device slug.", file=sys.stderr)
        return 1

    for s in slugs:
        if s not in by_slug:
            print(f"[ERROR] Unknown device slug: {s}", file=sys.stderr)
            return 1
        d = by_slug[s]
        if d.target != args.target or d.subtarget != args.subtarget:
            print(
                f"[ERROR] Device {s} belongs to {d.target}/{d.subtarget}, "
                f"not {args.target}/{args.subtarget}.",
                file=sys.stderr,
            )
            return 1

    lines: list[str] = [
        "# Auto-generated by .github/scripts/zwrt-build-plan.py",
        f"# Target: {args.target}/{args.subtarget} | Devices: {', '.join(slugs)}",
        f"CONFIG_TARGET_{args.target}=y",
        f"CONFIG_TARGET_{args.target}_{args.subtarget}=y",
    ]

    if len(slugs) == 1:
        lines.append(f"CONFIG_TARGET_{args.target}_{args.subtarget}_DEVICE_{slugs[0]}=y")
    else:
        lines.append("CONFIG_TARGET_MULTI_PROFILE=y")
        lines.append("CONFIG_TARGET_PER_DEVICE_ROOTFS=y")
        for s in slugs:
            lines.append(f"CONFIG_TARGET_DEVICE_{args.target}_{args.subtarget}_DEVICE_{s}=y")
            lines.append(f'CONFIG_TARGET_DEVICE_PACKAGES_{args.target}_{args.subtarget}_DEVICE_{s}=""')
        if args.target in ("zte", "zx279131"):
            lines.append("CONFIG_TARGET_ROOTFS_INITRAMFS=y")
            lines.append("CONFIG_TARGET_ROOTFS_INITRAMFS_SEPARATE=y")
            # Under MULTI_PROFILE + PER_DEVICE_ROOTFS, DEVICE_PACKAGES are built as =m,
            # so apk can pull conflicting virtual-provider defaults (firewall / ip-tiny)
            # into root.orig-* before installing per-device firewall4 / ip-full.
            lines.append("CONFIG_PACKAGE_firewall4=y")
            if args.target == "zte":
                lines.append("CONFIG_PACKAGE_ip-full=y")

    # Kernel build identity (visible in uname -a / /proc/version)
    lines.append(f'CONFIG_KERNEL_BUILD_USER="{args.build_user}"')
    lines.append(f'CONFIG_KERNEL_BUILD_DOMAIN="{args.build_host}"')

    if str(args.enable_ccache).lower() in ("1", "true", "yes", "on"):
        lines.append("CONFIG_DEVEL=y")
        lines.append("CONFIG_CCACHE=y")

    if str(getattr(args, "all_kmods", "false")).lower() in ("1", "true", "yes", "on"):
        lines.append("CONFIG_ALL_KMODS=y")

    # User-specified extra packages (optional; empty by default for official minimal config)
    selected_pkgs: list[str] = []
    seen_pkgs: set[str] = set()
    for pkg in _split_tokens(args.extra_packages):
        if not PKG_TOKEN_RE.match(pkg):
            print(f"[ERROR] Invalid package name in extra_packages: {pkg!r}", file=sys.stderr)
            return 1
        if pkg not in seen_pkgs:
            seen_pkgs.add(pkg)
            selected_pkgs.append(pkg)

    if selected_pkgs:
        lines.append("# User extra packages")
        for pkg in selected_pkgs:
            lines.append(f"CONFIG_PACKAGE_{pkg}=y")

    # Raw extra .config lines (supports newline or semicolon separated entries)
    extra_raw = (args.extra_config or "").strip()
    if extra_raw:
        extra_lines: list[str] = []
        for chunk in extra_raw.splitlines():
            for part in chunk.split(";"):
                entry = part.strip()
                if not entry:
                    continue
                if not CONFIG_LINE_RE.match(entry):
                    print(
                        f"[ERROR] Malformed line in extra_config: {entry!r} "
                        f"(expected CONFIG_FOO=... or '# CONFIG_FOO is not set')",
                        file=sys.stderr,
                    )
                    return 1
                extra_lines.append(entry)
        if extra_lines:
            lines.append("# User extra_config fragment")
            lines.extend(extra_lines)

    out_path = Path(args.output)
    out_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"[OK] Wrote {out_path} ({len(lines)} lines) for {args.target}/{args.subtarget} ({len(slugs)} device(s)).")
    return 0


def cmd_append_feeds(args: argparse.Namespace) -> int:
    raw = (args.extra_feeds or "").strip()
    if not raw:
        return 0
    feeds_file = Path(args.feeds_file)
    if not feeds_file.is_file():
        print(f"[ERROR] Feeds file not found: {feeds_file}", file=sys.stderr)
        return 1

    added: list[str] = []
    for chunk in raw.splitlines():
        for part in chunk.split(";"):
            line = part.strip()
            if not line:
                continue
            if not line.startswith("src-"):
                print(
                    f"[ERROR] Invalid feed line (expected src-git/src-link/...): {line!r}",
                    file=sys.stderr,
                )
                return 1
            added.append(line)

    if added:
        with feeds_file.open("a", encoding="utf-8") as fh:
            fh.write("\n# User extra_feeds\n")
            for line in added:
                fh.write(f"{line}\n")
                print(f"  + {line}")
        print(f"[OK] Appended {len(added)} custom feed(s) to {feeds_file}")
    return 0


TOOLCHAIN_CACHE_VERSION = "v1"
TOOLCHAIN_CONFIG_RE = re.compile(
    r"^CONFIG_("
    r"ARCH|ARCH_64BIT|64BIT|CPU_TYPE|TARGET_OPTIMIZATION|TARGET_SUFFIX|"
    r"HAS_SPE_FPU|SOFT_FLOAT|USES_MINOR|"
    r"GCC_.*|BINUTILS_.*|LIBC|LIBC_.*|USE_MUSL|USE_GLIBC|MUSL_.*|"
    r"TOOLCHAIN_.*|EXTERNAL_TOOLCHAIN|NATIVE_TOOLCHAIN|"
    r"GDB|GDB_.*|NASM|INSTALL_GFORTRAN|INSTALL_GCCGO|"
    r"SSP_SUPPORT|SJLJ_EXCEPTIONS|"
    r"EXTRA_TARGET_ARCH.*|EXTRA_GCC_.*|EXTRA_BINUTILS_.*|"
    r"CCACHE|SDK|BUILD_ALL_HOST_TOOLS|BUILDBOT|DWARVES|EFI_IMAGES|"
    r"USE_LLVM_BUILD|USE_MOLD|USE_SPARSE|TOOLS_.*|"
    r"TARGET_INITRAMFS_COMPRESSION_(BZIP2|LZ4|LZO)|"
    r"BRCMSMAC_USE_FW_FROM_WL|PACKAGE_kmod-b43|"
    r"PKG_CC_STACKPROTECTOR_.*|PKG_FORTIFY_SOURCE_.*|PKG_RELRO_.*|"
    r"KERNEL_GIT_.*|EXTERNAL_KERNEL_TREE|"
    r"arm|mips|mipsel|mips64|mips64el|MIPS64_ABI.*|arc|powerpc64|sparc"
    r")="
)


def _cmd_first_line(cmd: list[str]) -> str:
    try:
        res = subprocess.run(cmd, text=True, capture_output=True, check=False)
        out = (res.stdout or res.stderr or "").strip()
        return out.splitlines()[0].strip() if out else ""
    except OSError:
        return ""


def _detect_host_abi() -> tuple[str, dict[str, str]]:
    os_id = "linux"
    version_id = "unknown"
    os_release = Path("/etc/os-release")
    if os_release.is_file():
        for raw in os_release.read_text(encoding="utf-8", errors="ignore").splitlines():
            if "=" not in raw:
                continue
            k, v = raw.split("=", 1)
            v = v.strip().strip('"')
            if k == "ID" and v:
                os_id = v
            elif k == "VERSION_ID" and v:
                version_id = v
    arch = platform.machine() or "unknown"
    gcc_ver = _cmd_first_line(["gcc", "-dumpfullversion", "-dumpversion"]) or _cmd_first_line(["gcc", "--version"])
    ldd_ver = _cmd_first_line(["ldd", "--version"])
    os_tag = _sanitize_id(f"{os_id}-{version_id}-{arch}")
    return os_tag, {
        "os_id": os_id,
        "version_id": version_id,
        "arch": arch,
        "gcc": gcc_ver,
        "ldd": ldd_ver,
    }


def _update_hash_path(h: "hashlib._Hash", root: Path, path: Path) -> None:
    rel = path.relative_to(root).as_posix()
    if path.is_symlink():
        h.update(f"L:{rel}\0{os.readlink(path)}\n".encode("utf-8"))
        return
    if not path.is_file():
        return
    h.update(f"F:{rel}\0".encode("utf-8"))
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            h.update(chunk)
    h.update(b"\n")


def _resolve_openwrt_stamps(root: Path) -> tuple[str, str, str]:
    host_os = platform.system() or "Linux"
    host_arch = platform.machine() or "x86_64"
    snippet = (
        "print-zwrt-stamps:\n"
        '\t@printf "tools_stamp=%s\\n" "$(tools/stamp-compile)"\n'
        '\t@printf "toolchain_stamp=%s\\n" "$(toolchain/stamp-compile)"\n'
        '\t@printf "toolchain_dir=%s\\n" "$(TOOLCHAIN_DIR)"\n'
    )
    res = subprocess.run(
        [
            "make",
            "--no-print-directory",
            "-r",
            "-s",
            "OPENWRT_BUILD=1",
            f"HOST_OS={host_os}",
            f"HOST_ARCH={host_arch}",
            "-f",
            "Makefile",
            "-f",
            "-",
            "print-zwrt-stamps",
        ],
        cwd=str(root),
        input=snippet,
        text=True,
        capture_output=True,
        check=False,
    )
    if res.returncode != 0:
        raise RuntimeError(
            f"Failed to resolve OpenWrt toolchain stamps (rc={res.returncode}): {res.stderr.strip()}"
        )
    parsed: dict[str, str] = {}
    for line in res.stdout.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            parsed[k.strip()] = v.strip()
    tools_stamp = parsed.get("tools_stamp", "")
    toolchain_stamp = parsed.get("toolchain_stamp", "")
    toolchain_dir = parsed.get("toolchain_dir", "")
    if not (tools_stamp and toolchain_stamp and toolchain_dir):
        raise RuntimeError(f"Incomplete OpenWrt stamp output: {res.stdout!r}")
    return tools_stamp, toolchain_stamp, toolchain_dir


def cmd_toolchain_key(args: argparse.Namespace) -> int:
    root = ROOT.resolve()
    cfg_path = Path(args.config)
    if not cfg_path.is_file():
        print(f"[ERROR] .config not found: {cfg_path}", file=sys.stderr)
        return 1

    tools_stamp = args.tools_stamp
    toolchain_stamp = args.toolchain_stamp
    toolchain_dir = args.toolchain_dir
    if not (tools_stamp and toolchain_stamp and toolchain_dir):
        try:
            r_tools, r_tc, r_dir = _resolve_openwrt_stamps(root)
        except RuntimeError as exc:
            print(f"[ERROR] {exc}", file=sys.stderr)
            return 1
        tools_stamp = tools_stamp or r_tools
        toolchain_stamp = toolchain_stamp or r_tc
        toolchain_dir = toolchain_dir or r_dir

    os_tag, host_abi = _detect_host_abi()
    h = hashlib.sha256()
    h.update(f"schema={TOOLCHAIN_CACHE_VERSION}\n".encode("utf-8"))
    h.update(f"target={args.target}/{args.subtarget}\n".encode("utf-8"))
    h.update(f"workspace={root}\n".encode("utf-8"))
    for k, v in sorted(host_abi.items()):
        h.update(f"host.{k}={v}\n".encode("utf-8"))

    h.update(f"tools_stamp={Path(tools_stamp).name}\n".encode("utf-8"))
    h.update(f"toolchain_dir={Path(toolchain_dir).name}\n".encode("utf-8"))

    # Hash repository files that affect tools/ and toolchain/ builds (not board DTS/patches/packages).
    single_files = [
        root / "Makefile",
        root / "rules.mk",
        root / "target" / "linux" / args.target / "Makefile",
        root / "target" / "linux" / args.target / args.subtarget / "target.mk",
    ]
    for path in single_files:
        if path.exists() or path.is_symlink():
            _update_hash_path(h, root, path)

    generic_dir = root / "target" / "linux" / "generic"
    if generic_dir.is_dir():
        for path in sorted(generic_dir.glob("kernel-*")):
            if path.is_file():
                _update_hash_path(h, root, path)

    for rel_dir in ("tools", "toolchain", "include"):
        base = root / rel_dir
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if path.is_symlink() or path.is_file():
                _update_hash_path(h, root, path)

    # Hash only resolved .config lines that affect tools/ or toolchain/ outputs.
    cfg_lines = sorted(
        ln.strip()
        for ln in cfg_path.read_text(encoding="utf-8", errors="ignore").splitlines()
        if TOOLCHAIN_CONFIG_RE.match(ln.strip())
    )
    h.update(b"---config---\n")
    for ln in cfg_lines:
        h.update(f"{ln}\n".encode("utf-8"))

    digest = h.hexdigest()[:16]
    key = f"zwrt-toolchain-{TOOLCHAIN_CACHE_VERSION}-{args.target}-{args.subtarget}-{os_tag}-{digest}"

    _append_file(
        args.github_output,
        f"key={key}\n"
        f"hash={digest}\n"
        f"tools_stamp={tools_stamp}\n"
        f"toolchain_stamp={toolchain_stamp}\n"
        f"toolchain_dir={toolchain_dir}\n",
    )
    print(f"[OK] Toolchain cache key: {key} (matched {len(cfg_lines)} toolchain/tools .config options)")
    print(f"     tools_stamp={tools_stamp}")
    print(f"     toolchain_stamp={toolchain_stamp}")
    print(f"     toolchain_dir={toolchain_dir}")
    return 0


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def _is_firmware_file(name: str) -> bool:
    return any(name.endswith(sfx) for sfx in FIRMWARE_SUFFIXES)


def _fmt_size(nbytes: int) -> str:
    return f"{nbytes / (1024 * 1024):.2f} MiB"


def cmd_collect(args: argparse.Namespace) -> int:
    all_devices = discover_devices()
    by_slug = {d.slug: d for d in all_devices}
    slugs = _parse_device_slugs(args.devices)

    bin_dir = Path(args.bin_dir) if args.bin_dir else ROOT / "bin" / "targets" / args.target / args.subtarget
    out_dir = Path(args.out_dir)
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    if not bin_dir.is_dir():
        print(f"[ERROR] Build output directory not found: {bin_dir}", file=sys.stderr)
        return 1

    fw_entries: list[dict[str, object]] = []
    meta_copied: list[str] = []

    for entry in sorted(bin_dir.iterdir()):
        if not entry.is_file():
            continue
        if _is_firmware_file(entry.name):
            dst = out_dir / entry.name
            shutil.copy2(entry, dst)
            digest = _sha256_file(dst)
            size = dst.stat().st_size
            fw_entries.append(
                {
                    "name": entry.name,
                    "size": size,
                    "sha256": digest,
                }
            )
        elif entry.name in META_FILES or entry.name.endswith(".manifest"):
            shutil.copy2(entry, out_dir / entry.name)
            meta_copied.append(entry.name)

    if not fw_entries:
        print(f"[ERROR] No firmware image files found in {bin_dir}", file=sys.stderr)
        return 1

    notes: list[str] = []
    all_kmods = str(getattr(args, "all_kmods", "false")).lower() in ("1", "true", "yes", "on")
    pkgs_dir = bin_dir / "packages"
    if all_kmods and pkgs_dir.is_dir():
        host_zstd = ROOT / "staging_dir" / "host" / "bin" / "zstd"
        zstd_bin = str(host_zstd) if host_zstd.is_file() and os.access(host_zstd, os.X_OK) else shutil.which("zstd")
        if zstd_bin:
            kmods_name = f"zwrt-{args.target}-{args.subtarget}-kmods-packages.tar.zst"
            kmods_dst = out_dir / kmods_name
            tar_proc = subprocess.Popen(
                ["tar", "-C", str(bin_dir), "-cf", "-", "packages"],
                stdout=subprocess.PIPE,
            )
            zstd_proc = subprocess.Popen(
                [zstd_bin, "-q", "-T0", "-9", "-f", "-o", str(kmods_dst)],
                stdin=tar_proc.stdout,
            )
            assert tar_proc.stdout is not None
            tar_proc.stdout.close()
            comp_rc = zstd_proc.wait()
            tar_rc = tar_proc.wait()
        else:
            kmods_name = f"zwrt-{args.target}-{args.subtarget}-kmods-packages.tar.gz"
            kmods_dst = out_dir / kmods_name
            res = subprocess.run(
                ["tar", "-C", str(bin_dir), "-czf", str(kmods_dst), "packages"],
                check=False,
            )
            tar_rc, comp_rc = res.returncode, 0
        if tar_rc != 0 or comp_rc != 0 or not kmods_dst.is_file():
            print(
                f"[ERROR] Failed to archive kmods packages directory (tar_rc={tar_rc}, comp_rc={comp_rc})",
                file=sys.stderr,
            )
            return 1
        fw_entries.append(
            {
                "name": kmods_name,
                "size": kmods_dst.stat().st_size,
                "sha256": _sha256_file(kmods_dst),
            }
        )
        notes.append(
            f"已打包全量 `kmod` 软件源（`{kmods_name}`，与本次固件共享内核 `vermagic` 与签名密钥）；"
            "解压 `packages/` 至 HTTP/GitHub Pages 后，在路由器 `/etc/apk/repositories.d/customfeeds.list` "
            "指向 `packages/packages.adb` 即可通过 `apk add` 按需安装模块。"
        )

    sha_lines = [f"{item['sha256']}  {item['name']}" for item in fw_entries]
    (out_dir / "sha256sums").write_text("\n".join(sha_lines) + "\n", encoding="utf-8")

    sr7420_blobs = str(args.sr7420_blobs_present).lower() in ("1", "true", "yes", "on")
    if "zte_zxslc-sr7420" in slugs and not sr7420_blobs:
        notes.append(
            "`zte_zxslc-sr7420`: 未配置 `SR7420_UBOOT_BIN_B64` / `SR7420_HEADER_BIN_B64` Secrets，"
            "按官方规则跳过 `sysupgrade.bin`，仅产出 `initramfs`。"
        )
    ram_only = [s for s in slugs if s in by_slug and by_slug[s].initramfs_only]
    if ram_only:
        notes.append(
            f"仅内存版机型（`IMAGES :=`）：`{', '.join(ram_only)}` 默认仅输出 `initramfs` 内存测试包。"
        )

    manifest = {
        "job_id": args.job_id,
        "target": args.target,
        "subtarget": args.subtarget,
        "devices": slugs,
        "firmware": fw_entries,
        "metadata_files": meta_copied,
        "notes": notes,
    }
    (out_dir / "manifest.json").write_text(
        json.dumps(manifest, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )

    summary_lines = [
        f"### Build Output: `{args.job_id}` (`{args.target}/{args.subtarget}`)",
        f"- **Devices ({len(slugs)})**: `{', '.join(slugs)}`",
        f"- **Firmware Files**: `{len(fw_entries)}`",
        "",
        "| File | Size | SHA-256 (prefix) |",
        "| :--- | ---: | :--- |",
    ]
    for item in fw_entries:
        summary_lines.append(
            f"| `{item['name']}` | {_fmt_size(int(item['size']))} | `{str(item['sha256'])[:16]}...` |"
        )
    if notes:
        summary_lines.append("")
        for note in notes:
            summary_lines.append(f"> **Note**: {note}")
    summary_md = "\n".join(summary_lines) + "\n"
    (out_dir / "summary.md").write_text(summary_md, encoding="utf-8")

    if args.summary_out:
        _append_file(args.summary_out, summary_md + "\n")

    print(f"[OK] Collected {len(fw_entries)} firmware file(s) into {out_dir}")
    return 0


def cmd_release_notes(args: argparse.Namespace) -> int:
    artifacts_dir = Path(args.artifacts_dir)
    upload_dir = Path(args.upload_dir)
    if upload_dir.exists():
        shutil.rmtree(upload_dir)
    upload_dir.mkdir(parents=True, exist_ok=True)

    manifests = sorted(artifacts_dir.rglob("manifest.json"))
    if not manifests:
        print(f"[ERROR] No manifest.json files found under {artifacts_dir}", file=sys.stderr)
        return 1

    all_sha: list[tuple[str, str]] = []
    seen_files: set[str] = set()
    sections: list[str] = []
    all_notes: list[str] = []
    total_fw = 0

    for mf_path in manifests:
        mf = json.loads(mf_path.read_text(encoding="utf-8"))
        src_dir = mf_path.parent
        job_id = mf["job_id"]
        target = mf["target"]
        subtarget = mf["subtarget"]
        devices = mf["devices"]
        fw_list = mf["firmware"]

        sections.append(f"### `{target}/{subtarget}` (`{job_id}`)")
        sections.append(f"- **Devices ({len(devices)})**: `{', '.join(devices)}`")
        sections.append("")
        sections.append("| File | Size | SHA-256 |")
        sections.append("| :--- | ---: | :--- |")

        for item in fw_list:
            name = str(item["name"])
            digest = str(item["sha256"])
            size = int(item["size"])
            src_file = src_dir / name
            if not src_file.is_file():
                continue
            dst_name = name
            if dst_name in seen_files:
                dst_name = f"{job_id}-{name}"
            seen_files.add(dst_name)
            shutil.copy2(src_file, upload_dir / dst_name)
            all_sha.append((digest, dst_name))
            total_fw += 1
            sections.append(f"| `{dst_name}` | {_fmt_size(size)} | `{digest[:16]}...` |")

        for meta_name in mf.get("metadata_files", []):
            if not str(meta_name).endswith(".manifest"):
                continue
            src_meta = src_dir / str(meta_name)
            if not src_meta.is_file():
                continue
            dst_meta = str(meta_name)
            if dst_meta in seen_files:
                dst_meta = f"{job_id}-{dst_meta}"
            seen_files.add(dst_meta)
            shutil.copy2(src_meta, upload_dir / dst_meta)

        sections.append("")
        for n in mf.get("notes", []):
            if n not in all_notes:
                all_notes.append(n)

    if total_fw == 0:
        print("[ERROR] No firmware files collected for release.", file=sys.stderr)
        return 1

    all_sha.sort(key=lambda pair: pair[1])
    sha_txt = "\n".join(f"{digest}  {name}" for digest, name in all_sha) + "\n"
    (upload_dir / "sha256sums.txt").write_text(sha_txt, encoding="utf-8")

    header_lines = [
        f"## ZWRT Firmware Release (`{args.tag}`)",
        "",
        f"- **Commit**: `{args.commit}`",
        f"- **Scope**: `{args.scope}` (`{args.mode}`)",
        "- **Profile Config**: official minimal default",
        f"- **Total Firmware Files**: `{total_fw}`",
        "- **Build Identity**: `actions@ubuntu`",
        "",
        "> **刷机安全提醒**：首次刷机请务必先阅读仓库中的 `docs/flashing/README.md`，严禁擦写原厂校准分区。",
        "",
    ]
    if all_notes:
        header_lines.append("### 注意事项")
        for n in all_notes:
            header_lines.append(f"- {n}")
        header_lines.append("")

    notes_content = "\n".join(header_lines + sections)
    notes_path = Path(args.notes_out)
    notes_path.parent.mkdir(parents=True, exist_ok=True)
    notes_path.write_text(notes_content, encoding="utf-8")
    print(f"[OK] Prepared {total_fw} release asset(s) + sha256sums.txt in {upload_dir}")
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="ZWRT GitHub Actions firmware build helper")
    sub = p.add_subparsers(dest="cmd", required=True)

    p_list = sub.add_parser("list", help="List all auto-discovered ZWRT device profiles")
    p_list.add_argument("--json", action="store_true", help="Emit JSON output")
    p_list.set_defaults(func=cmd_list)

    p_plan = sub.add_parser("plan", help="Resolve single target or multi-device list into GitHub Actions matrix JSON")
    p_plan.add_argument("--target", default="", help="Single device dropdown value (`<slug> (...)` or `<slug>`)")
    p_plan.add_argument("--devices", default="", help="Optional multi-device slugs (space/comma/newline separated; overrides --target)")
    p_plan.add_argument("--selector", default="", help="Legacy alias for --target")
    p_plan.add_argument("--mode", default="auto", choices=["auto", "per-device"])
    p_plan.add_argument("--max-jobs", type=int, default=20)
    p_plan.add_argument("--github-output", default=None)
    p_plan.add_argument("--github-summary", default=None)
    p_plan.set_defaults(func=cmd_plan)

    p_feeds = sub.add_parser("append-feeds", help="Validate and append custom feed lines to feeds.conf.default")
    p_feeds.add_argument("--feeds-file", default="feeds.conf.default")
    p_feeds.add_argument("--extra-feeds", default="")
    p_feeds.set_defaults(func=cmd_append_feeds)

    p_cfg = sub.add_parser("gen-config", help="Generate .config for a build job")
    p_cfg.add_argument("--target", required=True)
    p_cfg.add_argument("--subtarget", required=True)
    p_cfg.add_argument("--devices", required=True)
    p_cfg.add_argument("--output", default=".config")
    p_cfg.add_argument("--extra-packages", default="")
    p_cfg.add_argument("--extra-config", default="")
    p_cfg.add_argument("--enable-ccache", default="true")
    p_cfg.add_argument("--all-kmods", default="false")
    p_cfg.add_argument("--build-user", default="actions")
    p_cfg.add_argument("--build-host", default="ubuntu")
    p_cfg.set_defaults(func=cmd_gen_config)

    p_tc = sub.add_parser("toolchain-key", help="Compute exact cache key for precompiled host tools and toolchain")
    p_tc.add_argument("--target", required=True)
    p_tc.add_argument("--subtarget", required=True)
    p_tc.add_argument("--config", default=".config")
    p_tc.add_argument("--tools-stamp", default="")
    p_tc.add_argument("--toolchain-stamp", default="")
    p_tc.add_argument("--toolchain-dir", default="")
    p_tc.add_argument("--github-output", default=None)
    p_tc.set_defaults(func=cmd_toolchain_key)

    p_col = sub.add_parser("collect", help="Collect firmware artifacts and write sha256sums/manifest")
    p_col.add_argument("--target", required=True)
    p_col.add_argument("--subtarget", required=True)
    p_col.add_argument("--devices", required=True)
    p_col.add_argument("--job-id", required=True)
    p_col.add_argument("--bin-dir", default=None)
    p_col.add_argument("--out-dir", required=True)
    p_col.add_argument("--sr7420-blobs-present", default="false")
    p_col.add_argument("--all-kmods", default="false")
    p_col.add_argument("--summary-out", default=None)
    p_col.set_defaults(func=cmd_collect)

    p_rel = sub.add_parser("release-notes", help="Merge downloaded artifacts into release assets and notes")
    p_rel.add_argument("--artifacts-dir", required=True)
    p_rel.add_argument("--upload-dir", required=True)
    p_rel.add_argument("--notes-out", required=True)
    p_rel.add_argument("--tag", required=True)
    p_rel.add_argument("--commit", required=True)
    p_rel.add_argument("--scope", required=True)
    p_rel.add_argument("--mode", required=True)
    p_rel.set_defaults(func=cmd_release_notes)

    return p


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    sys.exit(main())
