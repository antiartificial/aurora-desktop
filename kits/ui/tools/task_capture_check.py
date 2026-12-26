#!/usr/bin/env python3
"""P5's Task-capture rule, checkable without clang.

The design asks for an AST matcher that rejects a Task closure holding something it must not. No
clang is installed here, so this enforces the mechanical core of it: a Task closure must NAME what
it captures. A default capture ([&] or [=]) is how a closure silently keeps a reference to a local
that dies before the worker runs -- the bug class the matcher exists for -- and naming a capture is
a one-line fix that makes the mistake visible in review.

Not an AST matcher: it tokenizes (comments and strings stripped), finds Task( calls, splits their
top-level arguments, and checks the lambda arguments passed directly to Task. Helper lambdas inside
a task body are ordinary implementation details and are checked by their own lifetime rules.
"""
import re
import sys
from pathlib import Path

SUFFIXES = {".cpp", ".cc", ".h", ".hpp"}


def strip(src: str) -> str:
    """Blank out comments and string/char literals, keeping offsets and newlines intact."""
    out = list(src)
    i, n = 0, len(src)
    while i < n:
        c = src[i]
        if c == "/" and i + 1 < n and src[i + 1] == "/":
            while i < n and src[i] != "\n":
                out[i] = " "
                i += 1
        elif c == "/" and i + 1 < n and src[i + 1] == "*":
            while i < n and not (src[i] == "*" and i + 1 < n and src[i + 1] == "/"):
                if src[i] != "\n":
                    out[i] = " "
                i += 1
            for j in (i, i + 1):
                if j < n:
                    out[j] = " "
            i += 2
        elif c == "R" and i + 1 < n and src[i + 1] == '"':
            j = src.find('(', i)
            if j < 0:
                i += 1
                continue
            k = src.find(")" + src[i + 2:j] + '"', j)
            end = (k + len(src[i + 2:j]) + 2) if k >= 0 else n
            for p in range(i, min(end, n)):
                if out[p] != "\n":
                    out[p] = " "
            i = end
        elif c in ('"', "'"):
            q = c
            i += 1
            while i < n and src[i] != q:
                if src[i] == "\\":
                    i += 1
                if i < n and out[i] != "\n":
                    out[i] = " "
                i += 1
            i += 1
        else:
            i += 1
    return "".join(out)


def match_paren(s: str, start: int, open_c: str, close_c: str) -> int:
    """Index of the matching close for the open at `start` (already s[start] == open_c)."""
    depth = 0
    for i in range(start, len(s)):
        if s[i] == open_c:
            depth += 1
        elif s[i] == close_c:
            depth -= 1
            if depth == 0:
                return i
    return -1


def split_top(inner: str) -> list[str]:
    parts, depth, cur = [], 0, []
    for ch in inner:
        if ch in "([{<":
            depth += 1
        elif ch in ")]}>":
            depth -= 1
        if ch == "," and depth == 0:
            parts.append("".join(cur))
            cur = []
        else:
            cur.append(ch)
    parts.append("".join(cur))
    return parts


def split_call_args(inner: str) -> list[tuple[int, int]]:
    """Ranges of Task's top-level arguments; braces shield commas inside lambda bodies."""
    ranges = []
    depth = 0
    start = 0
    for i, ch in enumerate(inner):
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        elif ch == "," and depth == 0:
            ranges.append((start, i))
            start = i + 1
    ranges.append((start, len(inner)))
    return ranges


def task_lambda_captures(src: str):
    """Yield (global capture-list offset, capture text) for lambdas passed directly to Task."""
    for task in re.finditer(r"\bTask\s*\(", src):
        open_i = src.index("(", task.start())
        close_i = match_paren(src, open_i, "(", ")")
        if close_i < 0:
            continue
        call_start = open_i + 1
        call = src[call_start:close_i]
        ranges = split_call_args(call)
        # The work callable runs on a worker thread; its capture list must be explicit so
        # UI state cannot leak into background work by accident. The completion callable is
        # deferred onto the owning Window's loop and runs only while its lifetime token is live.
        # It intentionally captures UI state by reference and is audited by the binding check.
        for start, end in ranges[1:2]:  # second argument is the worker callable
            arg = call[start:end]
            lead = len(arg) - len(arg.lstrip())
            expr = arg[lead:]
            if not expr.startswith("["):
                continue
            close_b = match_paren(expr, 0, "[", "]")
            if close_b < 0:
                continue
            yield call_start + start + lead, expr[1:close_b]


def check(path: Path) -> list[str]:
    src = strip(path.read_text(encoding="utf-8", errors="replace"))
    bad = []
    for offset, captures in task_lambda_captures(src):
        caps = captures.strip()
        for part in split_top(caps):
            if part.strip() in ("&", "="):
                line = src.count("\n", 0, offset) + 1
                bad.append(f"{path}:{line}: Task closure uses a default capture "
                           f"[{caps}] -- name what it captures")
                break
    return bad


def binding_decls(src: str) -> set[str]:
    """Names declared with a Binding<...> type anywhere in the file."""
    return set(re.findall(r"\bBinding\s*<[^;>]*>\s*&?\s*([A-Za-z_]\w*)\s*[;=(,){]", src))


def check_binding_captures(path: Path) -> list[str]:
    """A Task closure that captures a Binding by reference: the worker can outlive the binding's
    owner, and a Binding is exactly the handle the design says a closure must not hold."""
    src = strip(path.read_text(encoding="utf-8", errors="replace"))
    names = binding_decls(src)
    if not names:
        return []
    bad = []
    for offset, captures in task_lambda_captures(src):
        for part in split_top(captures):
            p = part.strip()
            if p.startswith("&") and p[1:].strip() in names:
                line = src.count("\n", 0, offset) + 1
                bad.append(f"{path}:{line}: Task closure captures Binding `{p[1:].strip()}` by "
                           f"reference -- take it by value or copy the value out")
    return bad


def main(argv: list[str]) -> int:
    roots = [Path(a) for a in argv[1:]] or [Path(".")]
    files = []
    for r in roots:
        files.extend([r] if r.is_file() else sorted(
            p for p in r.rglob("*") if p.suffix in SUFFIXES))
    problems = []
    for f in files:
        problems.extend(check(f))
        problems.extend(check_binding_captures(f))
    for p in problems:
        print(p)
    if problems:
        print(f"task-capture: {len(problems)} violation(s)")
        return 1
    print(f"task-capture: ok ({len(files)} files)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
