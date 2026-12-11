#!/usr/bin/env python3
"""Dethrace-X: the original Xbox build of dethrace (Carmageddon), with the RXDK.

    python tools/build.py [-k] [-j N] [--only GROUP[,GROUP]] [--file PATTERN] [--cmd PATTERN]
                          [--no-link] [--clean]

Compiles with the RXDK's clang and the flags Rxdk.Cli uses, then links, runs imagebld and packs the disc:

    build/obj/<group>/...   objects, rebuilt when a source, a header it read (clang's depfile) or its command changes
    build/log/...           each failed file's compiler output, and the link's
    build/Dethrace-X.exe    the linked PE (with line tables, for symbols)
    build/Dethrace-X.xbe    the title
    out/Release/Build/Dethrace-X/   the title's files: default.xbe and the game's data (from game/, if there)
    out/Release/XISO/Dethrace-X.iso a disc image of them

Every library keeps its own include paths and defines, as in upstream's CMake (BRender's targets each have a private
drv.h, device.h, template.h ...). Groups, in link order: brender (BRender core, x86emu and the software drivers),
libs (libsmacker, inih), s3, smackw32, harness (upstream's harness.c and trace, without SDL), game (src/DETHRACE),
xbox (xbox/src: the platform, OS, audio and main).

-k keeps going past failures and lists them all; --cmd prints the compile command for the files matching PATTERN.
"""
import argparse
import concurrent.futures
import glob
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
BR = os.path.join(ROOT, "lib", "BRender-v1.3.2")
SRC = os.path.join(ROOT, "src")
XBOX = os.path.join(ROOT, "xbox")


def _env_path(*names):
    """The first of these environment variables that is set, with its value as a path."""
    for name in names:
        value = os.environ.get(name)
        if value:
            return os.path.expanduser(os.path.expandvars(value))
    return None


def _rxdk_root():
    # RXDK_ROOT is the documented name; RXDK_DIR is accepted as an alias.
    return (_env_path("RXDK_ROOT", "RXDK_DIR")
            or os.path.join(os.environ.get("ProgramData") or r"C:\ProgramData", "RXDK"))


def _llvm_dir(root):
    # RXDK_LLVM_DIR names the LLVM tree itself (the folder holding bin/clang.exe). Otherwise use the RXDK's
    # usual llvm\xbox-windows-x64, or llvm\ itself if the install is laid out that way.
    override = _env_path("RXDK_LLVM_DIR")
    if override:
        return override
    candidates = [os.path.join(root, "llvm", "xbox-windows-x64"), os.path.join(root, "llvm")]
    for candidate in candidates:
        if os.path.isfile(os.path.join(candidate, "bin", "clang.exe")):
            return candidate
    return candidates[0]


def _sdk_dir(root):
    # RXDK_SDK_DIR names the RXDK-SDK checkout itself (the folder holding include/ and lib/). Otherwise use
    # <RXDK>\sdk, or <RXDK> itself when RXDK_ROOT already points at that checkout.
    override = _env_path("RXDK_SDK_DIR")
    if override:
        return override
    candidates = [os.path.join(root, "sdk"), root]
    for candidate in candidates:
        if os.path.isfile(os.path.join(candidate, "include", "picolibc.h")):
            return candidate
    return candidates[0]


RXDK = _rxdk_root()
LLVM = _llvm_dir(RXDK)
SDK = _sdk_dir(RXDK)
CLANG = os.path.join(LLVM, "bin", "clang.exe")
SDK_INC = os.path.join(SDK, "include")
SDK_LIB = os.path.join(SDK, "lib")

TITLE = "Dethrace-X"
TITLE_NAME = "Dethrace-X"
# Team Resurgent's (TR, 0x5452) number in its list (the TitleID-DB repo)
TITLE_ID = "0x54520024"
STACK = 1048576


def libs():
    # libcompat: the MSVC runtime helpers (__alldiv ...) libxnet calls; not whole-archive (its maths would clash)
    return ["libd3d8.lib", "libxgraphics.lib", "libdsound.lib", "libxnet.lib", "libcompat.lib", "libxapi.lib",
            "libc.lib", "libcpp.lib", "libkernel.lib"]


def clang_resource_inc():
    found = sorted(glob.glob(os.path.join(LLVM, "lib", "clang", "*", "include")))
    if not found:
        raise SystemExit("build: no clang resource headers: expected %s"
                         % os.path.join(LLVM, "lib", "clang", "<version>", "include"))
    return found[-1]


def builtins_lib():
    found = sorted(glob.glob(os.path.join(LLVM, "lib", "clang", "*", "lib", "windows", "libclang_rt.builtins-i386.a")))
    if not found:
        raise SystemExit("build: no clang builtins library: expected %s"
                         % os.path.join(LLVM, "lib", "clang", "<version>", "lib", "windows",
                                        "libclang_rt.builtins-i386.a"))
    return found[-1]


def check_llvm():
    """Fail early, naming each missing piece, when the LLVM tree the RXDK ships is not usable."""
    missing = []
    if not os.path.isfile(CLANG):
        missing.append(("clang", CLANG))
    if not glob.glob(os.path.join(LLVM, "lib", "clang", "*", "include")):
        missing.append(("clang resource headers", os.path.join(LLVM, "lib", "clang", "<version>", "include")))
    if not glob.glob(os.path.join(LLVM, "lib", "clang", "*", "lib", "windows", "libclang_rt.builtins-i386.a")):
        missing.append(("clang builtins library",
                        os.path.join(LLVM, "lib", "clang", "<version>", "lib", "windows",
                                     "libclang_rt.builtins-i386.a")))
    if not missing:
        return
    print("build: cannot find a usable RXDK LLVM tree at %s" % LLVM, file=sys.stderr)
    if _env_path("RXDK_LLVM_DIR"):
        print("build: RXDK_LLVM_DIR is set to it; point it at the folder that holds bin\\clang.exe",
              file=sys.stderr)
    else:
        print("build: expected <RXDK>\\llvm\\xbox-windows-x64; set RXDK_ROOT (or RXDK_DIR) to the RXDK install, "
              "or RXDK_LLVM_DIR to the LLVM folder directly", file=sys.stderr)
    print("build: missing:", file=sys.stderr)
    for what, path in missing:
        print("  %-26s %s" % (what + ":", path), file=sys.stderr)
    raise SystemExit(1)


def check_sdk():
    """Fail early when the RXDK SDK's picolibc headers/libraries are not where the compile and link look."""
    missing = []
    for header in ("picolibc.h", "stdio.h"):
        path = os.path.join(SDK_INC, header)
        if not os.path.isfile(path):
            missing.append(("SDK header", path))
    if not os.path.isdir(SDK_LIB):
        missing.append(("SDK libraries", SDK_LIB))
    if not missing:
        return
    print("build: cannot find the RXDK SDK (picolibc headers and Xbox libraries) at %s" % SDK, file=sys.stderr)
    if _env_path("RXDK_SDK_DIR"):
        print("build: RXDK_SDK_DIR is set to it; point it at the RXDK-SDK checkout holding include/ and lib/",
              file=sys.stderr)
    else:
        print("build: clone https://github.com/Team-Resurgent/RXDK-SDK into %s, or set RXDK_SDK_DIR to that "
              "checkout" % os.path.join(RXDK, "sdk"), file=sys.stderr)
    print("build: missing:", file=sys.stderr)
    for what, path in missing:
        print("  %-26s %s" % (what + ":", path), file=sys.stderr)
    raise SystemExit(1)


# ---------------------------------------------------------------- flags

# What Rxdk.Cli passes, but -O2, SSE maths, function/data sections for --gc-sections, and _WIN32 undefined: the game,
# BRender and the harness then take their POSIX paths (picolibc), never <windows.h>. xbox/include/dethrace_xbox.h is
# included first everywhere: it routes the game's file calls to the Xbox's drives.
def base_flags():
    return ["-U_WIN32", "-U_WIN64", "-U__MINGW32__",
            "-target", "i686-pc-windows-gnu", "-isystem", clang_resource_inc(), "-isystem", SDK_INC,
            "-O2",
            "-fno-sanitize=undefined", "-march=pentium3", "-msse", "-mfpmath=sse", "-mlong-double-64",
            "-fno-math-errno", "-fno-strict-aliasing", "-fwrapv",
            "-fno-stack-protector", "-fms-extensions", "-nostdinc",
            "-include", "picolibc.h", "-include", os.path.join(XBOX, "include", "dethrace_xbox.h"),
            "-D_XBOX", "-DXBOX", "-U_DEBUG",
            "-femulated-tls", "-gline-tables-only", "-ffunction-sections", "-fdata-sections",
            "-fno-auto-import", "-std=gnu11",
            "-DBR_ENDIAN_BIG=0", "-DBR_ENDIAN_LITTLE=1", "-DBASED_FIXED=0", "-DBASED_FLOAT=1", "-DPARANOID=1",
            "-DDETHRACE_FIX_BUGS", "-DDETHRACE_3DFX_PATCH",
            "-Wno-unused-command-line-argument", "-Wno-pragma-pack", "-Wno-multichar", "-Wno-microsoft-anon-tag",
            "-Wno-unknown-pragmas", "-Wno-int-conversion", "-Wno-incompatible-pointer-types",
            "-Wno-deprecated-non-prototype", "-Wno-implicit-function-declaration", "-Wno-pointer-sign",
            "-Wno-parentheses", "-Wno-dangling-else", "-Wno-unused-value", "-Wno-format",
            "-Wno-incompatible-function-pointer-types", "-Wno-return-type", "-Wno-ignored-attributes",
            "-Wno-tautological-compare", "-Wno-logical-op-parentheses", "-Wno-switch",
            "-Wno-constant-conversion", "-Wno-shift-op-parentheses", "-Wno-array-bounds",
            "-Wno-macro-redefined", "-Wno-builtin-requires-header", "-Wno-incompatible-library-redeclaration"]


def rel(p):
    return os.path.relpath(p, ROOT).replace("\\", "/")


# ---------------------------------------------------------------- what is built

BR_PUBLIC = [os.path.join(BR, p) for p in ("core/inc", "core/fmt/include", "core/fw/include", "core/math/include")]
BR_DDI = [os.path.join(BR, p) for p in ("core/fw/ddi", "drivers/softrend/ddi", "core/host/ddi", "core/math/ddi",
                                        "core/pixelmap/ddi")]
HARNESS_INC = [os.path.join(SRC, "harness", "include")]
GAME_INC = [os.path.join(SRC, "DETHRACE"), os.path.join(SRC, "DETHRACE", "common"),
            os.path.join(SRC, "DETHRACE", "pd"), os.path.join(SRC, "S3", "include"),
            os.path.join(SRC, "smackw32", "include")]


def br(sub, files, defines=(), private=None, extra_inc=()):
    d = os.path.join(BR, sub)
    inc = [private or d] + list(extra_inc) + BR_PUBLIC + BR_DDI
    return {"name": "br_" + sub.replace("/", "_"), "dir": d, "sources": [os.path.join(d, f) for f in files],
            "inc": inc, "defines": list(defines)}


def cmake_sources(cmake, key=None):
    """The .c files a CMakeLists.txt names (all of them, or those in its set(KEY ...))."""
    with open(cmake, encoding="utf-8-sig") as fh:
        text = fh.read()
    if key:
        m = re.search(r"set\(\s*%s\s+(.*?)\)" % key, text, re.S)
        text = m.group(1)
    return re.findall(r"^\s*([\w/.-]+\.c)\s*$", text, re.M)


def groups():
    g = []
    v1 = ["-D__BR_V1DB__=0"]
    g.append(br("core/host", cmake_sources(os.path.join(BR, "core/host/CMakeLists.txt"), "HOST_FILES")))
    g.append(br("core/std", cmake_sources(os.path.join(BR, "core/std/CMakeLists.txt"), "STD_FILES"), v1))
    g.append(br("core/fw", cmake_sources(os.path.join(BR, "core/fw/CMakeLists.txt"), "FW_FILES"), v1))
    g.append(br("core/fmt", cmake_sources(os.path.join(BR, "core/fmt/CMakeLists.txt"), "FMT_FILES")))
    g.append(br("core/math", cmake_sources(os.path.join(BR, "core/math/CMakeLists.txt"), "MATH_FILES"), v1))
    g.append(br("core/pixelmap", cmake_sources(os.path.join(BR, "core/pixelmap/CMakeLists.txt"), "PIXELMAP_FILES"),
                v1))
    g.append(br("core/v1db", cmake_sources(os.path.join(BR, "core/v1db/CMakeLists.txt"), "V1DB_FILES")))
    g.append(br("core/nulldev", ["device.c", "glighting.c", "gprim.c"], v1))
    g.append(br("x86emu", ["x86emu.c"], extra_inc=[os.path.join(BR, "x86emu", "include")]))
    x86 = [os.path.join(BR, "x86emu", "include")]
    g.append(br("drivers/softrend", cmake_sources(os.path.join(BR, "drivers/softrend/CMakeLists.txt")),
                extra_inc=x86 + [os.path.join(BR, "drivers/softrend/ddi")]))
    g.append(br("drivers/pentprim",
                [s for s in cmake_sources(os.path.join(BR, "drivers/pentprim/CMakeLists.txt"))],
                ["-DPARTS=0xffff", "-DDEFINE_BR_ENTRY_POINT"], extra_inc=x86))
    g.append(br("drivers/virtual_fb", cmake_sources(os.path.join(BR, "drivers/virtual_fb/CMakeLists.txt"))))
    # the GPU renderer: glrend's structure on D3D8 (BRender's 3D for the game's 3dfx path)
    g.append(br("drivers/xboxd3d", sorted(os.path.basename(f) for f in glob.glob(os.path.join(BR, "drivers/xboxd3d/*.c"))),
                extra_inc=[os.path.join(BR, "core/v1db"), os.path.join(BR, "core/pixelmap")]))

    g.append({"name": "libsmacker", "sources": [os.path.join(ROOT, "lib/libsmacker", f) for f in
                                                ("smacker.c", "smk_bitstream.c", "smk_hufftree.c")],
              "inc": [os.path.join(ROOT, "lib/libsmacker")], "defines": []})
    g.append({"name": "inih", "sources": [os.path.join(ROOT, "lib/inih/ini.c")],
              "inc": [os.path.join(ROOT, "lib/inih")], "defines": []})
    g.append({"name": "s3", "sources": [os.path.join(SRC, "S3", f) for f in
                                        cmake_sources(os.path.join(SRC, "S3", "CMakeLists.txt"))],
              "inc": [os.path.join(SRC, "S3"), os.path.join(SRC, "S3", "include")] + HARNESS_INC + BR_PUBLIC,
              "defines": []})
    g.append({"name": "smackw32", "sources": [os.path.join(SRC, "smackw32", "smackw32.c")],
              "inc": [os.path.join(SRC, "smackw32", "include"), SRC, os.path.join(ROOT, "lib/libsmacker")]
              + HARNESS_INC + BR_PUBLIC, "defines": []})
    g.append({"name": "harness", "sources": [os.path.join(SRC, "harness", f) for f in ("harness.c", "harness_trace.c")],
              "inc": [os.path.join(SRC, "harness"), SRC, os.path.join(BUILD, "gen"), os.path.join(ROOT, "lib/inih")]
              + HARNESS_INC + BR_PUBLIC, "defines": ["-DDETHRACE_PLATFORM_XBOX"]})
    game = [os.path.join(SRC, "DETHRACE", s) for s in cmake_sources(os.path.join(SRC, "DETHRACE", "CMakeLists.txt"))
            if not s.startswith(("pc-win95", "pc-dos")) and s not in ("main.c", "pc-all/allnet.c")]
    g.append({"name": "game", "sources": game, "inc": GAME_INC + HARNESS_INC + BR_PUBLIC + BR_DDI,
              "defines": ["-DINSIDE_DETHRACE"]})
    # network play: upstream's UDP layer as it is, its BSD socket headers from xbox/include/netcompat (on libxnet)
    g.append({"name": "net", "sources": [os.path.join(SRC, "DETHRACE", "pc-all", "allnet.c")],
              "inc": [os.path.join(XBOX, "include", "netcompat")] + GAME_INC + HARNESS_INC + BR_PUBLIC + BR_DDI,
              "defines": ["-DINSIDE_DETHRACE"]})
    xb = sorted(glob.glob(os.path.join(XBOX, "src", "*.c")))
    g.append({"name": "xbox", "sources": xb,
              "inc": [os.path.join(XBOX, "include"), os.path.join(ROOT, "lib", "stb", "include"),
                      os.path.join(BUILD, "gen"),
                      os.path.join(SRC, "harness")] + GAME_INC + HARNESS_INC + BR_PUBLIC + BR_DDI,
              "defines": ["-DINSIDE_DETHRACE", "-DXBX_NO_REDIRECT"]})
    return g


def generate():
    gen = os.path.join(BUILD, "gen")
    os.makedirs(gen, exist_ok=True)
    try:
        ver = subprocess.run(["git", "-C", ROOT, "describe", "--tags", "--always"], capture_output=True,
                             text=True).stdout.strip()
    except OSError:
        ver = ""
    write_if_changed(os.path.join(gen, "version.h"),
                     '#ifndef VERSION_H\n#define VERSION_H\n#define DETHRACE_VERSION "%s (Xbox)"\n#endif\n'
                     % (ver or "unknown"))
    # the menu's font (xbox/fonts/Fredoka.ttf, SIL Open Font License) as a C array, for xbox_overlay.c
    data = open(os.path.join(XBOX, "fonts", "Fredoka.ttf"), "rb").read()
    lines = ["/* generated by tools/build.py from xbox/fonts/Fredoka.ttf (SIL Open Font License 1.1) */",
             "static const unsigned char kMenuFontTtf[%d] = {" % len(data)]
    for i in range(0, len(data), 24):
        lines.append("    " + ",".join("%d" % b for b in data[i:i + 24]) + ",")
    lines.append("};")
    write_if_changed(os.path.join(gen, "menu_font.h"), "\n".join(lines) + "\n")


def write_if_changed(path, text):
    if os.path.isfile(path):
        with open(path, encoding="utf-8") as fh:
            if fh.read() == text:
                return
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)


# ---------------------------------------------------------------- compiling

def obj_path(group, src):
    r = os.path.relpath(src, ROOT).replace("..", "_")
    return os.path.join(BUILD, "obj", group["name"], os.path.splitext(r)[0] + ".o")


def compile_cmd(g, src, obj):
    cmd = [CLANG] + base_flags()
    for i in g["inc"]:
        cmd += ["-I", i]
    cmd += g["defines"]
    cmd += ["-MD", "-MF", obj + ".d", "-c", src, "-o", obj]
    return cmd


def deps_newer(obj, cmd_text):
    if not os.path.isfile(obj):
        return True
    cmdf = obj + ".cmd"
    if not os.path.isfile(cmdf) or open(cmdf, encoding="utf-8").read() != cmd_text:
        return True
    dep = obj + ".d"
    if not os.path.isfile(dep):
        return True
    t = os.path.getmtime(obj)
    with open(dep, encoding="utf-8", errors="replace") as fh:
        text = fh.read().replace("\\\n", " ")
    # "target: deps" -- the target's own drive letter has a colon too, but no space after it
    parts = text.split(": ", 1)[1] if ": " in text else ""
    # paths are separated by unescaped spaces
    for p in re.split(r"(?<!\\) +", parts.strip()):
        p = p.replace("\\ ", " ").strip()
        if not p:
            continue
        if not os.path.isfile(p) or os.path.getmtime(p) > t:
            return True
    return False


def run(cmd, log):
    r = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    out = r.stdout + r.stderr
    if r.returncode != 0 and log:
        os.makedirs(os.path.dirname(log), exist_ok=True)
        with open(log, "w", encoding="utf-8") as fh:
            fh.write(out)
    return r.returncode, out


def first_errors(text, n=3):
    lines = [l for l in text.splitlines() if "error" in l]
    return "\n".join(lines[:n]) or text[-2000:]


def compile_group(g, jobs, keep_going, file_filter, show_cmd):
    work = []
    objs = []
    for src in g["sources"]:
        obj = obj_path(g, src)
        objs.append(obj)
        if file_filter and not re.search(file_filter, rel(src)):
            continue
        cmd = compile_cmd(g, src, obj)
        if show_cmd and re.search(show_cmd, rel(src)):
            print(subprocess.list2cmdline(cmd))
        text = subprocess.list2cmdline(cmd)
        if deps_newer(obj, text):
            work.append((src, obj, cmd, text))
    failed = []

    def one(item):
        src, obj, cmd, text = item
        os.makedirs(os.path.dirname(obj), exist_ok=True)
        log = os.path.join(BUILD, "log", g["name"], os.path.basename(src) + ".log")
        rc, out = run(cmd, log)
        if rc == 0:
            with open(obj + ".cmd", "w", encoding="utf-8") as fh:
                fh.write(text)
            if os.path.isfile(log):
                os.remove(log)
        return src, rc, out

    if work:
        print("build: %s: compiling %d of %d" % (g["name"], len(work), len(g["sources"])), flush=True)
    with concurrent.futures.ThreadPoolExecutor(jobs) as ex:
        for src, rc, out in ex.map(one, work):
            if rc != 0:
                failed.append(src)
                print("build: FAILED %s\n%s" % (rel(src), first_errors(out)), flush=True)
                if not keep_going:
                    raise SystemExit(1)
    return objs, failed


# ---------------------------------------------------------------- the dashboard's pictures

ICON_RDF = """// The dashboard's %(what)s (%(size)dx%(size)d), made by tools/build.py: DXT1 is the only format the dashboard draws.

out_version        XPR0
out_packedresource %(name)s.xbx
out_header         %(name)s.h

Texture %(tex)s
{
   Source %(src)s
   Format D3DFMT_DXT1
   Levels 1
}
"""


def dashboard_images():
    """xbox/icons/titleimage.bmp (128x128, beside the title) and saveimage.bmp (64x64, beside its saved games) as the
    .xbx textures imagebld puts in the XBE (/TITLEIMAGE, /DEFAULTSAVEIMAGE)."""
    gen = os.path.join(BUILD, "gen", "icons")
    os.makedirs(gen, exist_ok=True)
    out = []
    for name, tex, what, size in (("titleimage", "TitleImage", "title image", 128),
                                  ("saveimage", "SaveImage", "save image", 64)):
        src = os.path.join(XBOX, "icons", name + ".bmp")
        xbx = os.path.join(gen, name + ".xbx")
        if not os.path.isfile(xbx) or os.path.getmtime(xbx) < os.path.getmtime(src):
            write_if_changed(os.path.join(gen, name + ".rdf"),
                             ICON_RDF % dict(name=name, tex=tex, what=what, size=size, src=src.replace("\\", "/")))
            r = subprocess.run([os.path.join(RXDK, "tools", "bundler.exe"), "-q", name + ".rdf"], cwd=gen,
                               capture_output=True, text=True)
            if r.returncode != 0 or not os.path.isfile(xbx):
                sys.stdout.write(r.stdout + r.stderr)
                raise SystemExit("build: bundler failed on %s.rdf" % name)
        out.append(xbx)
    return out


# ---------------------------------------------------------------- linking

EH_BEGIN = '.section .eh_frame,"dr"\n.globl ___eh_frame_start\n___eh_frame_start:\n'
EH_END = ('.section .eh_frame$z,"dr"\n.globl ___eh_frame_end\n.globl ___rxdk_eh_frame_end_requires_rxdk_tools_1_3_6\n'
          '___eh_frame_end:\n___rxdk_eh_frame_end_requires_rxdk_tools_1_3_6:\n')


def archive(name, objs):
    lib = os.path.join(BUILD, "lib", name + ".lib")
    os.makedirs(os.path.dirname(lib), exist_ok=True)
    if os.path.isfile(lib) and all(os.path.getmtime(o) <= os.path.getmtime(lib) for o in objs):
        return lib
    if os.path.isfile(lib):
        os.remove(lib)
    rsp = lib + ".rsp"
    with open(rsp, "w", encoding="utf-8") as fh:
        fh.write("\n".join('"%s"' % o.replace("\\", "/") for o in objs) + "\n")
    r = subprocess.run([os.path.join(LLVM, "bin", "llvm-ar.exe"), "rcs", lib, "@" + rsp])
    if r.returncode != 0:
        raise SystemExit("build: archiving %s failed" % name)
    return lib


def link(objs):
    lk = os.path.join(BUILD, "link")
    os.makedirs(lk, exist_ok=True)
    eh = []
    for name, text in (("rxdk_eh_begin", EH_BEGIN), ("rxdk_eh_end", EH_END)):
        s = os.path.join(lk, name + ".S")
        write_if_changed(s, text)
        o = os.path.join(lk, name + ".o")
        r = subprocess.run([CLANG, "-target", "i686-pc-windows-gnu", "-march=pentium3", "-mlong-double-64", "-c", s,
                            "-o", o])
        if r.returncode != 0:
            raise SystemExit("build: assembling %s failed" % s)
        eh.append(o)
    rsp = os.path.join(lk, "objs.rsp")
    with open(rsp, "w", encoding="utf-8") as fh:
        fh.write("\n".join('"%s"' % o.replace("\\", "/") for o in objs) + "\n")
    exe = os.path.join(BUILD, TITLE + ".exe")
    cmd = [CLANG, eh[0], "@" + rsp] + [os.path.join(SDK_LIB, l) for l in libs()] + [builtins_lib(), eh[1],
           "-target", "i686-pc-windows-gnu", "-march=pentium3", "-nostdlib", "-nostartfiles",
           "-Wl,--image-base=0x10000", "-Wl,--gc-sections", "-Wl,--error-limit=0",
           "-Wl,-Map=" + os.path.join(lk, TITLE + ".map"),
           "-fuse-ld=lld", "-e", "XapiTitleStartup", "-o", exe]
    print("build: linking %d objects" % len(objs), flush=True)
    rc, out = run(cmd, os.path.join(BUILD, "log", "link.log"))
    if rc != 0:
        undef = sorted(set(re.findall(r"undefined symbol: (.+)", out)))
        print("build: link failed: %d undefined symbols (build/log/link.log)" % len(undef))
        for u in undef[:120]:
            print("  " + u)
        if not undef:
            print(first_errors(out, 20))
        raise SystemExit(1)
    xbe = os.path.join(BUILD, TITLE + ".xbe")
    title_image, save_image = dashboard_images()
    r = subprocess.run([os.path.join(RXDK, "tools", "imagebld.exe"), "/in:" + exe, "/out:" + xbe, "/nologo",
                        "/stack:%d" % STACK, "/nolibwarn", "/TESTID:" + TITLE_ID, "/TESTNAME:" + TITLE_NAME,
                        "/TESTVERSION:1", "/TITLEIMAGE:" + title_image, "/DEFAULTSAVEIMAGE:" + save_image],
                       capture_output=True, text=True)
    if r.returncode != 0:
        sys.stdout.write(r.stdout + r.stderr)
        raise SystemExit("build: imagebld failed")
    out = os.path.join(ROOT, "out", "Release")
    stage = os.path.join(out, "Build", TITLE)
    if os.path.isdir(stage):
        shutil.rmtree(stage)
    os.makedirs(stage)
    shutil.copy(xbe, os.path.join(stage, "default.xbe"))
    # the game's own files (the player's, never committed): game/DATA, game/MUSIC ... go on the disc as they are
    game = os.path.join(ROOT, "game")
    have_data = os.path.isdir(os.path.join(game, "DATA")) or os.path.isdir(os.path.join(game, "data"))
    if have_data:
        for name in os.listdir(game):
            p = os.path.join(game, name)
            if os.path.isdir(p):
                shutil.copytree(p, os.path.join(stage, name))
            else:
                shutil.copy(p, stage)
    os.makedirs(os.path.join(out, "XISO"), exist_ok=True)
    iso = os.path.join(out, "XISO", TITLE + ".iso")
    r = subprocess.run([os.path.join(RXDK, "tools", "xdvdfs.exe"), "pack", stage, iso], capture_output=True,
                       text=True)
    if r.returncode != 0:
        sys.stdout.write(r.stdout + r.stderr)
        raise SystemExit("build: xdvdfs failed")
    print("build: %s (%.2f MB), %s (%.1f MB)%s" % (
        rel(xbe), os.path.getsize(xbe) / 1048576.0, rel(iso), os.path.getsize(iso) / 1048576.0,
        "" if have_data else " -- no game data: put the game's DATA folder in game/"))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-k", action="store_true", help="keep going past failures")
    ap.add_argument("-j", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--only", help="comma-separated groups to compile (no link)")
    ap.add_argument("--file", help="compile only sources whose path matches this regex (no link)")
    ap.add_argument("--cmd", help="print the compile command of sources matching this regex")
    ap.add_argument("--no-link", action="store_true")
    ap.add_argument("--clean", action="store_true")
    a = ap.parse_args()
    if a.clean and os.path.isdir(BUILD):
        shutil.rmtree(BUILD)
    check_llvm()
    check_sdk()
    generate()
    only = a.only.split(",") if a.only else None
    all_objs = []
    all_failed = []
    archives = []
    for g in groups():
        if only and g["name"] not in only:
            objs = [obj_path(g, s) for s in g["sources"]]
            failed = []
        else:
            objs, failed = compile_group(g, a.j, a.k, a.file, a.cmd)
        all_failed += failed
        # the libraries as static libraries, as upstream links them: an object is linked only when something needs
        # it (BRender's default _BrBeginHook gives way to xbox_main.c's)
        if g["name"] in ("game", "xbox"):
            all_objs += objs
        else:
            archives.append((g["name"], objs))
    if all_failed:
        print("build: %d files failed:" % len(all_failed))
        for f in all_failed:
            print("  " + rel(f))
        raise SystemExit(1)
    if not (a.no_link or only or a.file):
        link(all_objs + [archive(n, o) for n, o in archives])


if __name__ == "__main__":
    main()
