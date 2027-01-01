#!/usr/bin/env python3
"""
Server safety contract test:
- Ensure API routes (except docs + unauthenticated health) use the shared guard.
- Ensure guard invocation exists in each protected route body.
- Ensure no log statement writes a request body.
"""

from __future__ import annotations

import re
import sys
from dataclasses import dataclass
from typing import List

from server_route_sources import REPO_ROOT, read_route_registration_source, read_text


SERVER_SOURCE_DIR = REPO_ROOT / "nmc_server" / "src"
DOCS_STATIC_PATHS = {"/", "/index.html", "/docs", "/login", "/logout", "/auth/login"}


@dataclass(frozen=True)
class RouteRegistration:
    method: str
    path: str
    capture: str
    body: str
def collect_routes(src: str) -> List[RouteRegistration]:
    route_start = re.compile(
        r'^\s*svr\.(Get|Post|Delete|Put|Patch)\(\s*(R"\((.*?)\)"|"([^"]+)")\s*,\s*\[([^\]]*)\]\(const httplib::Request& req, httplib::Response& res\)\s*\{',
    )
    route_end = re.compile(r"^\s*}\);\s*$")
    lines = src.splitlines()
    routes: List[RouteRegistration] = []

    i = 0
    while i < len(lines):
        match = route_start.search(lines[i])
        if not match:
            i += 1
            continue

        method = match.group(1)
        raw_regex = match.group(3)
        raw_static = match.group(4)
        path = raw_regex if raw_regex is not None else raw_static
        capture = match.group(5)

        body_lines: List[str] = []
        j = i + 1
        while j < len(lines):
            if route_end.match(lines[j]):
                break
            body_lines.append(lines[j])
            j += 1

        routes.append(
            RouteRegistration(
                method=method,
                path=path,
                capture=capture,
                body="\n".join(body_lines),
            )
        )
        i = j + 1

    if not routes:
        print("[safety-test] no route registrations were detected", file=sys.stderr)
        sys.exit(1)
    return routes


def is_docs_or_public_health(path: str) -> bool:
    if path in DOCS_STATIC_PATHS:
        return True
    if path == "/health":
        return True
    return path.startswith("^/services/health/monitoring")


def ensure_guarded_routes(routes: List[RouteRegistration]) -> List[str]:
    guard_check = re.compile(r"if\s*\(\s*!guard\(req,\s*res\)\s*\)\s*return\s*;")
    failures: List[str] = []
    for route in routes:
        if is_docs_or_public_health(route.path):
            continue
        if "guard" not in route.capture:
            failures.append(f"{route.method} {route.path}: missing 'guard' in lambda capture list")
            continue
        if not guard_check.search(route.body):
            failures.append(f"{route.method} {route.path}: missing 'if (!guard(req, res)) return;' check")
    return failures


def log_statements_with_request_body() -> List[str]:
    """Statements that write to a log and name a request's body. Only the
    summary (size and field names) may be made from it."""
    statement = re.compile(r"(?:std::c(?:out|err|log)\b|spdlog::\w+\s*\().*?;\s*$", re.DOTALL | re.MULTILINE)
    failures: List[str] = []
    for path in sorted(SERVER_SOURCE_DIR.rglob("*")):
        if path.suffix not in {".cpp", ".h", ".inl"}:
            continue
        source = read_text(path)
        for match in statement.finditer(source):
            text = re.sub(r"requestBodySummary\([^;]*?\)", "", match.group(0))
            if re.search(r"\breq(?:uest)?\.body\b", text):
                line = source.count("\n", 0, match.start()) + 1
                failures.append(f"{path.relative_to(SERVER_SOURCE_DIR)}:{line}")
    return failures


def main() -> int:
    route_src = read_route_registration_source()
    routes = collect_routes(route_src)
    guard_failures = ensure_guarded_routes(routes)

    logged_bodies = log_statements_with_request_body()

    if guard_failures or logged_bodies:
        print("[safety-test] server safety contract violations detected:")
        if guard_failures:
            print("  guarded route failures:")
            for failure in guard_failures:
                print(f"    - {failure}")
        if logged_bodies:
            print("  log statements with a request body:")
            for failure in logged_bodies:
                print(f"    - {failure}")
        return 1

    protected_route_count = sum(1 for route in routes if not is_docs_or_public_health(route.path))
    print(
        f"[safety-test] OK: validated {protected_route_count} protected routes; "
        "no log statement writes a request body."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
