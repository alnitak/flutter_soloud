#!/usr/bin/env python3
"""Generate test/CMakeLists.txt from the native test scripts.

The bash scripts in test/common/ are the source of truth for how each native
test is built. This tool runs every script with fake `c++`/`cc` compilers on
PATH that only record their arguments, then turns the recorded commands into
one CMake target per test executable, so the same suite builds with CMake and
runs with ctest on macOS, Linux and Windows.

Run it after adding or changing a test script:

    python3 test/support/gen_cmake.py

Apple-only decoder sources and frameworks found in the recorded (macOS)
commands are replaced with per-platform equivalents.

Most tests compile the same plugin and SoLoud sources. A source that several
tests compile with the same flags goes to an object library that those tests
link, so it is compiled once and not once for each test: every test is still
built from the sources and with the flags of its script.
"""

import os
import re
import shlex
import subprocess
import sys
import tempfile

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
TEST_DIRS = ["test/common"]
SRC_EXT = (".c", ".cc", ".cpp", ".mm", ".m")
SEP = "\x1f"

SHIM = r"""#!/bin/bash
{ printf '%s' "$(basename "$0")"; for a in "$@"; do printf '\x1f%s' "$a"; done; printf '\n'; } >> "$CAPTURE_FILE"
out=""; prev=""; stdin_src=0
for a in "$@"; do [ "$prev" == "-o" ] && out="$a"; [ "$a" == "-" ] && stdin_src=1; prev="$a"; done
if [ "$stdin_src" == "1" ]; then { printf 'STDIN%s' "$SEP_CHAR"; cat | base64; } >> "$CAPTURE_FILE"; fi
if [ -n "$out" ] && [ "$out" != "/dev/null" ]; then
  case "$out" in *.o) : > "$out" ;; *) printf '#!/bin/bash\n{ printf "RUN%%s%%s" "\x1f" "$(basename "$0")"; for a in "$@"; do printf "\x1f%%s" "$a"; done; printf "\\n"; } >> "%s"\nexit 0\n' "$CAPTURE_FILE" > "$out"; chmod +x "$out" ;; esac
fi
exit 0
"""

# Apple source -> CMake variable holding the current platform's equivalent.
PLATFORM_SOURCES = {
    "src/native_decoder/os_decoder_apple.mm": "${SOLOUD_OS_DECODER_SOURCE}",
    "src/audiobuffer/aac_stream_decoder_apple.mm": "${SOLOUD_AAC_DECODER_SOURCE}",
    "src/soloud_miniaudio_objc.mm": "${SOLOUD_APPLE_ONLY_SOURCES}",
}
# Tests whose script chains several runs through temporary files, or builds
# against the VST3 SDK outside the repository: ctest runs the script itself
# (Unix only) instead of building a target.
SCRIPT_ONLY = {"pull_mp3_seek_test", "simd_fallback_test", "vst3_param_changes_test"}
# Tests that run each case in a child process (fork, waitpid): not built on
# Windows.
POSIX_ONLY = {"bindings_null_args_test", "out_of_memory_test"}
XIPH_LIBS = {"ogg", "vorbis", "vorbisenc", "vorbisfile", "opus", "FLAC"}


def capture(script):
    with tempfile.TemporaryDirectory() as tmp:
        shim_dir = os.path.join(tmp, "shim")
        os.mkdir(shim_dir)
        shim = os.path.join(shim_dir, "c++")
        with open(shim, "w") as f:
            f.write(SHIM)
        os.chmod(shim, 0o755)
        for name in ("cc", "clang", "clang++", "g++", "gcc"):
            os.symlink(shim, os.path.join(shim_dir, name))
        cap = os.path.join(tmp, "capture.txt")
        open(cap, "w").close()
        env = dict(os.environ, CAPTURE_FILE=cap, SEP_CHAR=SEP, TMPDIR=tmp,
                   PATH=shim_dir + os.pathsep + os.environ["PATH"])
        subprocess.run(["bash", script], cwd=REPO, env=env, timeout=300,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        lines = open(cap, encoding="utf-8", errors="replace").read().splitlines()
        tmp = os.path.realpath(tmp) if False else tmp
    cmds, runs, i = [], {}, 0
    while i < len(lines):
        if lines[i].startswith("RUN" + SEP):
            parts = lines[i].split(SEP)[1:]
            runs[parts[0]] = [a for a in parts[1:] if not a.startswith(tmp)]
            i += 1
            continue
        argv = lines[i].split(SEP)[1:]
        stdin = None
        if i + 1 < len(lines) and lines[i + 1].startswith("STDIN" + SEP):
            import base64
            b64 = [lines[i + 1].split(SEP, 1)[1]]
            i += 2
            while i < len(lines) and SEP not in lines[i]:
                b64.append(lines[i])
                i += 1
            stdin = base64.b64decode("".join(b64)).decode()
        else:
            i += 1
        cmds.append((argv, stdin))
    return cmds, runs


def parse(argv):
    r = dict(out=None, compile_only=False, sources=[], objects=[], defines=[],
             includes=[], libdirs=[], libs=[], frameworks=[], options=[], lang=None)
    it = iter(range(len(argv)))
    k = 0
    while k < len(argv):
        a = argv[k]
        nxt = argv[k + 1] if k + 1 < len(argv) else None
        if a == "-o":
            r["out"] = nxt; k += 2; continue
        if a == "-c":
            r["compile_only"] = True
        elif a == "-x":
            r["lang"] = nxt; k += 2; continue
        elif a == "-I":
            r["includes"].append(nxt); k += 2; continue
        elif a.startswith("-I"):
            r["includes"].append(a[2:])
        elif a == "-L":
            r["libdirs"].append(nxt); k += 2; continue
        elif a.startswith("-L"):
            r["libdirs"].append(a[2:])
        elif a.startswith("-D"):
            r["defines"].append(a[2:])
        elif a.startswith("-l"):
            r["libs"].append(a[2:])
        elif a == "-framework":
            r["frameworks"].append(nxt); k += 2; continue
        elif a == "-":
            r["sources"].append("-")
        elif a.endswith(".o"):
            r["objects"].append(a)
        elif a.endswith(SRC_EXT) and not a.startswith("-"):
            r["sources"].append(a)
        elif a.startswith(("-O", "-g", "-w", "-W", "-std=", "-fsanitize",
                           "-fno-omit-frame-pointer", "-pthread")):
            pass
        elif a.startswith("-"):
            r["options"].append(a)
        k += 1
    return r


def cm_path(p):
    if p.startswith(("/opt/homebrew", "/usr/local")):
        return None  # Xiph prefix, handled by XIPH_* variables
    if os.path.isabs(p):
        return p
    return "${REPO_ROOT}/" + p


def emit_script_test(name, test_dir):
    script = os.path.basename(test_dir) + "/" + name + ".sh"
    return [
        "if(NOT WIN32)",
        f"  add_test(NAME {name} COMMAND bash ${{REPO_ROOT}}/test/{script} WORKING_DIRECTORY ${{REPO_ROOT}})",
        f"  set_tests_properties({name} PROPERTIES LABELS \"{os.path.basename(test_dir)};script\" SKIP_REGULAR_EXPRESSION \"^SKIPPED: ;\\nSKIPPED: \" TIMEOUT 900)",
        "endif()",
    ]


def platform_expansions(header):
    """The files each platform variable holds on each platform, read from the
    header: {platform: {"${VAR}": [files]}}, for APPLE, WIN32 and "" (the
    other platforms)."""
    variables = sorted(set(PLATFORM_SOURCES.values()))
    names = "|".join(v[2:-1] for v in variables)
    # The branch of the top-level if() each position of the header is in.
    branches = [(0, None)]
    for m in re.finditer(r"^(if|elseif|else|endif)\(([^)\n]*)\)", header, re.M):
        kind, cond = m.group(1), m.group(2)
        branch = None if kind == "endif" else "else" if kind == "else" else cond
        branches.append((m.start(), branch))
    values = {}  # branch -> {variable: files}
    for m in re.finditer(r"^\s*set\((" + names + r")\b([^)]*)\)", header, re.M):
        branch = [b for pos, b in branches if pos <= m.start()][-1]
        files = re.findall(r'\$\{REPO_ROOT\}/[^"\s)]+', m.group(2))
        values.setdefault(branch, {})["${" + m.group(1) + "}"] = files
    expansions = {}
    for platform, branch in (("APPLE", "APPLE"), ("WIN32", "WIN32"), ("", "else")):
        merged = dict(values.get(None, {}))
        merged.update(values.get(branch, {}))
        missing = [v for v in variables if v not in merged]
        if missing:
            sys.exit(f"gen_cmake: the header sets no {missing} for {platform or 'the other platforms'}")
        expansions[platform] = merged
    return expansions


def flags_of(r):
    """The compile flags a target gets in CMake: definitions, include
    directories, options."""
    incs = []
    for i in r["includes"]:
        p = cm_path(i)
        incs.append(p if p else "${XIPH_INCLUDE_DIR}")
    # CMake passes a target's definitions sorted, whatever their order here:
    # two scripts that list the same ones in another order compile alike.
    return (tuple(sorted(set(r["defines"]))), tuple(dict.fromkeys(incs)),
            tuple(o for o in r["options"] if o not in ("-x",)))


def plan_target(name, link, objects, test_dir, run_args, held):
    """What a test executable is built from: its condition, and its units. A
    unit is one or more sources and the flags they are compiled with. [held]
    has, for each platform variable, the files it holds on any platform."""
    srcs = []
    platform_vars = []
    apple_only = False
    for s in link["sources"]:
        if s in PLATFORM_SOURCES:
            platform_vars.append(PLATFORM_SOURCES[s])
        elif s.endswith((".mm", ".m")):
            apple_only = True
            srcs.append(cm_path(s))
        else:
            srcs.append(cm_path(s))
    for s in sorted(set(platform_vars)):
        srcs.append(s)
    needs_xiph = bool(XIPH_LIBS & set(link["libs"]))
    for o in objects.values():
        if XIPH_LIBS & set(o["libs"]):
            needs_xiph = True
    conds = []
    if apple_only or name.endswith("_apple"):
        conds.append("APPLE")
    if needs_xiph:
        conds.append("SOLOUD_XIPH_FOUND")
    if name in POSIX_ONLY:
        conds.append("NOT WIN32")
    own = flags_of(link)
    srcs = list(dict.fromkeys(srcs))
    # A platform variable stays in one unit with the listed files that it
    # holds on some platform. In two object libraries they would give the test
    # the same object twice on that platform (m4a_gapless.cpp on Windows); in
    # one target CMake compiles a source once however often it is listed.
    tied = []
    for v in [s for s in srcs if s in held]:
        bundle = {v} | {s for s in srcs if s in held[v]}
        for other in [b for b in tied if b & bundle]:
            bundle |= other
            tied.remove(other)
        tied.append(bundle)
    # (sources, flags, name of the test's own object library or None)
    units = [((s,), own, None) for s in srcs if not any(s in b for b in tied)]
    for bundle in tied:
        units.append((tuple(s for s in srcs if s in bundle), own, None))
    for oname, o in objects.items():
        osrc = o["generated"] if o.get("generated") else cm_path(o["sources"][0])
        units.append(((osrc,), flags_of(o), oname))
    return dict(name=name, conds=tuple(conds), own=own, units=units, link=link,
                label=os.path.basename(test_dir), run_args=run_args)


def share_units(targets, maybe_empty):
    """The object libraries for the units that several targets have.

    Units with the same flags and the same targets make one library, so a
    target gets from its libraries the sources of its script and no other.
    Returns the libraries and, for each shared unit, its library's name.
    """
    users = {}  # (sources, flags) -> the targets with that unit
    for t in targets:
        for sources, flags, _ in t["units"]:
            names = users.setdefault((sources, flags), [])
            if t["name"] not in names:
                names.append(t["name"])
    groups = {}  # (flags, targets) -> units
    for (sources, flags), names in users.items():
        if len(names) > 1:
            groups.setdefault((flags, tuple(names)), []).append(sources)
    by_name = {t["name"]: t for t in targets}
    libraries, library_of = [], {}
    for (flags, names), units in groups.items():
        sources = list(dict.fromkeys(s for unit in units for s in unit))
        # A library must hold a source on every platform.
        if all(s in maybe_empty for s in sources):
            continue
        name = f"soloud_shared_objs_{len(libraries) + 1:02d}"
        libraries.append(dict(name=name, flags=flags, sources=sources, users=names,
                              conds=[by_name[n]["conds"] for n in names]))
        for unit in units:
            library_of[(unit, flags)] = name
    return libraries, library_of


def target_parts(t, library_of):
    """The sources a target compiles itself, the shared libraries it links
    and its own object libraries."""
    inline, shared, private = [], [], []
    for sources, flags, oname in t["units"]:
        lib = library_of.get((sources, flags))
        if lib:
            if lib not in shared:
                shared.append(lib)
        elif oname:
            private.append((oname, sources[0], flags))
        else:
            inline += [s for s in sources if s not in inline]
    return inline, shared, private


def check_platforms(targets, libraries, library_of, expansions):
    """Ends the run if, on some platform, a target would link the same source
    from two places or a shared library would hold no source."""
    by_name = {t["name"]: t for t in targets}
    sources_of = {lib["name"]: lib["sources"] for lib in libraries}

    def enabled(t, platform):
        if "APPLE" in t["conds"] and platform != "APPLE":
            return False
        return not ("NOT WIN32" in t["conds"] and platform == "WIN32")

    for platform, holds in expansions.items():
        what = platform or "the other platforms"

        def files(sources):
            return {f for s in sources for f in holds.get(s, [s])}

        for lib in libraries:
            if any(enabled(by_name[n], platform) for n in lib["users"]) and not files(lib["sources"]):
                sys.exit(f"gen_cmake: {lib['name']} holds no source on {what}")
        for t in targets:
            if not enabled(t, platform):
                continue
            inline, shared, private = target_parts(t, library_of)
            places = [("its own sources", files(inline))]
            places += [(lib, files(sources_of[lib])) for lib in shared]
            places += [(oname, files([osrc])) for oname, osrc, _ in private]
            seen = {}
            for place, held in places:
                for f in held:
                    if f in seen:
                        sys.exit(f"gen_cmake: on {what} {t['name']} would link {f} "
                                 f"from {seen[f]} and from {place}")
                    seen[f] = place


def emit_library(lib):
    # The library is there when one of the tests that link it is.
    conds = list(dict.fromkeys(lib["conds"]))
    if () in conds:
        cond = ""
    elif len(conds) == 1:
        cond = " AND ".join(conds[0])
    else:
        cond = " OR ".join("(" + " AND ".join(c) + ")" for c in conds)
    ind = "  " if cond else ""
    count = len(lib["sources"])
    out = ["", f"# {count} source{'s' if count > 1 else ''}, {len(lib['users'])} tests"]
    if cond:
        out.append(f"if({cond})")
    out.append(f"{ind}add_library({lib['name']} OBJECT")
    for s in lib["sources"]:
        out.append(f"{ind}  {s}")
    out.append(f"{ind})")
    out += target_props(lib["name"], lib["flags"], ind)
    if cond:
        out.append("endif()")
    return out


def emit_target(t, library_of):
    name, link, conds = t["name"], t["link"], t["conds"]
    inline, shared, private = target_parts(t, library_of)
    out = []
    ind = "  " if conds else ""
    if conds:
        out.append(f"if({' AND '.join(conds)})")
    for oname, osrc, flags in private:
        out.append(f"{ind}add_library({oname} OBJECT {osrc})")
        out += target_props(oname, flags, ind)
    out.append(f"{ind}add_executable({name}")
    for s in inline:
        out.append(f"{ind}  {s}")
    for lib in shared + [oname for oname, _, _ in private]:
        out.append(f"{ind}  $<TARGET_OBJECTS:{lib}>")
    out.append(f"{ind})")
    out += target_props(name, t["own"], ind)
    if not inline:
        # Nothing to tell the linker's language from.
        out.append(f"{ind}set_target_properties({name} PROPERTIES LINKER_LANGUAGE CXX)")
    libs = []
    for l in link["libs"]:
        if l == "dl":
            libs.append("${CMAKE_DL_LIBS}")
        elif l == "m":
            libs.append("${SOLOUD_M_LIB}")
        elif l == "pthread":
            continue
        elif l in XIPH_LIBS:
            libs.append(f"${{XIPH_{l.upper()}_LIB}}")
        else:
            libs.append(l)
    libs.append("Threads::Threads")
    out.append(f"{ind}target_link_libraries({name} PRIVATE {' '.join(libs)} ${{SOLOUD_PLATFORM_LIBS}})")
    args = " ".join(shlex.quote(a) for a in t["run_args"] if not a.startswith("/"))
    out.append(f"{ind}add_test(NAME {name} COMMAND {name} {args} WORKING_DIRECTORY ${{REPO_ROOT}})".replace("  ", " "))
    out.append(f"{ind}set_tests_properties({name} PROPERTIES LABELS \"{t['label']}\" "
               f"SKIP_REGULAR_EXPRESSION \"^SKIPPED: ;\\nSKIPPED: \" TIMEOUT 900)")
    if conds:
        out.append("endif()")
    return out


def target_props(name, flags, ind):
    defines, incs, opts = flags
    out = []
    if defines:
        out.append(f"{ind}target_compile_definitions({name} PRIVATE {' '.join(defines)})")
    if incs:
        out.append(f"{ind}target_include_directories({name} PRIVATE {' '.join(incs)})")
    if opts:
        out.append(f"{ind}if(NOT MSVC)")
        out.append(f"{ind}  target_compile_options({name} PRIVATE {' '.join(opts)})")
        if "-ffp-contract=off" in opts:
            out.append(f"{ind}else()")
            out.append(f"{ind}  soloud_no_fp_contract({name})")
        out.append(f"{ind}endif()")
    return out


def main():
    header = open(os.path.join(os.path.dirname(__file__), "CMakeLists.header.cmake")).read()
    expansions = platform_expansions(header)
    variables = set(PLATFORM_SOURCES.values())
    held = {v: {f for holds in expansions.values() for f in holds[v]} for v in variables}
    maybe_empty = {v for v in variables if any(not holds[v] for holds in expansions.values())}

    # Lines, and the test executables (planned first, written once the units
    # they share are known).
    body = []
    for d in TEST_DIRS:
        for script in sorted(os.listdir(os.path.join(REPO, d))):
            if not script.endswith("_test.sh"):
                continue
            path = os.path.join(d, script)
            cmds, runs = capture(path)
            objects_by_out = {}
            links = []
            for argv, stdin in cmds:
                r = parse(argv)
                if not r["out"] or r["out"] == "/dev/null":
                    continue
                if stdin is not None:
                    r["stdin"] = stdin
                if r["compile_only"]:
                    objects_by_out[r["out"]] = r
                else:
                    links.append(r)
            if not links:
                body.append(f"# {path}: no executable found, not part of the CMake suite")
                continue
            body.append(f"\n# ---- {path}")
            for link in links:
                name = os.path.basename(link["out"])
                objs = {}
                for n, o in enumerate(link["objects"]):
                    if o not in objects_by_out:
                        continue
                    ob = dict(objects_by_out[o])
                    oname = f"{name}_obj{n}"
                    if ob.get("stdin") is not None:
                        gen = f"${{CMAKE_CURRENT_BINARY_DIR}}/{oname}.cpp"
                        content = ob["stdin"].replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n")
                        body.append(f'file(WRITE "{gen}" "{content}")')
                        ob["generated"] = gen
                    objs[oname] = ob
                if name.split("_scalar")[0] in SCRIPT_ONLY:
                    if not name.endswith("_scalar"):
                        body += emit_script_test(name, d)
                    continue
                body.append(plan_target(name, link, objs, d, runs.get(name, []), held))

    targets = [b for b in body if isinstance(b, dict)]
    libraries, library_of = share_units(targets, maybe_empty)
    check_platforms(targets, libraries, library_of, expansions)
    lines = []
    if libraries:
        lines += ["",
                  "# ---- Sources that several tests compile with the same flags: each is",
                  "# compiled once, in an object library that those tests link."]
        for lib in libraries:
            lines += emit_library(lib)
    for b in body:
        lines += emit_target(b, library_of) if isinstance(b, dict) else [b]
    body = lines

    FOOTER = """
# Sanitizer runtime options for every test (see the header).
if(SOLOUD_TEST_ENV)
  get_property(_soloud_tests DIRECTORY PROPERTY TESTS)
  set_tests_properties(${_soloud_tests} PROPERTIES ENVIRONMENT "${SOLOUD_TEST_ENV}")
endif()

# The time limit of every test with a sanitizer (see the header).
if(SOLOUD_TEST_TIMEOUT)
  get_property(_soloud_tests DIRECTORY PROPERTY TESTS)
  set_tests_properties(${_soloud_tests} PROPERTIES TIMEOUT "${SOLOUD_TEST_TIMEOUT}")
endif()
"""
    with open(os.path.join(REPO, "test", "CMakeLists.txt"), "w") as f:
        f.write(header)
        f.write("\n# ==== Generated by test/support/gen_cmake.py, do not edit below ====\n")
        f.write("\n".join(body) + "\n")
        f.write(FOOTER)
    print("wrote test/CMakeLists.txt")


if __name__ == "__main__":
    sys.exit(main())
