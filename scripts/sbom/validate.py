#!/usr/bin/env python3
"""Validate CycloneDX 1.6 JSON SBOMs against the bundled schema, offline.

Besides the schema it checks what the schema does not: duplicate bom-refs,
dependency entries that point at unknown refs, and purls that do not parse
(type/name@version, no quotes or spaces).

The bom-1.6 schema references spdx.schema.json and jsf-0.82.schema.json. All three
are read from ./schema, so nothing is fetched from the network.

usage: validate.py SBOM.cdx.json [...]      exit 1 if any file fails
"""

import json
import os
import re
import sys

from jsonschema import Draft7Validator
from referencing import Registry, Resource

SCHEMA_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "schema")


def load(name):
    return json.load(open(os.path.join(SCHEMA_DIR, name)))


PURL = re.compile(r"^pkg:[a-z][a-z0-9.+-]*/[^\s\"]+$")


def walk(comps):
    for c in comps:
        yield c
        yield from walk(c.get("components", []))


def lint(bom):
    errs, refs = [], []
    root = bom.get("metadata", {}).get("component")
    for c in walk(([root] if root else []) + bom.get("components", [])):
        if "bom-ref" in c:
            refs.append(c["bom-ref"])
        if "purl" in c and not PURL.match(c["purl"]):
            errs.append(f"bad purl: {c['purl']!r} ({c.get('name')})")
    dup = {r for r in refs if refs.count(r) > 1}
    errs += [f"duplicate bom-ref: {r}" for r in sorted(dup)]
    known = set(refs)
    for d in bom.get("dependencies", []):
        for r in [d["ref"]] + d.get("dependsOn", []):
            if r not in known:
                errs.append(f"dependency ref not in BOM: {r}")
    return errs


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    bom_schema = load("bom-1.6.schema.json")
    reg = Registry()
    for name in ("spdx.schema.json", "jsf-0.82.schema.json"):
        s = load(name)
        res = Resource.from_contents(s)
        # resolvable both by $id and by the relative name the bom schema uses
        reg = reg.with_resource(s["$id"], res).with_resource(
            "http://cyclonedx.org/schema/" + name, res
        )
    v = Draft7Validator(bom_schema, registry=reg)
    rc = 0
    for path in sys.argv[1:]:
        bom = json.load(open(path))
        errs = sorted(v.iter_errors(bom), key=lambda e: list(e.absolute_path))
        errs += lint(bom)
        if bom.get("specVersion") != "1.6":
            errs = [f"specVersion is {bom.get('specVersion')}, expected 1.6"] + errs
        n = len(bom.get("components", []))
        if errs:
            rc = 1
            print(f"FAIL {path} ({n} components, {len(errs)} errors)")
            for e in errs[:20]:
                msg = (
                    e
                    if isinstance(e, str)
                    else f"{'/'.join(map(str, e.absolute_path))}: {e.message[:200]}"
                )
                print("  ", msg)
        else:
            print(f"OK   {path} ({n} components)")
    sys.exit(rc)


if __name__ == "__main__":
    main()
