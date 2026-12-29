#!/usr/bin/env python3
"""Makes a zip file of the Windows build, with the DLLs that it needs and their licences.

usage: windows_zip.py BUILD_FOLDER UCRT64_FOLDER OUT.zip

UCRT64_FOLDER is that of MSYS2. Fails if a DLL lacks something that another file wants from it, as
happens if they come from different compilers: Windows only finds out when the program runs.
"""
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

PROGRAMS = ["bmdebug.exe", "bmdebug-cli.exe", "sampler.exe"]
PLUGINS = ["platforms/qwindows.dll", "styles/qmodernwindowsstyle.dll"]
# Which package the DLLs are from, by the start of their names. All of them may be passed on, with
# their licences. Look into that before adding another one.
PACKAGES = {
    "Qt6": "qt6-base", "libKF6SyntaxHighlighting": "syntax-highlighting", "libb2": "libb2", "libbrotli": "brotli", "libbz2": "bzip2", "libdouble-conversion": "double-conversion",
    "libdwarf-": "libdwarf", "libfreetype": "freetype", "libgcc_s": "libgcc", "libglib": "glib2", "libgraphite2": "graphite2",
    "libharfbuzz-0": "harfbuzz", "libiconv": "libiconv", "libicu": "icu", "libintl": "gettext-runtime", "libmd4c": "md4c",
    "libpcre2": "pcre2", "libpng": "libpng", "libstdc++": "libstdc++", "libusb": "libusb", "libwinpthread": "libwinpthread",
    "libz-": "zlib", "zlib1": "zlib", "libzstd": "zstd",
}
README = """bmdebug for Windows 10 (version 1903 or later) and 11
==================================================

Unpack all of this into one folder, and start bmdebug.exe.

- Source debugging needs arm-none-eabi-gdb.exe, which is in Arm's GNU Toolchain. It is found on the
  path, or where Arm's installer puts it.
- Python scripts can use bmdebug.py, which starts bmdebug-cli.exe: keep both in this folder. See
  scripting.md.
- CMSIS-DAP probes work without a driver if they support CMSIS-DAP version 2.
- A J-Link needs the WinUSB driver, which Zadig (https://zadig.akeo.ie) can install. SEGGER's own
  software cannot use the J-Link then, until its driver is back. Not tried with a real one yet.

LICENSE.md is for bmdebug itself. The DLLs are by others: DLLS.txt says what they are, and their
licences are in the folder "licenses". Qt, libdwarf, libusb, GLib, libintl and libiconv are under the
LGPL: you may replace those files with your own builds of them.

libKF6SyntaxHighlighting.dll, for the colours in the source view, is under the MIT licence. It holds
descriptions of many languages by many authors, each with a licence of its own: mostly the MIT licence
or the LGPL, and for some the GPL. The sources tell which.
"""

objdump = shutil.which("x86_64-w64-mingw32-objdump") or shutil.which("objdump")
strip = shutil.which("x86_64-w64-mingw32-strip") or shutil.which("strip")


def symbols(path):
    """What a file wants from each DLL, and what it has to offer."""
    text = subprocess.run([objdump, "-p", path], capture_output=True, text=True, check=True).stdout
    wants, dll = {}, None
    for line in text.split("Export Table")[0].splitlines():
        if m := re.match(r"\s*DLL Name: (\S+)", line):
            dll = wants.setdefault(m[1].lower(), [])
        elif dll is not None and (m := re.match(r"\s+[0-9a-f]+\s+(?:<none>|[0-9a-f]+)\s+(?:[0-9a-f]+\s+)?(\S+)\s*$", line)):
            dll.append(m[1])
    return wants, set(re.findall(r"^\s+\[\s*\d+\].*?\s(\S+)$", text, re.M))


def main():
    build, ucrt, out = map(pathlib.Path, sys.argv[1:4])
    here = pathlib.Path(__file__).resolve().parent.parent
    there = {f.name.lower(): f for f in (ucrt / "bin").glob("*.dll")}
    files = {name: build / name for name in PROGRAMS}
    files |= {name: ucrt / "share/qt6/plugins" / name for name in PLUGINS}
    todo, known, problems, packages = list(files.values()), {}, [], {}
    while todo:
        path = todo.pop()
        if path in known:
            continue
        known[path] = symbols(path)
        for dll in known[path][0]:
            if dll in there:
                files[there[dll].name] = there[dll]
                todo.append(there[dll])
    for path, (wants, _) in known.items():
        for dll, names in wants.items():
            if dll in there and (missing := [n for n in names if n not in known[there[dll]][1]]):
                problems.append(f"{path.name} needs {', '.join(missing[:5])} from {dll}, which does not have it")
            elif dll not in there and (dll.startswith("lib") or dll.startswith("qt6")):
                problems.append(f"{path.name} needs {dll}, which is not there")
    for name in sorted(files):
        if name.endswith(".dll") and name not in PLUGINS:
            package = next((p for start, p in PACKAGES.items() if name.startswith(start)), None)
            if package:
                packages.setdefault(package, []).append(name)
            else:
                problems.append(f"what licence is {name} under?")
    licenses = {}
    for package in packages:
        found = [f for f in (ucrt / "share/licenses" / package).rglob("*") if f.is_file()] or list((ucrt / "share" / package).glob("*/LICENSE"))
        found = found or sorted((here / "tools/licenses" / package).glob("*.txt"))  # those that MSYS2 leaves out
        licenses[package] = found
        if not found:
            problems.append(f"no licence found for {package}")
    if problems:
        sys.exit("\n".join(problems))

    folder = out.stem
    with tempfile.TemporaryDirectory() as tmp, zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for name, path in sorted(files.items()):
            if name in PROGRAMS:  # the debug information is ten times their size
                small = pathlib.Path(tmp) / name
                subprocess.run([strip, "-o", small, path], check=True)
                path = small
            z.write(path, f"{folder}/{name}")
        for package, found in sorted(licenses.items()):
            for f in found:
                own = ucrt / "share/licenses" / package
                inside = f.relative_to(own) if f.is_relative_to(own) else f.name
                z.write(f, f"{folder}/licenses/{package}/{inside}")
        z.write(here / "LICENSE.md", f"{folder}/LICENSE.md")
        z.write(here / "python/bmdebug.py", f"{folder}/bmdebug.py")
        z.write(here / "docs/scripting.md", f"{folder}/scripting.md")
        z.writestr(f"{folder}/README.txt", README.replace("\n", "\r\n"))
        lines = ["These come from MSYS2 (https://packages.msys2.org), which also has their sources and how they were built.", ""]
        lines += [f"{p}: {', '.join(names)}" for p, names in sorted(packages.items())]
        z.writestr(f"{folder}/DLLS.txt", "\r\n".join(lines) + "\r\n")
    print(f"{out}: {len(files)} files, {out.stat().st_size / 1e6:.0f} MB")


if __name__ == "__main__":
    main()
