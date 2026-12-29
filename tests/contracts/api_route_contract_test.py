#!/usr/bin/env python3
"""
API contract test:
- Collect client endpoints referenced by CloudAPIClient.
- Collect server routes registered in APIRoutes.
- Fail if either side exposes routes the other side cannot address.
"""

from __future__ import annotations

import pathlib
import re
import sys
from dataclasses import dataclass
from typing import Dict, List, Sequence

from server_route_sources import read_route_registration_source


REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
CLIENT_FILE = REPO_ROOT / "nmc_client" / "src" / "Core" / "CloudAPIClient.cpp"


@dataclass(frozen=True)
class Route:
    method: str
    path: str
    is_regex: bool


def read_text(path: pathlib.Path) -> str:
    try:
        return path.read_text(encoding="utf-8")
    except OSError as exc:
        print(f"[contract-test] failed to read {path}: {exc}", file=sys.stderr)
        sys.exit(1)


def strip_single_line_comments(src: str) -> str:
    lines: List[str] = []
    for line in src.splitlines():
        if line.lstrip().startswith("//"):
            continue
        lines.append(line)
    return "\n".join(lines)


def skip_cxx_literal_or_comment(src: str, index: int) -> int | None:
    if src.startswith("//", index):
        newline = src.find("\n", index + 2)
        return len(src) if newline < 0 else newline + 1
    if src.startswith("/*", index):
        end = src.find("*/", index + 2)
        return len(src) if end < 0 else end + 2
    if src.startswith('R"', index):
        opening = src.find("(", index + 2)
        if opening >= 0:
            delimiter = src[index + 2 : opening]
            closing = src.find(")" + delimiter + '"', opening + 1)
            if closing >= 0:
                return closing + len(delimiter) + 2
    if src[index] in {'"', "'"}:
        quote = src[index]
        cursor = index + 1
        while cursor < len(src):
            if src[cursor] == "\\":
                cursor += 2
            elif src[cursor] == quote:
                return cursor + 1
            else:
                cursor += 1
        return len(src)
    return None


def find_matching_delimiter(src: str, opening_index: int, opening: str, closing: str) -> int | None:
    depth = 0
    cursor = opening_index
    while cursor < len(src):
        skipped = skip_cxx_literal_or_comment(src, cursor)
        if skipped is not None:
            cursor = skipped
            continue
        if src[cursor] == opening:
            depth += 1
        elif src[cursor] == closing:
            depth -= 1
            if depth == 0:
                return cursor
        cursor += 1
    return None


def first_call_argument(src: str, opening_index: int) -> str | None:
    """Return the first top-level argument of the call opened at opening_index."""
    depth = 0
    cursor = opening_index
    while cursor < len(src):
        skipped = skip_cxx_literal_or_comment(src, cursor)
        if skipped is not None:
            cursor = skipped
            continue
        char = src[cursor]
        if char in "([{":
            depth += 1
        elif char in ")]}":
            depth -= 1
            if depth == 0:
                return src[opening_index + 1 : cursor].strip()
        elif char == "," and depth == 1:
            return src[opening_index + 1 : cursor].strip()
        cursor += 1
    return None


def client_function_bodies(src: str) -> List[str]:
    bodies: List[str] = []
    signature_pattern = re.compile(r"\bCloudAPIClient::[A-Za-z_]\w*\s*\(")
    for match in signature_pattern.finditer(src):
        opening_params = src.find("(", match.start(), match.end())
        closing_params = find_matching_delimiter(src, opening_params, "(", ")")
        if closing_params is None:
            continue

        cursor = closing_params + 1
        opening_body = None
        while cursor < len(src):
            skipped = skip_cxx_literal_or_comment(src, cursor)
            if skipped is not None:
                cursor = skipped
                continue
            if src[cursor] == ";":
                break
            if src[cursor] == "{":
                opening_body = cursor
                break
            cursor += 1
        if opening_body is None:
            continue

        closing_body = find_matching_delimiter(src, opening_body, "{", "}")
        if closing_body is not None:
            bodies.append(src[opening_body + 1 : closing_body])
    return bodies


def collect_client_routes(client_src: str) -> List[Route]:
    src = strip_single_line_comments(client_src)
    routes: Dict[tuple[str, str], Route] = {}

    def template_from_literal_parts(parts: Sequence[str]) -> str:
        template = parts[0]
        for part in parts[1:]:
            if template.endswith("/") and part.startswith("/"):
                template += "{var}" + part
            else:
                template += "{var}" + part
        return template

    # Calls where the first argument is an expression, e.g.:
    # cli->Get("/tracey/agents/" + id + "/analysis")
    # cli->Get("/deploy/runs/" + encodeQueryValue(runId) + "/log")
    # The argument is read up to the call's first top-level comma or its
    # closing parenthesis, so nested calls such as encodeQueryValue(...)
    # do not cut the path short.
    call_pattern = re.compile(r"(?:tempCli|cli)->(Get|Post|Delete|Put|Patch)\(")
    for call in call_pattern.finditer(src):
        method = call.group(1)
        first_arg_expr = first_call_argument(src, call.end() - 1)
        if first_arg_expr is None:
            continue
        # Query parameters are part of the client literal but not the route
        # registered by the server. Compare the path portion and ignore the
        # query suffix when collecting the endpoint template.
        literal_parts = re.findall(r'"(/[^"?]*)(?:\?[^\"]*)?"', first_arg_expr)
        if not literal_parts:
            continue
        template = template_from_literal_parts(literal_parts)
        routes[(method, template)] = Route(method, template, False)

    # Named route variables (literal or concatenated), e.g.:
    # std::string path = "/k8s/list";
    # std::string path = "/tracey/agents/" + agentId + "/analysis";
    var_pattern = re.compile(r"std::string\s+([A-Za-z_]\w*)\s*=\s*(.+?);", re.MULTILINE | re.DOTALL)
    variable_call_pattern = re.compile(
        r"(?:tempCli|cli)->(Get|Post|Delete|Put|Patch)\(\s*([A-Za-z_]\w*)\s*[\),]",
        re.MULTILINE,
    )
    # Resolve local path variables within each method. CloudAPIClient reuses
    # names such as path in unrelated methods, so a file-wide variable map can
    # attach one method's HTTP verb to every route using that name.
    for function_body in client_function_bodies(src):
        var_paths: Dict[str, set[str]] = {}
        for name, expr in var_pattern.findall(function_body):
            literal_parts = re.findall(r'"(/[^"?]*)(?:\?[^\"]*)?"', expr)
            if literal_parts:
                var_paths.setdefault(name, set()).add(template_from_literal_parts(literal_parts))
        for method, var_name in variable_call_pattern.findall(function_body):
            for path in var_paths.get(var_name, set()):
                routes[(method, path)] = Route(method, path, False)

    if not routes:
        print("[contract-test] no client endpoints were detected", file=sys.stderr)
        sys.exit(1)

    return sorted(routes.values(), key=lambda item: (item.method, item.path))


def verify_variable_routes_are_method_scoped() -> bool:
    sample = '''
    void CloudAPIClient::readSomething() {
        std::string path = "/read-only";
        auto response = cli->Get(path);
    }
    void CloudAPIClient::writeSomething() {
        std::string path = "/write-only";
        auto response = cli->Post(path, "{}", "application/json");
    }
    '''
    actual = {(route.method, route.path) for route in collect_client_routes(sample)}
    expected = {("Get", "/read-only"), ("Post", "/write-only")}
    if actual == expected:
        return True
    print(
        f"[contract-test] method-scoped route parser regression: expected {sorted(expected)}, got {sorted(actual)}",
        file=sys.stderr,
    )
    return False


def collect_server_routes(server_src: str) -> List[Route]:
    src = strip_single_line_comments(server_src)
    routes: Dict[tuple[str, str, bool], Route] = {}

    pattern = re.compile(
        r"svr\.(Get|Post|Delete|Put|Patch)\(\s*(R\"\((.*?)\)\"|\"([^\"]+)\")",
        re.MULTILINE | re.DOTALL,
    )
    for match in pattern.finditer(src):
        method = match.group(1)
        raw_regex = match.group(3)
        raw_static = match.group(4)
        if raw_static is not None:
            route = Route(method, raw_static, False)
        elif raw_regex is not None:
            route = Route(method, raw_regex, True)
        else:
            continue
        routes[(route.method, route.path, route.is_regex)] = route

    if not routes:
        print("[contract-test] no server routes were detected", file=sys.stderr)
        sys.exit(1)
    return sorted(routes.values(), key=lambda item: (item.method, item.path, item.is_regex))


def is_docs_route(route: Route) -> bool:
    if route.is_regex:
        return route.path.startswith("^/services/health/monitoring")
    return route.path in {"/", "/index.html", "/docs", "/login", "/logout", "/auth/login", "/auth/session"}


def endpoint_samples(path: str) -> Sequence[str]:
    # Dynamic client endpoints are represented by route prefixes that end with "/".
    if "{var}" in path:
        return (path.replace("{var}", "contract-id"),)
    if path.endswith("/"):
        return (path + "contract-id",)
    return (path,)


def route_matches_endpoint(route: Route, endpoint: str) -> bool:
    if route.is_regex:
        try:
            candidates = [endpoint]
            if "contract-id" in endpoint:
                # Exercise the ID shapes used by registered API routes. This
                # includes provider job IDs, UUID task IDs and numeric Actions
                # run IDs; a single generic placeholder misses those routes.
                candidates.extend(
                    endpoint.replace("contract-id", sample)
                    for sample in (
                        "a" * 32,
                        "a" * 36,
                        "00000000-0000-0000-0000-000000000000",
                        "1",
                        "12345678901234567890",
                        # Deploy run IDs: UTC timestamp plus a short hex suffix.
                        "20261216T150906Z-0123abcd",
                    )
                )
            return any(re.fullmatch(route.path, candidate) is not None for candidate in candidates)
        except re.error as exc:
            print(f"[contract-test] invalid server regex route '{route.path}': {exc}", file=sys.stderr)
            sys.exit(1)

    # Allow client query strings while comparing path templates.
    return endpoint == route.path or endpoint.startswith(route.path + "?")


def client_has_route_for_server(server_route: Route, client_routes: Sequence[Route]) -> bool:
    for client_route in client_routes:
        if client_route.method != server_route.method:
            continue
        for sample in endpoint_samples(client_route.path):
            if route_matches_endpoint(server_route, sample):
                return True
    return False


def server_has_route_for_client(client_route: Route, server_routes: Sequence[Route]) -> bool:
    for server_route in server_routes:
        if server_route.method != client_route.method:
            continue
        for sample in endpoint_samples(client_route.path):
            if route_matches_endpoint(server_route, sample):
                return True
    return False


def verify_docs_fallbacks_are_registered(server_routes: Sequence[Route]) -> bool:
    valid = Route("Get", "/services/health/monitoring/public/products.json", False)
    traversal = Route("Get", "/services/health/monitoring/public/../../private", False)
    if not server_has_route_for_client(valid, server_routes) or server_has_route_for_client(traversal, server_routes):
        print("[contract-test] public catalogue fallback must match its real basename-only route")
        return False
    return True


def main() -> int:
    if not verify_variable_routes_are_method_scoped():
        return 1
    client_src = read_text(CLIENT_FILE)
    server_src = read_route_registration_source()

    client_routes = collect_client_routes(client_src)
    server_routes = collect_server_routes(server_src)
    if not verify_docs_fallbacks_are_registered(server_routes):
        return 1
    server_api_routes = [route for route in server_routes if not is_docs_route(route)]

    client_missing_on_server: List[Route] = []
    for client_route in client_routes:
        if not server_has_route_for_client(client_route, server_routes):
            client_missing_on_server.append(client_route)

    server_missing_on_client: List[Route] = []
    for server_route in server_api_routes:
        if not client_has_route_for_server(server_route, client_routes):
            server_missing_on_client.append(server_route)

    if client_missing_on_server or server_missing_on_client:
        print("[contract-test] client/server API contract mismatch detected:")
        if client_missing_on_server:
            print("  client route missing on server:")
            for route in client_missing_on_server:
                print(f"    - {route.method} {route.path}")
        if server_missing_on_client:
            print("  server route missing in client:")
            for route in server_missing_on_client:
                route_kind = "regex" if route.is_regex else "static"
                print(f"    - {route.method} {route.path} ({route_kind})")
        return 1

    print(
        f"[contract-test] OK: validated {len(client_routes)} client routes "
        f"against {len(server_api_routes)} server API routes."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
