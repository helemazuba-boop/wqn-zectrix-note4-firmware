#!/usr/bin/env python3
"""WQN Note4 firmware release CLI.

Daily builds resolve by content fingerprint. Formal acceptance builds use an
explicit version and keep their records outside the daily version index.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shlex
import shutil
import socket
import subprocess
import sys
import tempfile
from datetime import datetime
from pathlib import Path

import versioning as V

HISTORY_NAME = "flash-history.jsonl"


# --------------------------------------------------------------------------
# helpers
# --------------------------------------------------------------------------


def resolve_build_dir(build_dir: str | None) -> Path:
    path = Path(build_dir or V.DEFAULT_BUILD_DIR)
    return path if path.is_absolute() else V.PROJECT_DIR / path


def dist_dir() -> Path:
    return V.PROJECT_DIR / "dist"


def build_sdkconfig(build_dir: str | None) -> Path:
    description = load_json(resolve_build_dir(build_dir) / "project_description.json")
    if isinstance(description, dict) and isinstance(description.get("config_file"), str):
        return Path(description["config_file"])
    return V.PROJECT_DIR / "sdkconfig"


def build_source_manifest(build_dir: str | None) -> dict[str, str]:
    manifest = V.source_manifest()
    config = build_sdkconfig(build_dir)
    if config.is_file():
        manifest["sdkconfig"] = V.sha256_file(config)
    return manifest


def build_word_language(build_dir: str | None) -> str:
    config = load_json(resolve_build_dir(build_dir) / "config" / "sdkconfig.json")
    return "ja" if isinstance(config, dict) and config.get("WQN_WORD_LANGUAGE_JAPANESE") is True else "en"


def release_dir(version: str) -> Path:
    return dist_dir() / version


def run(cmd: list[str], env: dict[str, str] | None = None, cwd: Path | None = None) -> None:
    print("+", " ".join(str(x) for x in cmd))
    subprocess.run(cmd, env=env, cwd=str(cwd or V.PROJECT_DIR), check=True)


def collect_identity(
    build_dir: str | None, kind: str, remote_max_serial: int = 0,
    *, remote_index: dict | None = None, formal_version: str | None = None,
) -> dict:
    manifest = build_source_manifest(build_dir)
    profile = V.profile_from_build_dir(build_dir)
    idf = V.idf_version()
    fp = V.fingerprint(manifest, profile, idf)
    base = V.base_commit()
    dirty = V.is_dirty()
    if formal_version is None:
        version, reused = V.assign_version(
            fp,
            base_commit=base,
            dirty=dirty,
            kind=kind,
            remote_max_serial=remote_max_serial,
            remote_index=remote_index,
        )
        created_at = (V.version_record(version) or {}).get("created_at") or V.utc_now_iso()
    else:
        if len(formal_version) > 31 or not re.fullmatch(
            r"(0|[1-9][0-9]*)([.](0|[1-9][0-9]*)){2}", formal_version
        ):
            raise SystemExit("Formal versions must be MAJOR.MINOR.PATCH and fit the ESP app descriptor")
        if kind != "release" or dirty or base == "nogit" or profile != "ai-local":
            raise SystemExit("Use a clean ai-local checkout with --kind release for a formal build")
        if manifest.get("sdkconfig", V.MISSING) == V.MISSING:
            raise SystemExit("Configure the ai-local sdkconfig before starting the formal build")
        if release_dir(formal_version).exists():
            raise SystemExit(f"Formal version {formal_version} already has a local record")
        version, reused, created_at = formal_version, False, V.utc_now_iso()
    return {
        "version": version,
        "created_at": created_at,
        "fingerprint": fp,
        "base_commit": base,
        "base_commit_short": base[:8] if base != "nogit" else "nogit",
        "dirty": dirty,
        "profile": profile,
        "idf": idf,
        "kind": kind,
        "reused": reused,
        "file_count": len(manifest),
        **({"formal": True} if formal_version is not None else {}),
    }


def write_identity_env(build_dir: Path, info: dict) -> Path:
    build_dir.mkdir(parents=True, exist_ok=True)
    target = build_dir / V.IDENTITY_ENV_NAME
    target.write_text(
        f"WQN_RELEASE_VERSION={info['version']}\n"
        f"WQN_FINGERPRINT={info['fingerprint']}\n"
        f"WQN_BASE_COMMIT={info['base_commit']}\n"
        f"WQN_DIRTY={1 if info['dirty'] else 0}\n",
        encoding="utf-8",
    )
    return target


def build_env(info: dict) -> dict[str, str]:
    created = datetime.fromisoformat(info["created_at"]).astimezone()
    return {
        **os.environ,
        "WQN_RELEASE_VERSION": info["version"],
        "WQN_BUILD_TIME": created.strftime("%Y-%m-%d %H:%M"),
    }


# --------------------------------------------------------------------------
# identity
# --------------------------------------------------------------------------


def cmd_identity(args: argparse.Namespace) -> int:
    info = collect_identity(args.build_dir, args.kind)
    env_path = write_identity_env(resolve_build_dir(args.build_dir), info)

    if args.format == "export":
        print(f"export WQN_RELEASE_VERSION={info['version']}")
        print(f"export WQN_FINGERPRINT={info['fingerprint']}")
    else:
        print(json.dumps(info, indent=2, ensure_ascii=False))

    state = "dirty" if info["dirty"] else "clean"
    reused = " (reused)" if info["reused"] else ""
    print(
        f"WQN Note4 build identity: {info['version']}{reused} "
        f"[{state}, base {info['base_commit_short']}, "
        f"{info['file_count']} files, idf {info['idf']}] -> {env_path}",
        file=sys.stderr,
    )
    return 0


# --------------------------------------------------------------------------
# build
# --------------------------------------------------------------------------


def run_architecture_gate() -> None:
    """The M8 gate is an `all` target that never blocks compilation, so run it alone."""
    run(
        [
            "cmake",
            f"-DWQN_PROJECT_DIR={V.PROJECT_DIR}",
            "-P",
            str(V.PROJECT_DIR / "cmake" / "verify_architecture.cmake"),
        ]
    )


def cmd_build(args: argparse.Namespace) -> int:
    info = collect_identity(
        args.build_dir,
        args.kind,
        remote_index=getattr(args, "remote_index", None),
        formal_version=getattr(args, "version", None),
    )
    print(f"Building {info['version']} ({info['fingerprint'][:12]})", file=sys.stderr)
    env = build_env(info)
    # A plain `idf.py build` skips cmake when no CMakeLists changed, which would
    # silently bake in whatever version was configured last. Reconfigure first so
    # WQN_RELEASE_VERSION always reaches the compile definitions.
    idf = ["idf.py", "--ccache" if getattr(args, "ccache", False) else "--no-ccache", "-B", args.build_dir]
    if info.get("formal"):
        idf += ["-DIDF_TARGET=esp32s3", "-DWQN_BUILD_PROFILE=ai-local"]
    run([*idf, "reconfigure"], env=env)
    run([*idf, "build"], env=env)
    run_architecture_gate()
    write_record(info, args.build_dir)
    return 0


# --------------------------------------------------------------------------
# record-build / record-flash
# --------------------------------------------------------------------------


def previous_release_dir(version: str) -> Path | None:
    versions = V.ordered_versions(V.load_version_index())
    if version not in versions:
        return None
    index = versions.index(version)
    return release_dir(versions[index - 1]) if index > 0 else None


def load_json(path: Path) -> dict | None:
    if not path.is_file():
        return None
    return json.loads(path.read_text(encoding="utf-8"))


def render_updatelog(info: dict, manifest: dict[str, str], prev_dir: Path | None) -> str:
    stamp = datetime.now().astimezone().strftime("%Y-%m-%d %H:%M %Z")
    modified, untracked = V.changed_file_count()
    lines = [
        f"## {info['version']} — {stamp} ({'dirty' if info['dirty'] else 'clean'})",
        "",
        f"Base commit: {info['base_commit_short']} "
        f"({modified} modified, {untracked} untracked)",
        f"Fingerprint: {info['fingerprint']}",
        f"Profile: {info['profile']} / IDF {info['idf']}",
        "",
    ]

    if prev_dir is None:
        lines.append("Changed vs: (first recorded version)")
    else:
        prev_manifest = load_json(prev_dir / "source-manifest.json")
        lines.append(f"Changed vs {prev_dir.name}:")
        if prev_manifest is None:
            lines.append("  (previous source manifest unavailable)")
        else:
            changes = V.diff_manifests(prev_manifest, manifest)
            if not changes:
                lines.append("  (no source change)")
            for status, path in changes:
                lines.append(f"  {status} {path}")

    prev_identity = load_json(prev_dir / "identity.json") if prev_dir else None
    commits = V.recent_commits((prev_identity or {}).get("base_commit", ""))
    if commits:
        lines.append("")
        lines.append("Recent commits:")
        lines.extend(f"  {line}" for line in commits)

    lines.append("")
    return "\n".join(lines)


def write_record(info: dict, build_dir: str | None) -> Path:
    target = release_dir(info["version"])
    manifest = build_source_manifest(build_dir)
    # Editing sources while a build is running would otherwise give the artifact
    # one version and the record another.
    actual = V.fingerprint(manifest, info["profile"], info["idf"])
    if actual != info["fingerprint"]:
        raise SystemExit(
            f"source changed during the build ({info['fingerprint'][:12]} -> "
            f"{actual[:12]}); re-run to get a consistent version"
        )

    app = app_artifact(build_dir)
    if info.get("formal") and (
        V.is_dirty() or V.base_commit() != info["base_commit"] or not (app or {}).get("sha256")
    ):
        raise SystemExit("Formal build lost its clean source identity or app image")
    target.mkdir(parents=True, exist_ok=not info.get("formal", False))

    (target / "source-manifest.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    V.write_changes_patch(target / "changes.patch")
    sdkconfig = build_sdkconfig(build_dir)
    if sdkconfig.is_file():
        shutil.copy2(sdkconfig, target / "sdkconfig")

    identity = {
        **info,
        "created_at": V.utc_now_iso(),
        "machine": socket.gethostname(),
        "word_language": build_word_language(build_dir),
        "app": app,
    }
    (target / "identity.json").write_text(
        json.dumps(identity, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
    )
    (target / "UPDATELOG.md").write_text(
        render_updatelog(info, manifest, previous_release_dir(info["version"])),
        encoding="utf-8",
    )

    print(f"Recorded {info['version']} -> {target}", file=sys.stderr)
    return target


def cmd_record_build(args: argparse.Namespace) -> int:
    write_record(collect_identity(args.build_dir, args.kind), args.build_dir)
    return 0


def app_artifact(build_dir: str | None) -> dict | None:
    flasher_args = resolve_build_dir(build_dir) / "flasher_args.json"
    data = load_json(flasher_args)
    if not data:
        return None
    app = data.get("app") or {}
    name = Path(app.get("file", "")).name
    if not name:
        return None
    path = resolve_build_dir(build_dir) / app.get("file", "")
    return {
        "offset": app.get("offset"),
        "file": name,
        "size": path.stat().st_size if path.is_file() else None,
        "sha256": V.sha256_file(path) if path.is_file() else None,
    }


def cmd_record_flash(args: argparse.Namespace) -> int:
    # The tree/IDF environment may have moved on since this image was built
    # (SKIP_BUILD or a concurrent edit). Record the verified artifact's identity
    # instead of assigning a fresh source version to an older binary.
    baked, info, actual_app = verified_build_identity(args)
    entry = {
        "ts": V.utc_now_iso(),
        "machine": args.machine or socket.gethostname(),
        "port": args.port,
        "status": args.status,
        "version": baked,
        "fingerprint": info["fingerprint"],
        "base_commit": info["base_commit_short"],
        "dirty": info["dirty"],
        "app_sha256": actual_app,
        "record_dir": f"dist/{baked}",
    }
    history = dist_dir() / HISTORY_NAME
    history.parent.mkdir(parents=True, exist_ok=True)
    with history.open("a", encoding="utf-8") as f:
        f.write(json.dumps(entry, ensure_ascii=False) + "\n")
    print(f"Flash recorded: {baked} on {args.port} ({args.status})", file=sys.stderr)
    return 0


# --------------------------------------------------------------------------
# verify-build
# --------------------------------------------------------------------------


def verified_build_identity(args: argparse.Namespace) -> tuple[str, dict, str]:
    """Refuse a build dir whose artifacts do not match the version baked into them.

    PROJECT_VER lives in the cmake cache and only changes when cmake
    reconfigures, and only `release.py build` reconfigures on purpose. A plain
    `idf.py build` therefore relinks new code under the previous version: the
    firmware is current but reports a version describing different sources, and
    nothing downstream can tell. Check the app image against the record written
    for its own baked version, so the answer does not depend on who ran the
    build or on what the tree looks like now.
    """
    build_dir = resolve_build_dir(args.build_dir)
    cache = build_dir / "CMakeCache.txt"
    if not cache.is_file():
        raise SystemExit(f"{cache} not found; build the firmware first")
    baked = ""
    for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("PROJECT_VER:"):
            baked = line.split("=", 1)[1].strip()
            break
    if not baked:
        raise SystemExit(f"No PROJECT_VER in {cache}; {args.build_dir} was never configured")

    hint = f"python3 tools/release/release.py build --build-dir {args.build_dir}"
    record_dir = release_dir(baked)
    identity = load_json(record_dir / "identity.json")
    if identity is None:
        raise SystemExit(
            f"{args.build_dir} is stamped {baked}, but {record_dir} holds no build record.\n"
            f"  That stamp did not come from the release tooling: a bare `idf.py build`\n"
            f"  keeps whatever cmake configured last.\n"
            f"  Re-run: {hint}"
        )

    actual_app = (app_artifact(args.build_dir) or {}).get("sha256")
    if not actual_app:
        raise SystemExit(f"Cannot read the app image under {build_dir}; nothing to verify")
    if identity.get("version") != baked:
        raise SystemExit(f"Build record version does not match {baked}; re-run: {hint}")
    recorded_app = (identity.get("app") or {}).get("sha256")
    if not recorded_app:
        raise SystemExit(f"No recorded app SHA256 for {baked}; re-run: {hint}")
    if recorded_app != actual_app:
        raise SystemExit(
            f"{args.build_dir} is stamped {baked}, but its app image is not the one\n"
            f"  recorded for that version ({recorded_app[:12]} != {actual_app[:12]}).\n"
            f"  The sources changed after the last release build, so this image would\n"
            f"  report a version describing different code.\n"
            f"  Re-run: {hint}"
        )

    return baked, identity, actual_app


def cmd_verify_build(args: argparse.Namespace) -> int:
    baked, identity, actual_app = verified_build_identity(args)
    record_dir = release_dir(baked)
    print(
        f"Verified: {args.build_dir} app matches the record for {baked} "
        f"[{identity.get('base_commit_short', '?')}, "
        f"{'dirty' if identity.get('dirty') else 'clean'}, app {actual_app[:12]}]",
        file=sys.stderr,
    )
    # A mismatch here only means the tree moved on after this image was built.
    # That is expected when re-flashing recorded artifacts with SKIP_BUILD=1, so
    # it warns instead of failing; the check above is the one that must hold.
    # List what changed: a pure tooling edit (deploy.bat) trips this too, and a
    # warning that cannot say "it is only the .bat" gets ignored.
    manifest = build_source_manifest(args.build_dir)
    fp = V.fingerprint(manifest, V.profile_from_build_dir(args.build_dir), V.idf_version())
    if identity.get("fingerprint") != fp:
        previous = load_json(record_dir / "source-manifest.json")
        detail = ""
        if previous:
            changes = V.diff_manifests(previous, manifest)
            if changes:
                shown = ", ".join(f"{status} {path}" for status, path in changes[:8])
                more = f" (+{len(changes) - 8} more)" if len(changes) > 8 else ""
                detail = f"\n  Changed since then: {shown}{more}"
        print(
            f"WARNING: the working tree has changed since {baked} was built.{detail}\n"
            f"  You are about to flash the recorded {baked} image, not the current sources.",
            file=sys.stderr,
        )
    return 0


# --------------------------------------------------------------------------
# package / publish
# --------------------------------------------------------------------------

PORTABLE_FLASHER = V.PROJECT_DIR / "tools" / "portable-flasher"
ESPTOOL_EXE = PORTABLE_FLASHER / ".cache" / "esptool.exe"
DEFAULT_REMOTE_BASE = "/www/wwwroot/alist_storage/WQN NOTE 4"


def remote_join(base: str, *parts: str) -> str:
    return "/".join([base.rstrip("/"), *parts])


def ssh_capture(host: str, command: str) -> str:
    result = subprocess.run(
        ["ssh", host, command],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
    )
    return result.stdout if result.returncode == 0 else ""


def scp_to(host: str, local: Path, remote: str) -> None:
    run(["scp", "-q", str(local), f"{host}:{remote}"])


def load_remote_index(host: str, base: str) -> dict:
    empty = {"schema": 1, "project": V.PROJECT_DIR.name, "latest": None, "days": {}}
    path = shlex.quote(remote_join(base, "index.json"))
    # Only a genuinely absent index means an empty server. An SSH/read failure
    # must stop publishing rather than discard the existing release registry.
    result = subprocess.run(
        ["ssh", host, f"if [ -f {path} ]; then cat {path}; elif [ -e {path} ]; then exit 1; "
         f"else printf '%s\\n' {shlex.quote(json.dumps(empty))}; fi"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, check=True,
    )
    return json.loads(result.stdout)


def store_remote_file(host: str, base: str, name: str, text: str) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        local = Path(tmp) / name
        local.write_text(text, encoding="utf-8")
        scp_to(host, local, remote_join(base, name))


def latest_release(index: dict) -> str | None:
    releases = [
        version
        for version in V.ordered_versions(index)
        if (V.record_from(index, version) or {}).get("kind") == "release"
    ]
    return releases[-1] if releases else None


def find_zip(target: Path) -> Path:
    zips = sorted(target.glob("WQN-Note4-Flasher-*.zip"))
    if not zips:
        raise SystemExit(f"No flasher zip found in {target}")
    return zips[-1]


def ensure_esptool() -> None:
    run(
        [
            sys.executable,
            str(PORTABLE_FLASHER / "ensure_portable_esptool.py"),
            "--output",
            str(ESPTOOL_EXE),
        ]
    )


def cmd_package(args: argparse.Namespace) -> int:
    # A package must retain the identity baked into the verified image. Never
    # assign today's source identity to binaries left by an earlier build.
    baked, identity, _ = verified_build_identity(args)
    manifest = build_source_manifest(args.build_dir)
    actual = V.fingerprint(
        manifest, V.profile_from_build_dir(args.build_dir), identity["idf"]
    )
    if actual != identity["fingerprint"]:
        raise SystemExit(
            f"Sources or build profile changed since {baked} was built; "
            f"re-run: python3 tools/release/release.py build --build-dir {args.build_dir} --kind release"
        )
    if identity.get("formal"):
        target = release_dir(baked)
        package = target / "package"
        if package.exists():
            raise SystemExit(f"Formal package for {baked} already exists")
        ensure_esptool()
        with tempfile.TemporaryDirectory(prefix=".package-", dir=target) as scratch:
            staged = Path(scratch) / "package"
            package_flasher(args.build_dir, baked, staged, target / "UPDATELOG.md")
            find_zip(staged)
            staged.rename(package)
        target = package
    else:
        info = {**identity, "kind": "release"}
        target = write_record(info, args.build_dir)
        V.write_source_snapshot(target / "source-snapshot.tgz", sdkconfig=build_sdkconfig(args.build_dir))
        ensure_esptool()
        package_flasher(args.build_dir, baked, target, target / "UPDATELOG.md")

    print(f"Packaged {baked} -> {find_zip(target)}", file=sys.stderr)
    return 0


def package_flasher(build_dir: str, version: str, target: Path, updatelog: Path) -> None:
    run([
        sys.executable,
        str(PORTABLE_FLASHER / "package_flasher.py"),
        "--build-dir",
        build_dir,
        "--output-dir",
        str(target),
        "--esptool-exe",
        str(ESPTOOL_EXE),
        "--release-version",
        version,
        "--extra",
        f"{updatelog}::UPDATELOG.md",
    ])


def cmd_publish(args: argparse.Namespace) -> int:
    _, identity, _ = verified_build_identity(args)
    info = identity
    if info.get("formal"):
        raise SystemExit("Formal packages use a separate release channel from the daily index")
    target = release_dir(info["version"])

    zip_path = find_zip(target)
    zip_sha = V.sha256_file(zip_path)
    remote_ver = remote_join(args.remote_base, "v", info["version"])
    index = load_remote_index(args.ssh_host, args.remote_base)
    date, _, serial = info["version"].rpartition(".")
    day = index.setdefault("days", {}).setdefault(date, {})
    existing = day.get(serial)
    if existing is not None:
        if existing.get("fingerprint") != info["fingerprint"]:
            raise SystemExit(
                f"Version {info['version']} is already published with a different fingerprint; "
                "run `release` to rebuild with a serial allocated from the remote index"
            )
        if existing.get("zip_sha256") != zip_sha:
            raise SystemExit(
                f"Version {info['version']} is immutable and already has a different package"
            )
        print(f"Already published {info['version']}; files preserved", file=sys.stderr)
        return 0

    print(f"Publishing {info['version']} -> {args.ssh_host}:{remote_ver}", file=sys.stderr)
    # Exclusive directory creation also protects against another publisher or
    # an incomplete upload not yet represented in index.json. Never overwrite.
    parent = remote_join(args.remote_base, "v")
    run(["ssh", args.ssh_host,
         f"mkdir -p {shlex.quote(parent)} && mkdir {shlex.quote(remote_ver)}"])
    for path in sorted(target.iterdir()):
        if path.is_file():
            scp_to(args.ssh_host, path, f"{remote_ver}/{path.name}")

    remote_sha = ssh_capture(
        args.ssh_host, f"sha256sum {shlex.quote(f'{remote_ver}/{zip_path.name}')}"
    ).split()
    if not remote_sha or remote_sha[0] != zip_sha:
        raise SystemExit(f"Remote sha256 mismatch for {zip_path.name}")

    # Preserve releases added while this package was uploading. The exclusive
    # version directory prevents a competing upload from changing our files.
    index = load_remote_index(args.ssh_host, args.remote_base)
    day = index.setdefault("days", {}).setdefault(date, {})
    if serial in day:
        raise SystemExit(f"Remote index changed for {info['version']}; publication stopped")

    day[serial] = {
        "version": info["version"],
        "kind": "release",
        "fingerprint": info["fingerprint"],
        "base_commit": info["base_commit"],
        "dirty": info["dirty"],
        "profile": info["profile"],
        "idf": info["idf"],
        "chip": (load_json(resolve_build_dir(args.build_dir) / "flasher_args.json") or {})
        .get("extra_esptool_args", {})
        .get("chip", "esp32s3"),
        "app": identity["app"],
        "zip": f"v/{info['version']}/{zip_path.name}",
        "zip_sha256": zip_sha,
        "created_at": identity.get("created_at", V.utc_now_iso()),
        "machine": identity.get("machine"),
    }
    index["latest"] = latest_release(index)
    store_remote_file(
        args.ssh_host, args.remote_base, "index.json", json.dumps(index, indent=2, ensure_ascii=False)
    )
    store_remote_file(
        args.ssh_host,
        args.remote_base,
        "latest.json",
        json.dumps(
            {
                "version": info["version"],
                "kind": "release",
                "fingerprint": info["fingerprint"],
                "dirty": info["dirty"],
                "app": day[serial]["app"],
                "zip": day[serial]["zip"],
                "zip_sha256": zip_sha,
                "published_at": V.utc_now_iso(),
            },
            indent=2,
            ensure_ascii=False,
        ),
    )

    section = (target / "UPDATELOG.md").read_text(encoding="utf-8")
    remote_log = ssh_capture(
        args.ssh_host, f"cat {shlex.quote(remote_join(args.remote_base, 'UPDATELOG.md'))}"
    )
    if f"## {info['version']} " not in remote_log:
        joined = section if not remote_log.strip() else f"{section}\n{remote_log}"
        store_remote_file(args.ssh_host, args.remote_base, "UPDATELOG.md", joined)

    print(f"Published {info['version']}; remote latest = {index['latest']}", file=sys.stderr)
    return 0


def cmd_release(args: argparse.Namespace) -> int:
    """One-click: build, record, package and publish the current working tree."""
    # Allocate the version before it is baked into the image. A packaged image
    # cannot safely be renumbered after discovering a remote serial collision.
    args.remote_index = load_remote_index(args.ssh_host, args.remote_base)
    args.kind = "release"
    cmd_build(args)
    cmd_package(args)
    return cmd_publish(args)


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="WQN Note4 firmware release tooling")
    sub = parser.add_subparsers(dest="command", required=True)

    identity = sub.add_parser("identity", help="resolve the version for this working tree")
    identity.add_argument("--build-dir", default=V.DEFAULT_BUILD_DIR)
    identity.add_argument("--kind", choices=("dev", "release"), default="dev")
    identity.add_argument("--format", choices=("export", "json", "text"), default="text")
    identity.set_defaults(func=cmd_identity)

    build = sub.add_parser("build", help="build the firmware and record its diff")
    build.add_argument("--build-dir", default=V.DEFAULT_BUILD_DIR)
    build.add_argument("--kind", choices=("dev", "release"), default="dev")
    build.add_argument("--version", help="explicit MAJOR.MINOR.PATCH for a formal ai-local build")
    build.add_argument("--ccache", action="store_true", help="reuse matching compiler objects")
    build.set_defaults(func=cmd_build)

    record_build = sub.add_parser("record-build", help="persist the diff for this version")
    record_build.add_argument("--build-dir", default=V.DEFAULT_BUILD_DIR)
    record_build.add_argument("--kind", choices=("dev", "release"), default="dev")
    record_build.set_defaults(func=cmd_record_build)

    verify_build = sub.add_parser(
        "verify-build", help="check a build dir's artifacts match the version baked into them"
    )
    verify_build.add_argument("--build-dir", default=V.DEFAULT_BUILD_DIR)
    verify_build.set_defaults(func=cmd_verify_build)

    record_flash = sub.add_parser("record-flash", help="append a flash event to the history")
    record_flash.add_argument("--build-dir", default=V.DEFAULT_BUILD_DIR)
    record_flash.add_argument("--port", required=True)
    record_flash.add_argument("--status", default="ok")
    record_flash.add_argument("--machine", default=None)
    record_flash.set_defaults(func=cmd_record_flash)

    package = sub.add_parser("package", help="build the portable flasher zip")
    package.add_argument("--build-dir", default=V.DEFAULT_BUILD_DIR)
    package.set_defaults(func=cmd_package)

    publish = sub.add_parser("publish", help="upload a packaged version and update the index")
    publish.add_argument("--build-dir", default=V.DEFAULT_BUILD_DIR)
    publish.add_argument("--ssh-host", default="aliyun")
    publish.add_argument("--remote-base", default=DEFAULT_REMOTE_BASE)
    publish.set_defaults(func=cmd_publish)

    release = sub.add_parser("release", help="package and publish")
    release.add_argument("--build-dir", default=V.DEFAULT_BUILD_DIR)
    release.add_argument("--ssh-host", default="aliyun")
    release.add_argument("--remote-base", default=DEFAULT_REMOTE_BASE)
    release.set_defaults(func=cmd_release)

    return parser


def main() -> int:
    args = build_parser().parse_args()
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
