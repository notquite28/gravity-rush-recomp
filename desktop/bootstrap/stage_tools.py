#!/usr/bin/env python3
"""Stage the public macOS bootstrap tools without staging an Apple SDK."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import tempfile
from urllib.parse import unquote, urlsplit


PYTHON_VERSION = "3.12.16"
PYTHON_KEY = f"cpython-{PYTHON_VERSION}-macos-aarch64-none"
PBS_REPO = "https://github.com/astral-sh/python-build-standalone"
CAPSTONE_VERSION = "5.0.9"
CAPSTONE_REPO = "https://github.com/capstone-engine/capstone"
CAPSTONE_WHEEL = (
    "https://files.pythonhosted.org/packages/42/9a/"
    "4eecfbc94961cda70301fd13de69042be1943bee456e37bc1369840601b1/"
    "capstone-5.0.9-py3-none-macosx_11_0_arm64.whl"
)
CAPSTONE_SHA256 = "fc269c5082e17d7f9f265cd6980e2fdc6ab572df913951d76db0357e06b8001d"

BREW_TOOLS = {
    "bin/cmake": ("cmake", "bin/cmake"),
    "bin/ninja": ("ninja", "bin/ninja"),
    "bin/glslangValidator": ("glslang", "bin/glslangValidator"),
    "lib/libSDL2-2.0.0.dylib": ("sdl2-compat", "lib/libSDL2-2.0.0.dylib"),
    # SDL2-compat uses dlopen, not LC_LOAD_DYLIB, for SDL3.
    "lib/libSDL3.0.dylib": ("sdl3", "lib/libSDL3.0.dylib"),
    "lib/libvulkan.1.dylib": ("vulkan-loader", "lib/libvulkan.1.dylib"),
    "lib/libMoltenVK.dylib": ("molten-vk", "lib/libMoltenVK.dylib"),
}
SYSTEM_PREFIXES = ("/usr/lib/", "/System/Library/")
MACHO_MAGICS = {
    bytes.fromhex(magic) for magic in (
        "feedface", "cefaedfe", "feedfacf", "cffaedfe", "cafebabe", "bebafeca",
        "cafebabf", "bfbafeca",
    )
}
DYLIB_LOADS = {
    "LC_LOAD_DYLIB", "LC_LOAD_WEAK_DYLIB", "LC_REEXPORT_DYLIB",
    "LC_LOAD_UPWARD_DYLIB", "LC_LAZY_LOAD_DYLIB",
}
NOTICE = re.compile(r"(?:license|licence|copying|copyright|notice|contributors|authors)(?:[._-].*)?", re.I)


class StageError(RuntimeError):
    pass


def run(*command, env=None):
    result = subprocess.run(command, env=env, text=True, capture_output=True)
    if result.returncode:
        raise StageError(f"{Path(command[0]).name} failed: {result.stderr.strip() or result.stdout.strip()}")
    return result.stdout


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def raw_github(repo, rev, path):
    return f"https://raw.githubusercontent.com/{repo.removeprefix('https://github.com/')}/{rev}/{path}"


def fetch(url):
    if urlsplit(url).scheme != "https":
        raise StageError(f"expected HTTPS source URL: {url}")
    contents = run("/usr/bin/curl", "--fail", "--silent", "--show-error", "--location",
                   "--proto", "=https", "--proto-redir", "=https", "--max-time", "20", url)
    if not contents.strip():
        raise StageError(f"empty source or notice: {url}")
    return contents


def copy_notices(files, dest, root):
    paths = []
    for file in sorted(set(files)):
        if file.is_file() and NOTICE.fullmatch(file.name) and file.stat().st_size:
            target = dest / file.name
            if target.exists() and target.read_bytes() != file.read_bytes():
                raise StageError(f"conflicting notices for {dest.name}: {file.name}")
            shutil.copyfile(file, target)
            paths.append(str(target.relative_to(root)))
    if not paths:
        raise StageError(f"no installed redistribution notices for {dest.name}")
    return sorted(set(paths))


class Notices:
    def __init__(self, root):
        self.root = root
        self.downloads = {}

    def add(self, component, name, url):
        path = self.root / "licenses" / component / name
        self.downloads[path] = url
        return str(path.relative_to(self.root))

    def collect(self):
        def save(item):
            path, url = item
            text = fetch(url)
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")

        with ThreadPoolExecutor(max_workers=8) as workers:
            list(workers.map(save, self.downloads.items()))


@dataclass
class MachO:
    deps: list
    rpaths: list
    install_id: str
    minimum: str


def inspect_macho(path):
    if run("/usr/bin/lipo", "-archs", path).strip() != "arm64":
        raise StageError(f"not a thin arm64 Mach-O: {path}")
    deps, rpaths = [], []
    install_id, minimum = "", ""
    loads = run("/usr/bin/otool", "-l", path)
    for block in re.split(r"^Load command \d+\n", loads, flags=re.M)[1:]:
        cmd = re.search(r"^\s*cmd (LC_\w+)$", block, re.M)[1]
        if cmd in DYLIB_LOADS | {"LC_ID_DYLIB", "LC_RPATH", "LC_LOAD_DYLINKER"}:
            value = re.search(r"^\s*(?:name|path) (.*?) \(offset \d+\)$", block, re.M)[1]
            if cmd == "LC_ID_DYLIB":
                install_id = value
            elif cmd == "LC_RPATH":
                rpaths.append(value)
            else:
                deps.append(value)
        elif cmd == "LC_BUILD_VERSION":
            if re.search(r"^\s*platform (\S+)$", block, re.M)[1].lower() not in {"macos", "1"}:
                raise StageError(f"not a macOS Mach-O: {path}")
            minimum = re.search(r"^\s*minos (\S+)$", block, re.M)[1]
        elif cmd == "LC_VERSION_MIN_MACOSX":
            minimum = re.search(r"^\s*version (\S+)$", block, re.M)[1]
        elif cmd in {"LC_DYLD_ENVIRONMENT", "LC_LOADFVMLIB", "LC_PREBOUND_DYLIB"}:
            raise StageError(f"unsupported {cmd} in {path}")
    if not minimum:
        raise StageError(f"missing macOS deployment target: {path}")
    return MachO(deps, rpaths, install_id, minimum)


def system_path(value):
    return value.startswith(SYSTEM_PREFIXES) and os.path.normpath(value).startswith(SYSTEM_PREFIXES)


def expand_loader_path(value, loader, executable):
    for prefix, base in (("@loader_path/", loader.parent), ("@executable_path/", executable.parent)):
        if value.startswith(prefix):
            return base / value[len(prefix):]
    if value.startswith("/"):
        return Path(value)
    raise StageError(f"unsupported dyld path in {loader}: {value}")


def linked_paths(ref, loader, executable, search):
    if ref.startswith("@rpath/"):
        return [base / ref[len("@rpath/"):] for base in search]
    return [expand_loader_path(ref, loader, executable)]


def rewrite_macho(path, info, replacements):
    changes = []
    if info.install_id and info.install_id != f"@rpath/{path.name}":
        changes += ["-id", f"@rpath/{path.name}"]
    for old, new in replacements.items():
        if old != new:
            changes += ["-change", old, new]
    for rpath in info.rpaths:
        changes += ["-delete_rpath", rpath]
    if changes:
        run("/usr/bin/install_name_tool", *changes, path)
        run("/usr/bin/codesign", "--force", "--sign", "-", path)
    run("/usr/bin/codesign", "--verify", "--strict", path)


def copy_native(src, dest):
    shutil.copyfile(src, dest)
    dest.chmod(0o755)


def stage_brew_binaries(root, kegs, cellar):
    paths, components = {}, {}

    def register(src, dest):
        src = src.resolve(strict=True)
        if not src.is_relative_to(cellar):
            raise StageError(f"not from a Homebrew keg: {src}")
        owner, version, *_ = src.relative_to(cellar).parts
        keg = cellar / owner / version
        if kegs.setdefault(owner, keg) != keg:
            raise StageError(f"multiple Homebrew kegs used for {owner}")
        if src not in paths and dest in components:
            raise StageError(f"duplicate library destination: {dest.name}")
        canonical = paths.setdefault(src, dest)
        components[canonical] = owner
        return canonical

    def copy(src, dest, executable, inherited=()):
        dest = register(src, dest)
        if dest.exists():
            return dest
        resolved = src.resolve(strict=True)
        info = inspect_macho(resolved)
        copy_native(resolved, dest)
        search = tuple(expand_loader_path(path, resolved, executable) for path in info.rpaths) + inherited
        changes = {}
        for ref in info.deps:
            if system_path(ref):
                continue
            candidates = linked_paths(ref, resolved, executable, search)
            linked = next((candidate for candidate in candidates if candidate.is_file()), None)
            if linked is None:
                raise StageError(f"{resolved.name}: cannot resolve {ref}")
            target = copy(linked, root / "lib" / linked.name, executable, search)
            changes[ref] = "@loader_path/" + os.path.relpath(target, dest.parent)
        rewrite_macho(dest, info, changes)
        return dest

    # Reserve explicit public names before following any equivalent source aliases.
    for output, (formula, source) in BREW_TOOLS.items():
        register(kegs[formula] / source, root / output)
    for output, (formula, source) in BREW_TOOLS.items():
        src = kegs[formula] / source
        copy(src, root / output, src.resolve())
    (root / "lib/libSDL3.dylib").symlink_to("libSDL3.0.dylib")
    return components


def stage_brew_data(root, kegs):
    share = kegs["cmake"] / "share"
    data = [d for d in share.glob("cmake*") if (d / "Modules/CMakeDetermineSystem.cmake").is_file()]
    if len(data) != 1:
        raise StageError("could not identify CMake's installed share directory")
    shutil.copytree(data[0], root / "share" / data[0].name, symlinks=True)
    sdl = root / "sdl2"
    shutil.copytree(kegs["sdl2-compat"] / "include/SDL2", sdl / "include/SDL2", symlinks=True)
    shutil.copyfile(kegs["sdl2-compat"] / "lib/cmake/SDL2/SDL2ConfigVersion.cmake",
                    sdl / "SDL2ConfigVersion.cmake")
    (sdl / "SDL2Config.cmake").write_text(
        'if(NOT TARGET SDL2::SDL2)\n'
        '  add_library(SDL2::SDL2 SHARED IMPORTED)\n'
        '  set_target_properties(SDL2::SDL2 PROPERTIES\n'
        '    IMPORTED_LOCATION "${CMAKE_CURRENT_LIST_DIR}/../lib/libSDL2-2.0.0.dylib"\n'
        '    INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_LIST_DIR}/include/SDL2")\n'
        'endif()\n', encoding="utf-8")
    manifest = read_json(kegs["molten-vk"] / "etc/vulkan/icd.d/MoltenVK_icd.json")
    manifest["ICD"]["library_path"] = "./libMoltenVK.dylib"
    write_json(root / "lib/MoltenVK_icd.json", manifest)


def brew_provenance(root, kegs, binaries, notices):
    records, pending = {}, sorted(kegs)
    while pending:
        name = pending.pop()
        if name in records:
            continue
        keg = kegs[name]
        receipt = read_json(keg / "INSTALL_RECEIPT.json")
        source = receipt["source"]
        if source["tap"] != "homebrew/core" or source["spec"] != "stable":
            raise StageError(f"no stable Homebrew core source receipt for {name}")
        recipe = (keg / ".brew" / f"{name}.rb").read_bytes()
        recipe_text = recipe.decode("utf-8")
        match = re.search(r'^\s+url "(https://[^\"]+)"\s*\n(?:\s+mirror [^\n]+\n)*\s+sha256 "([a-f0-9]{64})"',
                          recipe_text, re.M)
        if not match or not source["versions"]["stable"]:
            raise StageError(f"missing exact upstream source archive or version in {name} recipe")
        source_url, source_hash = match.groups()
        dest = root / "licenses" / name
        dest.mkdir()
        recipe_file = dest / f"{name}.rb"
        recipe_file.write_bytes(recipe)
        # Preserve the installed receipt without exposing the staging user's home directory.
        source.pop("path", None)
        write_json(dest / "INSTALL_RECEIPT.json", receipt)
        sbom = keg / "sbom.spdx.json"
        if sbom.exists():
            shutil.copyfile(sbom, dest / sbom.name)
        paths = copy_notices(list(keg.iterdir()) + list((keg / "share/licenses").glob("*/*")), dest, root)
        fields = {
            "version": source["versions"]["stable"], "keg_version": keg.name,
            "source_url": source_url, "source_sha256": source_hash, "notices": paths,
            "homebrew": {
                "formula_page": f"https://formulae.brew.sh/formula/{name}",
                "recipe": str(recipe_file.relative_to(root)),
                "recipe_sha256": hashlib.sha256(recipe).hexdigest(),
                "receipt": str((dest / "INSTALL_RECEIPT.json").relative_to(root)),
            },
            "binaries": sorted(str(path.relative_to(root)) for path, owner in binaries.items() if owner == name),
        }
        if sbom.exists():
            packages = read_json(sbom)["packages"]
            fields["homebrew"]["sbom"] = str((dest / sbom.name).relative_to(root))
            fields["homebrew"]["bottle_urls"] = sorted({
                p["downloadLocation"] for p in packages if p["name"] == name
                and p["downloadLocation"].startswith("https://ghcr.io/")
            })
        head = source.get("tap_git_head")
        if head:
            fields["homebrew"]["tap_commit_url"] = f"https://github.com/Homebrew/homebrew-core/tree/{head}"
        records[name] = fields
        for dep in receipt["runtime_dependencies"]:
            dep_name = dep["full_name"]
            dep_keg = keg.parent.parent / dep_name / dep["pkg_version"]
            if not dep_keg.is_dir() or kegs.setdefault(dep_name, dep_keg) != dep_keg:
                raise StageError(f"missing installed matching {dep_name} keg {dep['pkg_version']} for {name}")
            pending.append(dep_name)

        if name == "cmake":
            repo = "https://github.com/Kitware/CMake"
            tag = f"v{fields['version']}"
            for path in (
                "CONTRIBUTORS.rst", "Source/kwsys/Copyright.txt",
                "Utilities/GitSetup/LICENSE", "Utilities/GitSetup/NOTICE",
                "Utilities/KWIML/Copyright.txt", "Utilities/cmcppdap/LICENSE", "Utilities/cmcppdap/NOTICE",
                "Utilities/cmexpat/COPYING", "Utilities/cmjsoncpp/LICENSE", "Utilities/cmlibarchive/COPYING",
                "Utilities/cmliblzma/COPYING", "Utilities/cmlibrhash/COPYING", "Utilities/cmlibuv/LICENSE",
                "Utilities/cmllpkgc/LICENSE.rst", "Utilities/cmrapidhash/LICENSE", "Utilities/cmzstd/LICENSE",
            ):
                paths.append(notices.add(name, path.replace("/", "-"), raw_github(repo, tag, path)))
        elif name == "molten-vk":
            bundled = {}
            license_files = {
                "SPIRV-Cross": "LICENSE", "SPIRV-Headers": "LICENSE", "SPIRV-Tools": "LICENSE",
                "Vulkan-Headers": "LICENSE.md", "Vulkan-Tools": "LICENSE.txt", "cereal": "LICENSE",
            }
            for dep, repo, rev in re.findall(
                    r'resource "([^"]+)" do\s+(?:#[^\n]*\n\s+)?url "(https://github\.com/[^\"]+)\.git",\s+revision: "([0-9a-f]{40})"',
                    recipe_text):
                license_file = license_files[dep]
                bundled[dep] = {
                    "version": rev, "source_url": f"{repo}/archive/{rev}.tar.gz",
                    "notices": [notices.add(name, f"{dep}-{license_file}", raw_github(repo, rev, license_file))],
                }
            if set(bundled) != set(license_files):
                raise StageError("incomplete MoltenVK external source/notice information")
            fields["source_resources"] = bundled
    return records


def uv_env():
    return {k: v for k, v in os.environ.items() if not k.startswith(("UV_", "DYLD_", "PYTHON"))}


def stage_python(root, scratch, notices):
    env = uv_env()
    downloads = json.loads(run("uv", "--no-config", "python", "list", "--only-downloads",
                               "--show-urls", "--output-format", "json", PYTHON_VERSION, env=env))
    urls = [item["url"] for item in downloads if item["key"] == PYTHON_KEY]
    if len(urls) != 1:
        raise StageError(f"uv has no unique {PYTHON_KEY} installation archive")
    url = urls[0]
    pattern = (r"https://(?:releases\.astral\.sh/github|github\.com/astral-sh)/python-build-standalone/"
               r"releases/download/(\d{8})/cpython-" + re.escape(PYTHON_VERSION)
               + r"\+\1-aarch64-apple-darwin-install_only_stripped\.tar\.gz")
    match = re.fullmatch(pattern, unquote(url))
    if not match:
        raise StageError(f"unexpected uv Python archive: {url}")
    build = match[1]
    run("uv", "--no-config", "python", "install", "--no-bin", "--install-dir", scratch, PYTHON_KEY, env=env)
    install = scratch / PYTHON_KEY
    if (install / "BUILD").read_text(encoding="utf-8").strip() != build:
        raise StageError("installed Python build does not match the uv archive metadata")

    python = root / "python"
    bin_dir = python / "bin"
    bin_dir.mkdir(parents=True)
    copy_native(install / "bin/python3.12", bin_dir / "python3.12")
    interpreter = bin_dir / "python3"
    interpreter.symlink_to("python3.12")
    stdlib = python / "lib/python3.12"
    # Runtime-only: no pip/ensurepip, Tcl/Tk, tests, build configs or development artifacts.
    shutil.copytree(install / "lib/python3.12", stdlib, symlinks=True, ignore=shutil.ignore_patterns(
        "site-packages", "test", "tests", "__pycache__", "*.pyc", "*.a", "config-*",
        "ensurepip", "idlelib", "tkinter", "turtledemo", "_tkinter.*.so"))
    site = stdlib / "site-packages"
    run("uv", "--no-config", "pip", "install", "--no-index", "--no-deps", "--only-binary", ":all:",
        "--link-mode", "copy", "--python", interpreter, "--target", site,
        f"{CAPSTONE_WHEEL}#sha256={CAPSTONE_SHA256}", env=env)
    capstone_lib = site / "capstone/lib/libcapstone.dylib"
    if not capstone_lib.is_file() or capstone_lib.is_symlink():
        raise StageError("Capstone wheel did not install its macOS dylib")

    capstone_dest, python_dest = root / "licenses/capstone", root / "licenses/python"
    capstone_dest.mkdir()
    python_dest.mkdir()
    capstone_notices = copy_notices((site / f"capstone-{CAPSTONE_VERSION}.dist-info").rglob("*"), capstone_dest, root)
    for name in ("LICENSE.TXT", "LICENSE_LLVM.TXT"):
        capstone_notices.append(notices.add("capstone", f"source-{name}", raw_github(CAPSTONE_REPO, CAPSTONE_VERSION, name)))
    python_notices = copy_notices([stdlib / "LICENSE.txt"], python_dest, root)
    metadata_url = raw_github(PBS_REPO, build, "pythonbuild/downloads.json")
    metadata = json.loads(fetch(metadata_url))
    write_json(python_dest / "downloads.json", metadata)
    python_sources = {}
    for component in ("cpython-3.12", "bzip2", "expat", "libffi", "mpdecimal", "openssl-3.5",
                      "sqlite", "uuid", "xz", "zstd"):
        source = metadata[component]
        license_file = source["license_file"]
        python_sources[component] = {
            "version": source.get("actual_version", source["version"]),
            "source_url": source["url"], "source_sha256": source["sha256"],
            "notices": [notices.add("python", license_file, raw_github(PBS_REPO, build, license_file))],
        }
        if source.get("upstream_url"):
            python_sources[component]["upstream_url"] = source["upstream_url"]
    source = python_sources["cpython-3.12"]
    if source["version"] != PYTHON_VERSION:
        raise StageError("could not identify corresponding CPython source")
    python_notices.append(notices.add("python", "PBS-LICENSE", raw_github(PBS_REPO, build, "LICENSE")))
    python_notices.append(notices.add("python", "python-licenses.rst", raw_github(PBS_REPO, build, "python-licenses.rst")))

    for path in sorted(python.rglob("*")):
        if path.is_file() and not path.is_symlink() and is_macho(path):
            # PBS's runtime-only files and the wheel have no non-system load dependencies.
            path.chmod(0o755)
            info = inspect_macho(path)
            if any(not system_path(ref) for ref in info.deps):
                raise StageError(f"unexpected external Python or wheel dependency: {path}: {info.deps}")
            rewrite_macho(path, info, {})

    run(interpreter, "-I", "-B", "-c",
        "import sys, capstone; from pathlib import Path; from importlib.metadata import version; "
        f"assert sys.version_info[:3] == {tuple(map(int, PYTHON_VERSION.split('.')))!r}; "
        f"assert version('capstone') == {CAPSTONE_VERSION!r}; "
        "assert Path(capstone._cs._name).resolve() == Path(sys.argv[1]).resolve(); "
        "assert next(capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_ARM)"
        ".disasm(bytes.fromhex('0000a0e1'), 0)).mnemonic == 'mov'", capstone_lib, env=env)
    return {
        "python": {
            **source, "notices": python_notices + source["notices"], "pbs_build": build,
            "archive_url": url, "build_recipe_url": f"{PBS_REPO}/archive/refs/tags/{build}.tar.gz",
            "build_input_manifest": str((python_dest / "downloads.json").relative_to(root)),
            "build_input_manifest_url": metadata_url, "source_inputs": python_sources,
        },
        "capstone": {
            "version": CAPSTONE_VERSION, "source_url": f"{CAPSTONE_REPO}/archive/refs/tags/{CAPSTONE_VERSION}.tar.gz",
            "sdist_url": "https://files.pythonhosted.org/packages/39/01/6516910f546fbb996068207b9dd0229b14bc8dae223114d5e0e27d3cad11/capstone-5.0.9.tar.gz",
            "wheel_url": CAPSTONE_WHEEL, "wheel_sha256": CAPSTONE_SHA256,
            "notices": sorted(set(capstone_notices)), "binaries": [str(capstone_lib.relative_to(root))],
        },
    }


def is_macho(path):
    with path.open("rb") as stream:
        return stream.read(4) in MACHO_MAGICS


def audit(root):
    root.chmod(0o755)
    result = {}
    for path in sorted(root.rglob("*")):
        if path.is_symlink():
            if os.path.isabs(os.readlink(path)) or not path.resolve(strict=True).is_relative_to(root):
                raise StageError(f"not a bundle-relative symlink: {path}")
            continue
        if path.is_dir():
            path.chmod(0o755)
            continue
        path.chmod(0o755 if path.stat().st_mode & 0o111 else 0o644)
        if is_macho(path):
            info = inspect_macho(path)
            if info.rpaths or (info.install_id and info.install_id != f"@rpath/{path.name}"):
                raise StageError(f"unexpected install name or LC_RPATH in {path}")
            for ref in info.deps:
                if system_path(ref):
                    continue
                if not ref.startswith("@loader_path/"):
                    raise StageError(f"forbidden dependency in {path}: {ref}")
                linked = expand_loader_path(ref, path, path).resolve(strict=True)
                if not linked.is_relative_to(root / "lib") or not linked.is_file() or not is_macho(linked):
                    raise StageError(f"dependency outside native closure in {path}: {ref}")
            result[str(path.relative_to(root))] = {
                "minimum_macos": info.minimum, "dependencies": info.deps,
                **({"install_name": info.install_id} if info.install_id else {}),
            }
    return result


def stage_tools(out: Path) -> None:
    """Create the tools tree at an absent or empty output directory."""
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        raise StageError("stage-tools requires an arm64 macOS host")
    if out.is_symlink() or (out.exists() and (not out.is_dir() or any(out.iterdir()))):
        raise StageError(f"output must be an absent or empty directory: {out}")
    out = out.resolve()
    out.parent.mkdir(parents=True, exist_ok=True)
    cellar = Path(run("brew", "--cellar").strip()).resolve(strict=True)
    prefix = Path(run("brew", "--prefix").strip())
    kegs = {name: (prefix / "opt" / name).resolve(strict=True) for name, _ in BREW_TOOLS.values()}
    with tempfile.TemporaryDirectory(prefix=".stage-tools-", dir=out.parent) as temp:
        scratch = Path(temp)
        root = scratch / "tools"
        for area in ("bin", "lib", "licenses"):
            (root / area).mkdir(parents=True)
        notices = Notices(root)
        binaries = stage_brew_binaries(root, kegs, cellar)
        stage_brew_data(root, kegs)
        components = brew_provenance(root, kegs, binaries, notices)
        components.update(stage_python(root, scratch / "uv", notices))
        notices.collect()
        mach_o = audit(root)
        minimum_macos = max((item["minimum_macos"] for item in mach_o.values()),
                            key=lambda value: tuple(map(int, value.split("."))))
        write_json(root / "provenance.json", {
            "format": 1, "architecture": "arm64", "minimum_macos": minimum_macos,
            "components": components, "mach_o": mach_o,
            "dynamic_loads": {
                "lib/libSDL2-2.0.0.dylib": ["lib/libSDL3.dylib"],
                "lib/MoltenVK_icd.json": ["lib/libMoltenVK.dylib"],
            },
        })
        (root / "provenance.json").chmod(0o644)
        root.rename(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path, help="absent or empty destination for the tools tree")
    args = parser.parse_args()
    try:
        stage_tools(args.out)
    except (StageError, OSError, ValueError) as error:
        parser.exit(1, f"stage-tools: {error}\n")


if __name__ == "__main__":
    main()
