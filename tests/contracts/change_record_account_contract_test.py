#!/usr/bin/env python3
"""
Contract test for the account in the record of a change.

requestActor() gives the account that the guard let through on this thread, so
it is only right behind the guard and on the thread that answers the request.
Anywhere else it could give the account of an earlier request. This test
follows each use back to the routes it is reached from:

- a use is in a member function of APIRoutes or in the handler of a route;
- such a function is itself only used in these two places, and is used at all;
- the guard is the first statement of the route's handler, so no branch gets
  past it;
- none of these uses is inside another lambda, which could run later or on
  another thread. A capture (actor = requestActor()) is evaluated at once.
"""

from __future__ import annotations

import re
import sys
from collections.abc import Iterator

from server_route_sources import REPO_ROOT, read_text


SERVER_SOURCE_DIR = REPO_ROOT / "nmc_server" / "src"
GUARD_FIRST = re.compile(r"\{\s*if\s*\(\s*!guard\(req,\s*res\)\s*\)\s*(?:return\s*;|\{\s*return\s*;\s*\})")
MEMBER_FUNCTION = re.compile(r"\bAPIRoutes::(~?\w+)\s*\([^{};]*\)\s*(?:const\s*)?(?:noexcept\s*)?(?::[^;]*)?$")
LAMBDA = re.compile(r"\[[^\[\]{};]*\]\s*(?:\([^{};]*\)\s*)?(?:mutable\s*)?(?:->\s*[\w:<>&*\s]+)?$")
ROUTE = re.compile(r"\bsvr\.(?:Get|Post|Put|Patch|Delete)\(.*$", re.DOTALL)
CONTROL = re.compile(r"\s*(?:else\s+)?(?:if|for|while|switch)\b")


def without_comments(source: str) -> str:
    """The source with comments and the contents of literals blanked out, so
    that every position stays the same."""
    literal = re.compile(
        r'R"(?P<tag>[^()\s\\]{0,16})\(.*?\)(?P=tag)"|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])+\'|//[^\n]*|/\*.*?\*/', re.DOTALL)
    return literal.sub(lambda match: re.sub(r"[^\n]", " ", match.group(0)), source)


def enclosing_blocks(code: str, position: int) -> Iterator[tuple[int, str]]:
    """Each open brace around the position, innermost first, with the text in
    front of it back to the last statement or block."""
    depth = 0
    for index in range(position - 1, -1, -1):
        if code[index] == "}":
            depth += 1
        elif code[index] == "{":
            if depth:
                depth -= 1
                continue
            start = max(code.rfind(end, 0, index) for end in ";}")
            yield index, code[start + 1:index].rstrip()


def problem_or_user(code: str, position: int) -> tuple[str, str]:
    """("route", "") for a use behind the guard of a route, ("function", name)
    for one in a member function, ("problem", what) for any other."""
    for brace, before in enclosing_blocks(code, position):
        if LAMBDA.search(before):
            if not ROUTE.search(before):
                return "problem", "is inside a lambda that is not the handler of a route"
            return ("route", "") if GUARD_FIRST.match(code, brace, position) else ("problem", "is not behind the guard")
        member = MEMBER_FUNCTION.search(before)
        if member and not CONTROL.match(before.rsplit("{", 1)[-1]):
            return "function", member.group(1)
    return "problem", "is in neither a member function of APIRoutes nor a route"


def check(sources: dict[str, str]) -> tuple[list[str], set[str], int]:
    """The problems, the functions that need the guard, and the uses in routes."""
    code = {name: without_comments(source) for name, source in sources.items()}
    problems: list[str] = []
    functions: set[str] = set()
    routes = 0
    todo = ["requestActor"]
    while todo:
        name = todo.pop()
        if name in functions:
            continue
        functions.add(name)
        uses = 0
        for file, text in code.items():
            for match in re.finditer(rf"\b{re.escape(name)}\b", text):
                before, after = text[:match.start()], text[match.end():]
                if before.endswith("APIRoutes::") and not before.endswith("&APIRoutes::"):
                    continue  # the definition
                uses += 1
                where = f"{file}:{text.count(chr(10), 0, match.start()) + 1}: {name}"
                if not after.lstrip().startswith("(") or before.endswith("&APIRoutes::"):
                    problems.append(f"{where} is passed on instead of called")
                    continue
                kind, value = problem_or_user(text, match.start())
                if kind == "problem":
                    problems.append(f"{where} {value}")
                elif kind == "function":
                    todo.append(value)
                else:
                    routes += 1
        if not uses:
            problems.append(f"{name} is not used by a route")
    return problems, functions, routes


ROUTE_START = """
void APIRoutes::registerRoutes(httplib::Server& svr, const Guard& guard) {
    svr.Post("/a/{x}", [this, guard](const httplib::Request& req, httplib::Response& res) {
"""
SAMPLES = (
    # what is wrong with it (None: nothing), the source
    (None, ROUTE_START + "if (!guard(req, res)) return; handle(res); }); }"
           " void APIRoutes::handle(httplib::Response& res) const { if (x) { save(requestActor()); } }"),
    (None, ROUTE_START + "if (!guard(req, res)) return; run([actor = requestActor()](int y) { save(actor); }); }); }"),
    ("is not behind the guard", ROUTE_START + "save(requestActor()); if (!guard(req, res)) return; }); }"),
    ("is not behind the guard", ROUTE_START + "handle(res); }); }"
                                " void APIRoutes::handle(httplib::Response& res) { save(requestActor()); }"),
    ("is not behind the guard", ROUTE_START + "if (x) { if (!guard(req, res)) return; } save(requestActor()); }); }"),
    ("is not behind the guard", ROUTE_START + "// if (!guard(req, res)) return;\nsave(requestActor()); }); }"),
    ("not the handler of a route", ROUTE_START + "if (!guard(req, res)) return;"
                                   " std::thread([this] { save(requestActor()); }).detach(); }); }"),
    ("not the handler of a route", ROUTE_START + "if (!guard(req, res)) return; handle(res); }); }"
                                   " void APIRoutes::handle(httplib::Response& res) {"
                                   " queue([this](int y) mutable -> void { save(requestActor()); }); }"),
    ("passed on instead of called", "void APIRoutes::start() { std::thread(&APIRoutes::handle, this); }"
                                    " void APIRoutes::handle() { save(requestActor()); }"),
    ("start is not used by a route", "void APIRoutes::start() { save(requestActor()); }"),
    ("neither a member function", "void Worker::start() { save(routes->requestActor()); }"),
)


def main() -> int:
    for number, (wanted, sample) in enumerate(SAMPLES):
        problems, _, _ = check({"sample": sample})
        if (not problems) if wanted else problems:
            print(f"[change-record-account-test] sample {number}: wanted {wanted!r}, got {problems}", file=sys.stderr)
            return 1
        if wanted and not any(wanted in problem for problem in problems):
            print(f"[change-record-account-test] sample {number}: wanted {wanted!r}, got {problems}", file=sys.stderr)
            return 1

    sources = {
        str(path.relative_to(SERVER_SOURCE_DIR)): read_text(path)
        for path in sorted(SERVER_SOURCE_DIR.rglob("*")) if path.suffix in {".cpp", ".inl"}
    }
    problems, functions, routes = check(sources)
    if problems:
        print("[change-record-account-test] the account of a record may be that of another request:")
        for problem in problems:
            print(f"  - {problem}")
        return 1
    print(f"[change-record-account-test] OK: {', '.join(sorted(functions))} are only reached behind the guard, "
          f"from {routes} calls in route handlers.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
