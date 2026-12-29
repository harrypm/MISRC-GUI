#!/usr/bin/env python3
"""Finish a MISRC GUI release whose GitHub "Build and release binary" run got no GitHub runner
for some jobs, using a Mac of the project's own and the local CI.

Why: GitHub's hosted Macs can run out of capacity. A job then ends with "The job was not
acquired by Runner of type hosted even after multiple attempts", no step runs, and "Publish
release assets" is skipped, so the tag gets no release. Most often it is "macOS APP build
(universal)": the job that joins the arm64 and x86_64 apps GitHub has just built into the dmg.

For one release tag it:
 1. takes the newest build.yml run (tag push or dispatch) for the tag's commit and checks it: it
    must be finished, and no job may have failed in a step. A job that never got a runner is
    the only kind of failure this script stands in for; a build or test failure stops it.
 2. downloads the run's artifacts into release-assets/<artifact>/, as the release job does;
 3. stands in for the jobs that got no runner:
    - macOS APP build (universal): runs that job's "Merge universal app and package DMG" step,
      as it is at the tag, on a Mac (--mac user@host over ssh, or by hand with the bundle this
      script writes, then --dmg <file>) with the two stage artifacts;
    - any other build job: its artifact from a local CI run (Forgejo MISRC-GUI-ci) of the same
      commit in which that job succeeded. The release job's own check refuses dev-named
      files, so only a local run built from the tag ref qualifies;
 4. runs the release job's steps as they are at the tag: "Assert release assets are tag-named",
    "Build release summary" (plus one line naming what was done locally), creates the release
    with the step's title, files and GitHub's generated notes after the summary, as softprops
    does, runs "Verify release download links", and checks GitHub's sha256 of every file.

  release-fallback.py v1.3.2 --dry-run                steps 1-4 without changing GitHub
  release-fallback.py v1.3.2 --mac harry@192.168.8.107
  release-fallback.py v1.3.2                          no Mac reachable: writes the Mac bundle and
  release-fallback.py v1.3.2 --reuse --dmg FILE        says how to run it; then this
  release-fallback.py --watch --mac HOST              every failed tag run of the last 14 days
                                                      (decode-station: misrc-release-fallback.timer)
  release-fallback.py v1.3.2 --dry-run --force --mac HOST   the whole path on a complete release

Needs gh (logged in, push rights), git, bash, a clone of the repository (--src) and a Forgejo
token file. A release that already exists keeps its notes; only missing files are added.
"""
import argparse
import calendar
import fcntl
import glob
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.request

WORKFLOW = "build.yml"
TAG_RE = re.compile(r"v\d+\.\d+\.\d+")
# artifact -> the build.yml job that makes it
JOBS = {
    "linux-zip-x86_64": "Linux AppImage build (x86_64)",
    "linux-zip-arm64": "Linux AppImage build (arm64)",
    "windows-exe": "Windows EXE build (x86_64)",
    "windows-exe-arm64": "Windows EXE build (arm64)",
    "android-apk-arm64": "Android APK build (arm64-v8a)",
    "macos-app-stage-x86_64": "macOS APP build (x86_64)",
    "macos-app-stage-arm64": "macOS APP build (arm64)",
    "macos-app": "macOS APP build (universal)",
}
UNIVERSAL = "macos-app"
# the files a complete release has (the release job's Downloads table)
EXPECTED = ["Windows_MISRC_GUI_{tag}_x86.zip", "Windows_MISRC_GUI_{tag}_arm64.zip",
            "macOS_MISRC_GUI_{tag}_universal.dmg", "Linux_MISRC_GUI_{tag}_x86.zip",
            "Linux_MISRC_GUI_{tag}_arm64.zip", "Android_MISRC_GUI_{tag}_arm64.apk"]
STAGES = ("macos-app-stage-arm64", "macos-app-stage-x86_64")
PUBLIC = {
    "linux-zip-x86_64": "Linux x86_64", "linux-zip-arm64": "Linux arm64",
    "windows-exe": "Windows x86_64", "windows-exe-arm64": "Windows arm64",
    "android-apk-arm64": "Android", "macos-app-stage-x86_64": "macOS x86_64 app",
    "macos-app-stage-arm64": "macOS arm64 app",
}


class Stop(Exception):
    """The release does not qualify (or is already complete): nothing was changed."""


class NeedMac(Exception):
    """The dmg has to be made on a Mac first."""


def log(msg):
    print(time.strftime("%H:%M:%S"), msg, flush=True)


def run(cmd, **kw):
    if "input" not in kw:
        kw.setdefault("stdin", subprocess.DEVNULL)  # ssh would otherwise read the caller's stdin
    kw.setdefault("check", True)
    kw.setdefault("text", True)
    kw.setdefault("capture_output", True)
    try:
        return subprocess.run(cmd, **kw)
    except subprocess.CalledProcessError as e:
        out = ((e.stdout or "") + (e.stderr or "")).strip()
        raise RuntimeError(f"{' '.join(cmd[:4])}... failed ({e.returncode}):\n{out[-3000:]}")


def gh_json(args):
    return json.loads(run(["gh"] + args).stdout or "null")


def gh_api(path):
    return gh_json(["api", path])


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


# ---- the workflow file, as it is at the tag ----

def job_lines(yml, job):
    lines = yml.split("\n")
    try:
        start = next(i for i, l in enumerate(lines) if l.rstrip() == f"  {job}:")
    except StopIteration:
        raise Stop(f"{WORKFLOW} at the tag has no job {job!r}")
    end = next((i for i in range(start + 1, len(lines)) if re.match(r"^  [A-Za-z0-9_-]+:\s*$", lines[i])), len(lines))
    return lines[start:end]


def step_lines(block, name):
    for i, l in enumerate(block):
        m = re.match(r"^(\s*)- name:\s*(.+?)\s*$", l)
        if m and m.group(2).strip("'\"") == name:
            ind = len(m.group(1))
            j = i + 1
            while j < len(block):
                t = block[j]
                if t.strip() and (len(t) - len(t.lstrip()) < ind or re.match(r"^\s{%d}- " % ind, t)):
                    break
                j += 1
            return block[i:j]
    raise Stop(f"{WORKFLOW} at the tag has no step {name!r}")


def block_value(lines, key):
    """The text of `key: |` (dedented) or `key: value` in a step."""
    for i, l in enumerate(lines):
        m = re.match(r"^(\s*)(?:- )?%s:\s*(.*?)\s*$" % re.escape(key), l)
        if not m:
            continue
        if m.group(2) not in ("|", "|-", ">"):
            return m.group(2)
        k = len(m.group(1))
        body = []
        for t in lines[i + 1:]:
            if t.strip() and len(t) - len(t.lstrip()) <= k:
                break
            body.append(t)
        while body and not body[-1].strip():
            body.pop()
        ind = min(len(t) - len(t.lstrip()) for t in body if t.strip())
        return "\n".join(t[ind:] for t in body) + "\n"
    raise Stop(f"step has no {key}:")


def expand(text, tag):
    text = re.sub(r"\$\{\{\s*(steps\.tag\.outputs\.tag|github\.event\.inputs\.release_tag)\s*\}\}", tag, text)
    if "${{" in text:
        raise Stop(f"unexpected expression in the workflow step: {re.search(r'[$][{][{][^}]*[}][}]', text).group(0)}")
    return text


def step_script(yml, job, step, tag):
    return expand(block_value(step_lines(job_lines(yml, job), step), "run"), tag)


def run_step(script, cwd, env_extra=None, label=""):
    """Run a workflow step's script as GitHub does (bash --noprofile --norc -eo pipefail)."""
    path = os.path.join(cwd, ".step.sh")
    with open(path, "w", newline="\n") as f:
        f.write(script)
    env = dict(os.environ, **(env_extra or {}))
    try:
        r = run(["bash", "--noprofile", "--norc", "-eo", "pipefail", path], cwd=cwd, env=env)
    finally:
        os.remove(path)
    log(f"step ok: {label}")
    return r.stdout


# ---- GitHub run ----

def tag_commit(repo, tag):
    ref = gh_api(f"repos/{repo}/git/ref/tags/{tag}")["object"]
    while ref["type"] == "tag":
        ref = gh_api(f"repos/{repo}/git/tags/{ref['sha']}")["object"]
    return ref["sha"]


def release_run(repo, sha, tag):
    runs = gh_json(["run", "list", "-R", repo, "--workflow", WORKFLOW, "--commit", sha, "--limit", "30",
                    "--json", "databaseId,status,conclusion,event,createdAt,attempt,headBranch"])
    runs = [r for r in runs if r["event"] == "workflow_dispatch" or (r["event"] == "push" and r["headBranch"] == tag)]
    if not runs:
        raise Stop(f"{tag}: no {WORKFLOW} tag or dispatch run for {sha[:7]}")
    return max(runs, key=lambda r: r["createdAt"])


def check_jobs(repo, run_id):
    jobs = gh_api(f"repos/{repo}/actions/runs/{run_id}/jobs?per_page=100")["jobs"]
    no_runner, problems = [], []
    for j in jobs:
        steps = j.get("steps") or []
        failed = [s["name"] for s in steps if s.get("conclusion") == "failure"]
        if failed:
            problems.append(f"{j['name']}: failed in step(s) {', '.join(failed)}")
        elif j.get("conclusion") in ("cancelled", "failure"):
            if not steps and not j.get("runner_name"):
                no_runner.append(j["name"])
            else:
                problems.append(f"{j['name']}: {j['conclusion']} while running")
    if problems:
        raise Stop("the run has real failures, not only missing runners:\n  " + "\n  ".join(problems))
    return no_runner


# ---- local CI ----

class Forgejo:
    def __init__(self, url, repo, token_file):
        self.url, self.repo = url.rstrip("/"), repo
        with open(os.path.expanduser(token_file)) as f:
            self.hdr = {"Authorization": "token " + f.read().strip()}

    def get(self, path):
        req = urllib.request.Request(f"{self.url}/api/v1/repos/{self.repo}{path}", headers=self.hdr)
        with urllib.request.urlopen(req, timeout=60) as r:
            return json.load(r)

    def runs_for(self, sha):
        data = self.get("/actions/runs?limit=50")
        runs = data.get("workflow_runs", data) if isinstance(data, dict) else data
        return sorted((r for r in runs if r.get("commit_sha") == sha), key=lambda r: r["id"], reverse=True)

    def jobs(self, run_id):
        data = self.get(f"/actions/runs/{run_id}/jobs")
        return data.get("jobs", data) if isinstance(data, dict) else data

    def artifacts(self, run_id):
        data = self.get(f"/actions/runs/{run_id}/artifacts")
        return data.get("artifacts", data) if isinstance(data, dict) else data

    def download(self, artifact, dest_dir):
        import zipfile
        os.makedirs(dest_dir, exist_ok=True)
        url = f"{self.url}/api/v1/repos/{self.repo}/actions/artifacts/{artifact['id']}/zip"
        zpath = os.path.join(dest_dir, ".artifact.zip")
        with urllib.request.urlopen(urllib.request.Request(url, headers=self.hdr), timeout=1800) as r, open(zpath, "wb") as f:
            shutil.copyfileobj(r, f, 1 << 20)
        with zipfile.ZipFile(zpath) as z:
            z.extractall(dest_dir)
        os.remove(zpath)


def from_local_ci(fj, sha, tag, needed, assets):
    """Download each needed artifact from a local CI run of the same commit whose job succeeded and
    whose files are tag-named. Returns {artifact: run number}."""
    got = {}
    for r in fj.runs_for(sha):
        jobs = {j["name"]: j.get("status") for j in fj.jobs(r["id"])}
        arts = {a["name"]: a for a in fj.artifacts(r["id"]) if not a.get("expired")}
        for art in [a for a in needed if a not in got]:
            if art not in arts or jobs.get(JOBS[art]) != "success":
                continue
            dest = os.path.join(assets, art)
            shutil.rmtree(dest, ignore_errors=True)
            log(f"download local CI artifact {art} (run #{r['index_in_repo']}, {arts[art].get('size_in_bytes', 0) / 1e6:.0f} MB)")
            fj.download(arts[art], dest)
            names = [f for _, _, fs in os.walk(dest) for f in fs if "_MISRC_GUI_" in f]
            if art not in STAGES and (not names or any(tag not in n for n in names)):
                log(f"  run #{r['index_in_repo']} {art}: not tag-named ({', '.join(names[:2]) or 'no package'}): "
                    f"local CI runs on a branch build dev-named packages")
                shutil.rmtree(dest)
                continue
            got[art] = r["index_in_repo"]
    missing = [a for a in needed if a not in got]
    if missing:
        raise Stop(f"{tag}: no local CI run of {sha[:7]} built from the tag has "
                   + ", ".join(f"{a} ({JOBS[a]})" for a in missing))
    return got


# ---- the dmg, on a Mac ----

RUN_SH = """#!/bin/bash
# Runs build.yml's "Merge universal app and package DMG" step (merge.sh, as it is at the tag) the
# way GitHub's universal job does: in the source tree, with the two stage artifacts in it.
set -eo pipefail
cd "$(dirname "$0")"
rm -rf tmp src/stage-arm64 src/stage-x86_64 src/dist src/dmg-stage src/macOS_MISRC_GUI_*_universal.dmg
mkdir -p tmp
cp -R stage-arm64 stage-x86_64 src/
cd src
GITHUB_OUTPUT="$PWD/../github-output.txt" RUNNER_TEMP="$PWD/../tmp" bash --noprofile --norc -eo pipefail ../merge.sh
ls -1 "$PWD"/macOS_MISRC_GUI_*_universal.dmg | tail -1
"""


def mac_bundle(work, src, assets, merge_script):
    mac = os.path.join(work, "mac")
    shutil.rmtree(mac, ignore_errors=True)
    os.makedirs(os.path.join(mac, "src"))
    for stage, d in zip(STAGES, ("stage-arm64", "stage-x86_64")):
        shutil.copytree(os.path.join(assets, stage), os.path.join(mac, d))
    archive = run(["git", "-C", src, "archive", "--format=tar", "HEAD"], text=False).stdout
    tar_path = os.path.join(work, "src.tar")
    with open(tar_path, "wb") as f:
        f.write(archive)
    with tarfile.open(tar_path) as t:
        t.extractall(os.path.join(mac, "src"))
    os.remove(tar_path)
    for name, text in (("merge.sh", merge_script), ("run.sh", RUN_SH)):
        with open(os.path.join(mac, name), "w", newline="\n") as f:
            f.write(text)
    bundle = os.path.join(work, "mac-bundle.tgz")
    with tarfile.open(bundle, "w:gz") as t:
        t.add(mac, arcname="misrc-mac-bundle")
    shutil.rmtree(mac)
    return bundle


def dmg_on_mac(host, bundle, tag, dest_dir):
    rdir = f".cache/misrc-release-fallback/{tag}"
    ssh = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=15", host]
    run(ssh + [f"rm -rf {rdir} && mkdir -p {rdir}"])
    with open(bundle, "rb") as f:
        run(ssh + [f"tar -xzf - -C {rdir}"], stdin=f, text=False)
    log(f"merging on {host} (the tag's 'Merge universal app and package DMG' step)")
    out = run(ssh + [f"bash {rdir}/misrc-mac-bundle/run.sh"], timeout=3600).stdout
    remote = out.strip().splitlines()[-1]
    os.makedirs(dest_dir, exist_ok=True)
    local = os.path.join(dest_dir, os.path.basename(remote))
    run(["scp", "-q", "-o", "BatchMode=yes", f"{host}:{remote}", local])
    run(ssh + [f"rm -rf {rdir}"])
    return local


# ---- one tag ----

def finish(args, tag, fj):
    repo = args.repo
    if not TAG_RE.fullmatch(tag):
        raise Stop(f"{tag}: not a release tag")
    rel = None
    try:
        rel = gh_json(["release", "view", tag, "-R", repo, "--json", "tagName,isDraft,assets,url"])
    except RuntimeError as e:
        if "not found" not in str(e).lower():
            raise
    if rel is not None and not args.force:
        names = {a["name"] for a in rel["assets"]}
        if all(n.format(tag=tag) in names for n in EXPECTED):
            raise Stop(f"{tag}: the release already has every file")
    sha = tag_commit(repo, tag)
    gh_run = release_run(repo, sha, tag)
    if gh_run["status"] != "completed":
        raise Stop(f"{tag}: run {gh_run['databaseId']} is still {gh_run['status']}")
    if gh_run["conclusion"] == "success":
        raise Stop(f"{tag}: run {gh_run['databaseId']} succeeded; its release job publishes")
    no_runner = check_jobs(repo, gh_run["databaseId"])
    log(f"{tag} ({sha[:7]}): GitHub run {gh_run['databaseId']} attempt {gh_run['attempt']} {gh_run['conclusion']}; "
        f"no runner for: {', '.join(no_runner) or '-'}")
    if not no_runner:
        raise Stop(f"{tag}: no job of run {gh_run['databaseId']} lacked a runner")

    work = os.path.join(os.path.expanduser(args.workdir), tag)
    if not args.reuse:
        shutil.rmtree(work, ignore_errors=True)
    assets = os.path.join(work, "release-assets")
    os.makedirs(assets, exist_ok=True)
    src = os.path.join(work, "src")
    repo_dir = os.path.expanduser(args.src)
    run(["git", "-C", repo_dir, "fetch", "-q", "origin", "--tags"])
    if os.path.isdir(src):
        run(["git", "-C", repo_dir, "worktree", "remove", "--force", src], check=False)
        shutil.rmtree(src, ignore_errors=True)
    run(["git", "-C", repo_dir, "worktree", "prune"])
    run(["git", "-C", repo_dir, "worktree", "add", "-q", "--detach", src, sha])
    try:
        _finish(args, tag, fj, rel, sha, gh_run, no_runner, work, assets, src)
    finally:
        run(["git", "-C", repo_dir, "worktree", "remove", "--force", src], check=False)


def _finish(args, tag, fj, rel, sha, gh_run, no_runner, work, assets, src):
    repo = args.repo
    yml = open(os.path.join(src, ".github", "workflows", WORKFLOW), encoding="utf-8").read()

    # 2. the run's artifacts
    gh_arts = {a["name"]: a for a in gh_api(f"repos/{repo}/actions/runs/{gh_run['databaseId']}/artifacts?per_page=100")["artifacts"]
               if not a["expired"] and a["name"] in JOBS}
    for name in sorted(gh_arts):
        dest = os.path.join(assets, name)
        if args.reuse and os.path.isdir(dest) and any(os.scandir(dest)):
            log(f"GitHub artifact {name}: already downloaded (--reuse)")
            continue
        shutil.rmtree(dest, ignore_errors=True)
        log(f"download GitHub artifact {name} ({gh_arts[name]['size_in_bytes'] / 1e6:.0f} MB)")
        run(["gh", "run", "download", str(gh_run["databaseId"]), "-R", repo, "-n", name, "-D", dest])

    # 3. stand-ins
    have = lambda a: os.path.isdir(os.path.join(assets, a)) and any(os.scandir(os.path.join(assets, a)))
    unknown = [j for j in no_runner if j not in JOBS.values()]
    if unknown:
        raise Stop(f"{tag}: no stand-in for job(s) {', '.join(unknown)}")
    need_local = [a for a in JOBS if a != UNIVERSAL and not have(a)]
    local = from_local_ci(fj, sha, tag, need_local, assets) if need_local else {}
    merged_on_mac = None
    if not have(UNIVERSAL):
        for stage in STAGES:
            v = open(glob.glob(os.path.join(assets, stage, "**", "BUILD_VERSION.txt"), recursive=True)[0]).read().strip()
            if v != tag:
                raise Stop(f"{tag}: {stage} is version {v!r}")
        dmg_dir = os.path.join(assets, UNIVERSAL)
        if args.dmg:
            if os.path.basename(args.dmg) != f"macOS_MISRC_GUI_{tag}_universal.dmg":
                raise Stop(f"{tag}: --dmg {os.path.basename(args.dmg)} is not macOS_MISRC_GUI_{tag}_universal.dmg")
            os.makedirs(dmg_dir, exist_ok=True)
            shutil.copy2(args.dmg, dmg_dir)
            merged_on_mac = "by hand (--dmg)"
        else:
            merge = step_script(yml, "macos-app-universal", "Merge universal app and package DMG", tag)
            bundle = mac_bundle(work, src, assets, merge)
            if not args.mac:
                raise NeedMac(
                    f"{tag}: the dmg needs a Mac. Bundle: {bundle}\n"
                    f"  on a Mac: mkdir -p ~/misrc-fallback && tar -xzf mac-bundle.tgz -C ~/misrc-fallback && "
                    f"bash ~/misrc-fallback/misrc-mac-bundle/run.sh\n"
                    f"  then here: {os.path.basename(sys.argv[0])} {tag} --reuse --dmg <the dmg it printed>")
            dmg = dmg_on_mac(args.mac, bundle, tag, dmg_dir)
            merged_on_mac = args.mac
        log(f"dmg: {os.listdir(dmg_dir)}")

    # 4. the release job's steps, as at the tag
    run_step(step_script(yml, "release", "Assert release assets are tag-named (no dev leak)", tag), work,
             label="Assert release assets are tag-named")
    out_file = os.path.join(work, "github-output.txt")
    open(out_file, "w").close()
    run_step(step_script(yml, "release", "Build release summary", tag), src, {"GITHUB_OUTPUT": out_file},
             label="Build release summary")
    m = re.search(r"^body<<(\S+)\n(.*?)\n\1$", open(out_file, encoding="utf-8").read(), re.S | re.M)
    if not m:
        raise Stop(f"{tag}: the summary step wrote no body")
    body = m.group(2).rstrip("\n")
    lines = []
    if merged_on_mac:
        lines.append("The macOS dmg was joined, signed and tested on one of the project's own Macs from the arm64 "
                     "and x86_64 apps GitHub built in this run, because GitHub had no Mac free for that last step.")
    if local:
        lines.append(f"The {', '.join(PUBLIC.get(a, a) for a in local)} build(s) came from the project's own CI "
                     f"(local run(s) #{', #'.join(str(n) for n in sorted(set(local.values())))}) of the same commit, "
                     f"because GitHub had no runner for them.")
    if lines:
        body += "\n\n" + "\n\n".join(lines)
    notes = os.path.join(work, "notes.md")
    with open(notes, "w", newline="\n") as f:
        f.write(body + "\n")

    create = step_lines(job_lines(yml, "release"), "Create GitHub release")
    create = create[next(i for i, l in enumerate(create) if l.strip() == "with:") + 1:]
    title = expand(block_value(create, "name"), tag)
    patterns = [p.strip() for p in expand(block_value(create, "files"), tag).splitlines() if p.strip()]
    files = []
    for p in patterns:
        hits = sorted(glob.glob(os.path.join(work, p), recursive=True))
        if not hits:
            raise Stop(f"{tag}: no file for {p}")
        files += hits
    log(f"title: {title}")
    for f in files:
        log(f"  {os.path.relpath(f, work)}  {os.path.getsize(f) / 1e6:.1f} MB")
    if args.dry_run:
        log(f"dry run: nothing changed on GitHub; notes {notes}")
        return

    if rel is None:
        run(["gh", "release", "create", tag, "-R", repo, "--verify-tag", "--title", title,
             "--notes-file", notes, "--generate-notes"] + files)
        log("release created")
    else:
        run(["gh", "release", "upload", tag, "-R", repo, "--clobber"] + files)
        log("files added to the existing release (its notes are left as they are)")
    run_step(step_script(yml, "release", "Verify release download links (repo manifest)", tag), src,
             label="Verify release download links")
    up = {a["name"]: a for a in gh_json(["release", "view", tag, "-R", repo, "--json", "assets,url"])["assets"]}
    bad = [os.path.basename(f) for f in files
           if (up.get(os.path.basename(f)) or {}).get("digest") not in ("sha256:" + sha256(f),)]
    if bad:
        raise RuntimeError(f"{tag}: uploaded files do not match: {', '.join(bad)}")
    log(f"{tag}: done, {len(files)} files on the release match")
    if not args.keep:
        shutil.rmtree(os.path.join(work, "release-assets"), ignore_errors=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("tag", nargs="?", help="release tag, e.g. v1.3.2")
    ap.add_argument("--repo", default="harrypm/MISRC-GUI")
    ap.add_argument("--src", default="~/MISRC-GUI", help="a clone of the repository (worktrees are made from it)")
    ap.add_argument("--mac", help="user@host of a Mac to merge the universal app on (ssh, BatchMode)")
    ap.add_argument("--dmg", help="the dmg made on a Mac from this script's bundle")
    ap.add_argument("--forgejo-url", default="http://192.168.8.160:3030")
    ap.add_argument("--forgejo-repo", default="harrypm/MISRC-GUI-ci")
    ap.add_argument("--forgejo-token-file", default="~/.config/forgejo-local/claude-token")
    ap.add_argument("--workdir", default="~/.cache/misrc-release-fallback")
    ap.add_argument("--dry-run", action="store_true", help="change nothing on GitHub")
    ap.add_argument("--force", action="store_true",
                    help="with --dry-run: go on although the release has every file (tests the whole path)")
    ap.add_argument("--keep", action="store_true", help="keep the downloaded files")
    ap.add_argument("--reuse", action="store_true", help="use artifacts already downloaded by an earlier run")
    ap.add_argument("--watch", action="store_true", help="every failed tag run of the last --days")
    ap.add_argument("--days", type=int, default=14)
    args = ap.parse_args()
    if bool(args.tag) == args.watch:
        ap.error("give a tag or --watch")
    if args.force and not args.dry_run:
        ap.error("--force only with --dry-run")

    os.makedirs(os.path.expanduser(args.workdir), exist_ok=True)
    lock = open(os.path.join(os.path.expanduser(args.workdir), ".lock"), "w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        log("another release-fallback is running")
        return 0
    fj = Forgejo(args.forgejo_url, args.forgejo_repo, args.forgejo_token_file)

    tags = [args.tag]
    if args.watch:
        since = time.time() - args.days * 86400
        runs = gh_json(["run", "list", "-R", args.repo, "--workflow", WORKFLOW, "--limit", "40",
                        "--json", "headBranch,conclusion,createdAt,event"])
        tags = sorted({r["headBranch"] for r in runs if TAG_RE.fullmatch(r["headBranch"] or "")
                       and r["conclusion"] == "failure"
                       and calendar.timegm(time.strptime(r["createdAt"][:19], "%Y-%m-%dT%H:%M:%S")) >= since})
    rc = 0
    for tag in tags:
        try:
            finish(args, tag, fj)
        except NeedMac as e:
            log(str(e))
            rc = 3
        except Stop as e:
            if not args.watch or not any(s in str(e) for s in ("publishes", "already has every file")):
                log(str(e))
            rc = rc or (0 if args.watch else 2)
        except Exception as e:
            log(f"{tag}: ERROR {e}")
            rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main())
