"""Debug mode end-to-end test: drives the REAL built misrc_gui binary through
--debug and --debug-log <file>, on paths that end before a window opens
(--version), in an isolated HOME.

Covers what the unit test (gui_debug_test.c) cannot see from the outside:
- --debug is a GUI flag wherever it stands: it must not route the launch
  into the capture CLI, and --version still prints only the version on stdout;
- the debug header is the first thing printed;
- --debug with both streams redirected to one file (a shell's
  "> log.txt 2>&1") writes there: on Windows the debug console must not
  take the output away from a file or a pipe;
- --debug-log sends stdout and stderr to the file, and nothing to the
  streams the program was started with;
- a relative log name ends up under the working folder (POSIX);
- a new run starts the file empty, a restarted instance continues it;
- started with no stdout and no stderr at all (a Windows shortcut; closed
  descriptors on POSIX) the log file still gets everything;
- with capture options the launch still becomes the capture CLI, which
  never sees the two flags, on the terminal and with a log file;
- --debug-log without a file name fails with a clear message;
- a log file that cannot be opened keeps the program running, with the
  reason and the debug output on stderr."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

GUI = str(Path(sys.argv[1]).resolve())
HEADER = "[DEBUG] MISRC GUI "
failures = []


def check(cond, what):
    if not cond:
        failures.append(what)
        print(f"FAIL: {what}")


def run(args, cwd, extra_env=None):
    env = dict(os.environ)
    for name in ("MISRC_GUI_DEBUG", "MISRC_DEBUG", "MISRC_GUI_ELEVATED", "MISRC_GL_RESCUE_ACTIVE"):
        env.pop(name, None)
    env["HOME"] = str(cwd)
    env["XDG_CONFIG_HOME"] = str(Path(cwd) / "config")
    env.pop("DISPLAY", None)
    env.pop("WAYLAND_DISPLAY", None)
    if extra_env:
        env.update(extra_env)
    res = subprocess.run([GUI] + args, cwd=str(cwd), env=env, capture_output=True, timeout=60)
    return res.returncode, res.stdout.decode("utf-8", "replace"), res.stderr.decode("utf-8", "replace")


def lines_of(text):
    return [line.rstrip("\r") for line in text.splitlines()]


def option_complaints(lines):
    """The lines in which the capture CLI's getopt says it does not know an
    option: glibc "unrecognized option '--x'", macOS "unrecognized option
    `--x'", MinGW "unknown option -- x". [DEBUG] lines are the GUI's own."""
    words = ("unrecognized option", "unknown option", "invalid option", "illegal option")
    return [line for line in lines if not line.startswith("[DEBUG]") and any(w in line for w in words)]


def names_file(lines, path):
    """True when the header's "log file:" line shows this file. The spelling
    can differ from ours (a symlinked temp folder, a converted path)."""
    prefix = "[DEBUG] log file: "
    for line in lines:
        if not line.startswith(prefix):
            continue
        shown = line[len(prefix):]
        if shown == str(path):
            return True
        try:
            if os.path.samefile(shown, path):
                return True
        except OSError:
            pass
    return False


def main():
    with tempfile.TemporaryDirectory(prefix="misrc_debug_cli_") as tmp:
        tmp = Path(tmp).resolve()

        rc, out, err = run(["--version"], tmp)
        version = out.strip()
        check(rc == 0 and version and "\n" not in version, f"--version prints the version (rc {rc}, {out!r})")
        check("[DEBUG]" not in out + err, "no debug output without the flag")
        print(f"version: {version}")

        # --debug, before and after another flag: same result, stdout untouched.
        for args in (["--debug", "--version"], ["--version", "--debug"]):
            rc, out, err = run(args, tmp)
            check(rc == 0 and out.strip() == version, f"{args}: stdout is the version alone (rc {rc}, {out!r})")
            err_lines = lines_of(err)
            check(bool(err_lines) and err_lines[0] == f"{HEADER}{version} debug log",
                  f"{args}: the header is the first line on stderr ({err_lines[:1]!r})")
            check(any(l.startswith("[DEBUG] started ") and " UTC on " in l for l in err_lines),
                  f"{args}: the header names the time and the system")
            check(any(l.startswith("[DEBUG] command: ") and "--debug" in l for l in err_lines),
                  f"{args}: the header shows the command line")
            check(not option_complaints(err_lines), f"{args}: --debug stays out of the capture CLI")

        # --debug with both streams sent to one file, as a shell does for
        # "> log.txt 2>&1" (the runs above used pipes).
        shell_log = tmp / "shell.log"
        env = dict(os.environ)
        for name in ("MISRC_GUI_DEBUG", "MISRC_DEBUG", "MISRC_GUI_ELEVATED", "MISRC_GL_RESCUE_ACTIVE", "DISPLAY"):
            env.pop(name, None)
        env["HOME"] = str(tmp)
        with open(shell_log, "wb") as sink:
            res = subprocess.run([GUI, "--debug", "--version"], cwd=str(tmp), env=env, stdin=subprocess.DEVNULL,
                                 stdout=sink, stderr=subprocess.STDOUT, timeout=60)
        text = lines_of(shell_log.read_text(encoding="utf-8", errors="replace"))
        check(res.returncode == 0 and bool(text) and text[0] == f"{HEADER}{version} debug log" and version in text,
              f"--debug redirected to a file: the header and the version are in it ({text[:2]!r})")

        # --debug-log: everything in the file, nothing on the streams.
        log = tmp / "run.log"
        log.write_text("old run\n", encoding="utf-8")
        rc, out, err = run(["--debug-log", str(log), "--version"], tmp)
        text = lines_of(log.read_text(encoding="utf-8", errors="replace"))
        check(rc == 0, f"--debug-log --version exits 0 (rc {rc})")
        check(out == "" and err == "", f"--debug-log leaves stdout and stderr empty ({out!r}, {err!r})")
        check("old run" not in text, "a new run starts the log file empty")
        check(bool(text) and text[0] == f"{HEADER}{version} debug log", f"log: header first ({text[:1]!r})")
        check(names_file(text, log), "log: names itself")
        check(version in text, "log: the version line (stdout) is in the file")
        named_at = [i for i, l in enumerate(text) if l.startswith("[DEBUG] log file: ")]
        check(version in text and bool(named_at) and text.index(version) > named_at[0],
              "log: the header comes before the program's own output")
        print("---- run.log ----")
        print("\n".join(text))
        print("----")

        # A restarted instance (the Linux software-rendering retry is the
        # marker that works on every system) continues the same file.
        rc, out, err = run(["--debug-log", str(log), "--version"], tmp, {"MISRC_GL_RESCUE_ACTIVE": "1"})
        text = lines_of(log.read_text(encoding="utf-8", errors="replace"))
        headers = [l for l in text if l.startswith(HEADER)]
        check(rc == 0 and len(headers) == 2 and headers[0] == f"{HEADER}{version} debug log" and
              headers[1] == f"{HEADER}{version} debug log, continued (the program restarted itself)",
              f"a restarted instance continues the log ({headers!r})")
        check(text.count(version) == 2, "both runs' output is in the file")

        # Started with no stdout and no stderr at all: the log file still
        # gets everything.
        bare_log = tmp / "bare.log"
        if os.name == "nt":
            # The way a shortcut starts it: no console, no standard handles.
            res = subprocess.run([GUI, "--debug-log", str(bare_log), "--version"], cwd=str(tmp), env=env,
                                 creationflags=getattr(subprocess, "DETACHED_PROCESS", 0x00000008), timeout=60)
        else:
            # Both descriptors closed, as some launchers leave them: the
            # log's own descriptor is then 1 itself.
            res = subprocess.run(["/bin/sh", "-c", 'exec "$0" "$@" >&- 2>&-', GUI, "--debug-log", str(bare_log),
                                  "--version"], cwd=str(tmp), env=env, stdin=subprocess.DEVNULL, timeout=60)
        text = lines_of(bare_log.read_text(encoding="utf-8", errors="replace")) if bare_log.is_file() else []
        check(res.returncode == 0 and bool(text) and text[0] == f"{HEADER}{version} debug log" and version in text,
              f"--debug-log without stdout and stderr: the header and the version are in the file "
              f"(rc {res.returncode}, {text[:2]!r})")

        # A relative name is taken from the working folder.
        rc, out, err = run(["--debug-log", "relative.log", "--version"], tmp)
        rel = tmp / "relative.log"
        check(rc == 0 and rel.is_file(), "a relative log name is created in the working folder")
        if rel.is_file() and os.name != "nt":
            rel_lines = lines_of(rel.read_text(encoding="utf-8", errors="replace"))
            check(names_file(rel_lines, rel) and "[DEBUG] log file: relative.log" not in rel_lines,
                  "and the header shows its full path")

        # Capture options: the capture CLI runs, in debug mode, and is not
        # handed --debug (it would stop on an option it does not know). Only
        # its own lines count: the header's command line names every argument.
        # On Windows the CLI used to read the process command line again and
        # met --debug there.
        rc, out, err = run(["--debug", "--no-such-capture-option"], tmp)
        complaints = option_complaints(lines_of(err))
        check(HEADER in err, "capture CLI launch: the debug header is printed")
        check(len(complaints) == 1 and "no-such-capture-option" in complaints[0],
              f"capture CLI launch: its one complaint is its own unknown option, not --debug ({complaints!r})")

        # The same with a log file: the CLI's output is in the file, and it
        # was handed neither --debug-log nor the file name.
        cli_log = tmp / "cli.log"
        rc, out, err = run(["--debug-log", str(cli_log), "--no-such-capture-option"], tmp)
        text = lines_of(cli_log.read_text(encoding="utf-8", errors="replace")) if cli_log.is_file() else []
        complaints = option_complaints(text)
        check(out == "" and err == "",
              f"capture CLI launch with --debug-log: nothing on the streams ({out[-200:]!r}, {err[-200:]!r})")
        check(bool(text) and text[0] == f"{HEADER}{version} debug log", f"and the header is first in the file ({text[:1]!r})")
        check(len(complaints) == 1 and "no-such-capture-option" in complaints[0],
              f"and the CLI's one complaint is its own unknown option ({complaints!r})")

        # No file name: a clear error, not a file called after the next flag.
        for args in (["--debug-log"], ["--debug-log", "--version"]):
            rc, out, err = run(args, tmp)
            check(rc == 1 and "--debug-log requires a <file> value" in err,
                  f"{args}: exits 1 with the reason (rc {rc}, {err[-200:]!r})")
        check(not (tmp / "--version").exists(), "no file named after a flag")

        # A file that cannot be opened: the reason, then the run goes on.
        bad = tmp / "no_such_folder" / "run.log"
        rc, out, err = run(["--debug-log", str(bad), "--version"], tmp)
        check(rc == 0 and out.strip() == version, f"an unusable log file does not stop the program (rc {rc})")
        check("misrc_gui: --debug-log: cannot open" in err and "the debug output stays here" in err,
              f"and says why ({err[:300]!r})")
        check(HEADER in err, "and the debug output goes to stderr instead")

    if failures:
        print(f"debug_cli_test: {len(failures)} FAILED")
        return 1
    print("debug_cli_test: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
