#!/usr/bin/env python3
"""Every unfinished item in a closed section points at work that is still open.

The run opens a section by its row and stamps and never reads the items of a closed one, so an unfinished item there is
done only if something open owns it. The older guards each see a part: `todo-orphan-check.py` skips sections with a
Deferred stamp, and `stranded_deferrals.py` skips items that name no other file and asks for decisions only once the
whole roadmap is done. On 2026-12-19 the registry's "load the saved settings at boot" was found that way: deferred,
owned by a section nobody had scheduled, while three sections hardened the saving it switches on.

An item (`- [ ]` or `- [/]`) of a closed section is owned when it, or the section's Deferred stamp, names
  - a section that is still open, by file and section sign, or by the sign alone for its own file; or
  - a need no session here can meet: `Needs: bare-metal` (the values of scripts/todo-plan.py), in the item or the section.
The rule is read again at each commit, so closing the owner brings its waiting items up at that moment.

  deferral_owners.py [--root DIR]      the items nobody owns that the baseline does not list; exit 1 when there are any
  deferral_owners.py --staged          the same for what is about to be committed
  deferral_owners.py --list            every item nobody owns, the baseline's too
  deferral_owners.py --shrink          drop from the baseline what is settled; it never adds an entry

todo/deferral-baseline.txt holds the items found without an owner when the check began. It only shrinks. One move is not
growth: an item whose first line was shortened without changing the item -- tail moved into a continuation bullet by the
250-char cap -- keeps its entry under the new key, because `renames` proves the move against HEAD (same file, same
section, new line a space-cut prefix of the old, one old entry per rename) instead of reading it as new debt.
"""
import argparse
import hashlib
import importlib.util
import io
import pathlib
import re
import subprocess
import sys
import tarfile
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
BASELINE = "todo/deferral-baseline.txt"
ITEM = re.compile(r"^(\s*)- \[([ /])\]\s+(.*)")
SIGN = chr(0xA7)
COMMIT = re.compile(r"^\**Commit\b")                      # the section's own last step, not work


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    made = importlib.util.module_from_spec(spec)
    sys.modules[name] = made
    spec.loader.exec_module(made)
    return made


orphans = load("todo_orphan_check", HERE / "todo-orphan-check.py")
stranded = load("stranded_deferrals", HERE / "overnight/stranded_deferrals.py")
triage, fence = stranded.st, orphans._fence()
ADDRESS = re.compile(r"\bD(\d\d) T(\d\d)(?= " + SIGN + ")")     # the plan's own way to name a file
NEEDS = re.compile(r"\bNeeds:\**\s*`?(?:%s)(?![\w-])" % "|".join(load("todo_plan", HERE / "todo-plan.py").NEEDS), re.I)


class File:
    """One roadmap file: which sections are closed, their unfinished items, and what each section says as a whole."""

    def __init__(self, path):
        scan = fence.scan_text(path.read_text(encoding="utf-8"))
        status = orphans._io_statuses(scan.lines, scan.mask)
        stamps = triage.section_stamps(str(path))
        self.closed, self.items, self.note, n, item = {}, [], {}, None, None
        for s, mark in status.items():
            self.closed[s] = triage.classify_section({"status": mark, "n": s}, stamps) == triage.DONE
        for number, (line, masked) in enumerate(zip(scan.lines, scan.mask, strict=True), 1):
            if masked:
                continue
            head = fence.classify_heading(line)
            if head.kind == "ok" or fence.is_h2(line):
                n, item = head.n if head.kind == "ok" else None, None
                continue
            found = ITEM.match(line)
            if found and n is not None:
                item = None if COMMIT.match(found[3]) else [number, n, len(found[1]), found[3]]
                if item:
                    self.items.append(item)
            elif re.match(r"\s*- \[", line) or not line.strip():
                item = None
            elif item and len(line) - len(line.lstrip()) > item[2]:
                item[3] += "\n" + line.strip()
            elif n is not None and re.match(r"(> )?\*\*(Deferred|Needs):", line):
                self.note[n] = self.note.get(n, "") + "\n" + line


def targets(text, path, root, own):
    """The (file, section) pairs TEXT names. A section sign after a file name belongs to that file until another is named."""
    marks = [(m.start(), stranded._resolve_target(m[1], root, path)) for m in stranded._TODO_REF_RE.finditer(text)]
    for m in ADDRESS.finditer(text):
        named = list(root.glob(f"todo/{m[1]}-*/TODO-{m[2]}-*.md"))
        marks.append((m.start(), named[0] if len(named) == 1 else None))
    marks.sort(key=lambda mark: mark[0])
    for m in re.finditer(SIGN + r"\s*(\d+)", text):
        before = [t for at, t in marks if at < m.start()]
        target = before[-1] if before else path
        if target and (target.resolve(), int(m[1])) != (path.resolve(), own):
            yield target.resolve(), int(m[1])


def unowned(root):
    """[(key, file:line, section, text)] of the items nothing open owns."""
    files = {p.resolve(): File(p) for p in stranded._impl_todos(root)}
    out, seen = [], {}
    for path, one in files.items():
        for line, n, _, text in one.items:
            if not one.closed.get(n):
                continue
            # The item and the stamp are read apart: a file the item names is not the one a bare sign in the stamp means.
            said = [text, *one.note.get(n, "").splitlines()]
            if any(NEEDS.search(part) or any(t in files and files[t].closed.get(s) is False for t, s in targets(part, path, root, n))
                   for part in said):
                continue
            rel = path.relative_to(root.resolve()).as_posix()
            first = text.splitlines()[0]
            key = hashlib.sha256(f"{rel}|{n}|{first}".encode()).hexdigest()[:12]
            seen[key] = seen.get(key, 0) + 1               # the same words twice in one section are two items
            out.append((key + (f"-{seen[key]}" if seen[key] > 1 else ""), f"{rel}:{line}", n, first))
    return out


def baseline(text):
    return {row.split()[0] for row in text.splitlines() if row and not row.startswith("#")}


def git(root, *args):
    return subprocess.run(["git", "-C", str(root), *args], capture_output=True, text=True, check=True, timeout=30).stdout


def grown(root, now):
    """Entries the baseline has gained since the last commit. It holds old debt and takes no new one. A commit that cannot
    be read raises: no comparison is no verdict."""
    if not git(root, "ls-tree", "--name-only", "HEAD", "--", BASELINE).strip():
        return set()                                       # the commit that brings the list in
    return now - baseline(git(root, "show", f"HEAD:{BASELINE}"))


def renames(root, found, gained):
    """The gained keys proven to be renames of baselined HEAD entries, not new debt.

    Proof, per key: an entry of HEAD's baseline no other rename has spent, in the same file and section, whose first
    line starts with this tree's first line cut at a space -- exactly what shortening an item's first line leaves
    behind when the tail moves into a continuation bullet. One old entry proves one rename; anything unproven stays
    gained. Runs only when the baseline gained keys, so the common commit pays nothing."""
    if not gained:
        return set()
    old_known = baseline(git(root, "show", f"HEAD:{BASELINE}"))
    archive = subprocess.run(["git", "-C", str(root), "archive", "HEAD", "todo"],
                             capture_output=True, check=True, timeout=60).stdout
    with tempfile.TemporaryDirectory(prefix="deferral-head-") as folder:
        dest = pathlib.Path(folder).resolve()
        with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
            for member in tar.getmembers():
                target = (dest / member.name).resolve()
                if member.isfile() and str(target).startswith(str(dest)):
                    target.parent.mkdir(parents=True, exist_ok=True)
                    target.write_bytes(tar.extractfile(member).read())
        before = unowned(dest)
    by_key = {f[0]: f for f in found}
    spent, proven = set(), set()
    for key in sorted(gained):
        hit = by_key.get(key)
        if hit is None:
            continue
        _, where, n, first = hit
        rel = where.rsplit(":", 1)[0]          # the line number moves when siblings are split; the file does not
        for old_key, old_where, old_n, old_first in before:
            if old_key in spent or old_key not in old_known or (old_where.rsplit(":", 1)[0], old_n) != (rel, n):
                continue
            if old_first.startswith(first + " "):
                spent.add(old_key)
                proven.add(key)
                break
    return proven


def staged(root, folder):
    """The roadmap as it is about to be committed, written under FOLDER."""
    names = git(root, "ls-files", "-z", "--", "todo")
    subprocess.run(["git", "-C", str(root), "checkout-index", "-z", "--stdin", f"--prefix={folder}/"], input=names, text=True,
                   check=True, capture_output=True, timeout=60)
    return pathlib.Path(folder)


def main(argv=None):
    ap = argparse.ArgumentParser(description="unfinished items in closed sections that nothing open owns")
    ap.add_argument("--root", type=pathlib.Path, default=HERE.parent)
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--shrink", action="store_true")
    ap.add_argument("--staged", action="store_true", help="judge the index, as the commit gate does")
    args = ap.parse_args(argv)
    with tempfile.TemporaryDirectory(prefix="deferral-owners-") as folder:
        return judge(args, staged(args.root, folder) if args.staged else args.root)


def judge(args, tree):
    found, path = unowned(tree), tree / BASELINE
    known = baseline(path.read_text(encoding="utf-8")) if path.is_file() else set()
    if args.shrink:
        live = {f[0] for f in found}
        rows = path.read_text(encoding="utf-8").splitlines()
        path.write_text("\n".join(r for r in rows if not r or r.startswith("#") or r.split()[0] in live) + "\n", encoding="utf-8")
        print(f"baseline: {len(known & live)} left of {len(known)}")
        return 0
    shown = found if args.list else [f for f in found if f[0] not in known]
    for key, where, n, text in shown:
        print(f"{key} {where} section {n}: {text[:150]}")
    gained = grown(args.root, known)
    added = gained - renames(args.root, found, gained)
    for key in sorted(added):
        print(f"{key} was added to {BASELINE}, which only shrinks")
    if args.list:
        return 0
    if shown or added:
        print("Each needs an owner that is still open. Done already: tick it. Still wanted: put it in an open section, or a new "
              "one with its Implementation Order row, and name that section in the item. Cannot be done here: `Needs: <value>`.")
    return bool(shown or added)


if __name__ == "__main__":
    sys.exit(main())
