"""Package a built Jaco into a distributable directory.

The layout is the same on every OS:

    dist/
      jaco[.exe]        the compiler and VM
      jaco-lsp[.exe]    the standalone language server
      <libffi shared library>   e.g. libffi-8.dll, libffi.so.8, libffi.dylib
      std/              the standard library (Jaco reads it next to the exe)
      bin/<platform>/   the platform's libraries (win, linux or darwin)
        dlls/           shared libraries (raylib.dll, libraylib.so, ...)
        libs/           import and static libraries (raylibdll.lib, .a, and
                        every Windows SDK import library on Windows)

Meson builds are preferred when the build directory is not given:

    python tools/package.py
    python tools/package.py --build-dir build-llvm --output dist
    meson compile -C build package        # same, through Meson
"""
import argparse
import json
import os
import shutil
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
EXE_SUFFIX = ".exe" if os.name == "nt" else ""
PREFERRED_BUILDS = ["build-meson", "build-llvm", "build-release", "build", "build-nollvm"]
SHARED_SUFFIXES = (".dll", ".so", ".dylib")


def is_meson_build(directory):
    return (directory / "meson-info" / "meson-info.json").exists()


def find_build_dir(explicit):
    if explicit:
        directory = Path(explicit)
        if not directory.is_absolute():
            directory = ROOT / directory
        if not directory.is_dir():
            raise SystemExit(f"build directory '{explicit}' does not exist")
        return directory
    candidates = [ROOT / name for name in PREFERRED_BUILDS]
    candidates += sorted(path for path in ROOT.glob("build*") if path.is_dir())
    for directory in candidates:
        if (is_meson_build(directory)
                and (directory / ("jaco" + EXE_SUFFIX)).exists()
                and (directory / ("jaco-lsp" + EXE_SUFFIX)).exists()):
            return directory
    raise SystemExit("no Meson build with jaco and jaco-lsp found; build one first "
                     "(meson compile -C build) or pass --build-dir")


def pe_import_names(executable):
    """The DLL names a Windows executable imports (empty on other platforms)."""
    data = Path(executable).read_bytes()
    if len(data) < 64 or data[:2] != b"MZ":
        return []
    offset = struct.unpack_from("<I", data, 0x3C)[0]
    if data[offset:offset + 4] != b"PE\0\0":
        return []
    coff = offset + 4
    section_count = struct.unpack_from("<H", data, coff + 2)[0]
    optional_size = struct.unpack_from("<H", data, coff + 16)[0]
    optional = coff + 20
    magic = struct.unpack_from("<H", data, optional)[0]
    data_dirs = optional + (112 if magic == 0x20B else 96)
    import_rva = struct.unpack_from("<I", data, data_dirs + 8)[0]
    sections = optional + optional_size

    def rva_to_offset(rva):
        for index in range(section_count):
            section = sections + index * 40
            vaddr = struct.unpack_from("<I", data, section + 12)[0]
            vsize = struct.unpack_from("<I", data, section + 8)[0]
            raw_ptr = struct.unpack_from("<I", data, section + 20)[0]
            if vaddr <= rva < vaddr + max(vsize, 1):
                return raw_ptr + (rva - vaddr)
        return None

    names = []
    position = rva_to_offset(import_rva) if import_rva else None
    while position is not None:
        descriptor = data[position:position + 20]
        if len(descriptor) < 20 or descriptor == b"\0" * 20:
            break
        name_offset = rva_to_offset(struct.unpack_from("<I", descriptor, 12)[0])
        if name_offset is not None:
            end = data.index(b"\0", name_offset)
            names.append(data[name_offset:end].decode("ascii", "replace"))
        position += 20
    return names


def is_system_library(name):
    if name.lower().startswith("api-ms-win-"):
        return True
    if os.name == "nt":
        root = os.environ.get("SystemRoot", r"C:\Windows")
        return (Path(root) / "System32" / name).exists()
    return name.startswith(("ld-linux", "libc.", "libm.", "libpthread.", "libdl."))


def search_directories(build_dir):
    directories = []
    introspection = build_dir / "meson-info" / "intro-dependencies.json"
    if introspection.exists():
        try:
            dependencies = json.loads(introspection.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            dependencies = []
        for dependency in dependencies:
            for argument in dependency.get("link_args", []):
                library = Path(argument)
                directories.append(library.parent)
                # mingw keeps DLLs in <prefix>/bin next to <prefix>/lib
                directories.append(library.parent.parent / "bin")
    for entry in os.environ.get("PATH", "").split(os.pathsep):
        if entry:
            directories.append(Path(entry))
    directories += [build_dir, Path("/usr/lib"), Path("/usr/local/lib"), Path("/opt/homebrew/lib")]
    unique = []
    seen = set()
    for directory in directories:
        text = str(directory)
        if text not in seen and directory.is_dir():
            seen.add(text)
            unique.append(directory)
    return unique


def find_shared_library(name, directories):
    for directory in directories:
        candidate = directory / name
        if candidate.exists():
            return candidate
    return None


def find_libffi(executable, build_dir, explicit):
    if explicit:
        library = Path(explicit)
        if not library.exists():
            raise SystemExit(f"libffi library '{explicit}' does not exist")
        return library
    directories = search_directories(build_dir)
    imported = [name for name in pe_import_names(executable) if "ffi" in name.lower()]
    for name in imported:
        found = find_shared_library(name, directories)
        if found:
            return found
    candidates = []
    for directory in directories:
        try:
            entries = sorted(directory.iterdir())
        except OSError:
            continue
        for entry in entries:
            lower = entry.name.lower()
            if not lower.startswith("libffi") or not entry.is_file():
                continue
            if entry.suffix.lower() in SHARED_SUFFIXES or ".so." in lower:
                candidates.append(entry)
    if candidates:
        # prefer an exact SONAME-looking file over a development symlink
        candidates.sort(key=lambda path: (path.is_symlink(), -len(path.name)))
        return candidates[0]
    return None


def windows_sdk_library_dir():
    """The Windows SDK's x64 import libraries, when this is Windows and one is
    installed (the um\\x64 directory holding kernel32.lib)."""
    if os.name != "nt":
        return None
    roots = []
    program_files = os.environ.get("ProgramFiles(x86)") or os.environ.get("ProgramFiles")
    if program_files:
        roots.append(Path(program_files) / "Windows Kits" / "10" / "Lib")
    for entry in os.environ.get("LIB", "").split(os.pathsep):
        if entry:
            roots.append(Path(entry))
    for root in roots:
        if not root.is_dir():
            continue
        versions = sorted((path for path in root.iterdir() if path.is_dir()), reverse=True)
        for version in versions:
            for architecture in ("x64", "x86", "arm64"):
                candidate = version / "um" / architecture
                if (candidate / "kernel32.lib").exists():
                    return candidate
            if (root / "kernel32.lib").exists():
                return root
    return None


def main():
    parser = argparse.ArgumentParser(description="Package a built Jaco into a directory")
    parser.add_argument("--build-dir", help="Meson build directory (preferred; auto-detected)")
    parser.add_argument("--output", default=str(ROOT / "dist"), help="output directory (default: dist)")
    parser.add_argument("--libffi", help="explicit path to the libffi shared library")
    parser.add_argument("--stamp", help="touch this file when packaging finishes (used by Meson)")
    parser.add_argument("--clean", action="store_true", help="remove the output directory first")
    args = parser.parse_args()

    build_dir = find_build_dir(args.build_dir)
    output = Path(args.output)
    if not output.is_absolute():
        output = Path.cwd() / output
    executables = []
    for name in ("jaco", "jaco-lsp"):
        path = build_dir / (name + EXE_SUFFIX)
        if not path.exists():
            raise SystemExit(f"'{path}' is missing; build it first (meson compile -C {build_dir.name})")
        executables.append(path)

    if args.clean and output.exists():
        shutil.rmtree(output)
    output.mkdir(parents=True, exist_ok=True)
    for path in executables:
        destination = output / path.name
        try:
            shutil.copy2(path, destination)
        except PermissionError:
            # a running editor language server or shell holds the old copy
            print(f"warning: cannot update {destination} (it is in use); keeping the old copy",
                  file=sys.stderr)

    libffi = find_libffi(executables[0], build_dir, args.libffi)
    if libffi:
        shutil.copy2(libffi, output / libffi.name)
    else:
        print("warning: no libffi shared library found; the package's FFI will be limited",
              file=sys.stderr)

    std_source = ROOT / "std"
    std_target = output / "std"
    if std_target.exists():
        shutil.rmtree(std_target)
    shutil.copytree(std_source, std_target, ignore_dangling_symlinks=True)

    # the platform's libraries that ship with the std bindings: shared ones
    # under bin/<platform>/dlls, import/static ones under bin/<platform>/libs.
    # Every platform directory is written (a dist can serve more than the
    # machine that built it); the compiler only searches the host's.
    def classify(entry):
        suffix = entry.suffix.lower()
        if suffix == ".dll" or suffix == ".lib":
            return ["win"]
        if suffix == ".so" or ".so." in entry.name.lower():
            return ["linux"]
        if suffix == ".dylib":
            return ["darwin"]
        if suffix == ".a":
            return ["linux", "darwin"]
        return []

    for entry in sorted(std_source.rglob("*")):
        if not entry.is_file():
            continue
        platforms = classify(entry)
        if not platforms:
            continue
        suffix = entry.suffix.lower()
        folder = "dlls" if suffix in SHARED_SUFFIXES or ".so." in entry.name.lower() else "libs"
        for platform_name in platforms:
            destination = output / "bin" / platform_name / folder
            destination.mkdir(parents=True, exist_ok=True)
            shutil.copy2(entry, destination / entry.name)

    # every Windows import library from the installed SDK, so any extern
    # `from "user32"` resolves; skipped when there is no Windows SDK
    sdk_directory = windows_sdk_library_dir()
    if sdk_directory:
        destination = output / "bin" / "win" / "libs"
        destination.mkdir(parents=True, exist_ok=True)
        for entry in sorted(sdk_directory.glob("*.lib")):
            target = destination / entry.name
            # unchanged files are skipped: a build packages every time
            if target.exists() and target.stat().st_size == entry.stat().st_size:
                continue
            shutil.copy2(entry, target)

    print(f"packaged {build_dir.name} -> {output}")
    for path in sorted(output.iterdir()):
        print(f"  {path.name}")
    if args.stamp:
        Path(args.stamp).write_text(f"packaged {build_dir.name} into {output}\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
