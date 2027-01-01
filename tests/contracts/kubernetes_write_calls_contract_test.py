#!/usr/bin/env python3
"""
Every call that creates, changes or deletes a Kubernetes object goes through
K8sHandlers::callGeneric.

The generated client returns a text for a refusal as well, so a route that only
looks at the returned pointer reports a refused request as done. callGeneric
judges by the status.
"""

from __future__ import annotations

import pathlib
import re

SOURCES = pathlib.Path(__file__).resolve().parents[2] / "nmc_server" / "src"
WRITE_CALL = re.compile(r"\b(?:Generic_(?:create|replace|patch|delete)\w*|mergePatchNamespacedResource)\s*\(")
# These four compare the status themselves and answer with their own texts.
CHECKED_BY_HAND = {"K8sHandlers_Recovery.cpp": 4}
HELPER = "KubernetesMergePatch.h"


def unchecked_calls(text: str) -> list[int]:
    """Lines of write calls that are not the lambda of a callGeneric call."""
    lines = text.splitlines()
    return [
        number + 1 for number, line in enumerate(lines)
        if WRITE_CALL.search(line.split("//", 1)[0])
        and not ("return " in line and any("callGeneric(" in before for before in lines[max(0, number - 3):number]))
    ]


def main() -> int:
    assert unchecked_calls("char *raw = Generic_deleteResource(client, name);\nif (raw) done();\n") == [1]
    assert unchecked_calls("const auto r = callGeneric(g, v, p, [&](auto* c) {\n    return Generic_deleteResource(c, n);\n});\n") == []

    sources = [path for path in SOURCES.rglob("*") if path.suffix in {".cpp", ".h", ".inl"} and path.name != HELPER]
    found = {path.name: unchecked_calls(path.read_text(encoding="utf-8")) for path in sources}
    wrong = {name: lines for name, lines in found.items() if len(lines) != CHECKED_BY_HAND.get(name, 0)}
    assert not wrong, f"use callGeneric for these calls and check its result: {wrong}"
    print("[kubernetes-write-calls-contract-test] passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
