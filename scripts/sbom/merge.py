#!/usr/bin/env python3
"""Merge CycloneDX JSON BOMs into one. The first BOM's metadata.component is the root.

Components are deduplicated by bom-ref. Every top-level component of a later BOM
that nothing else depends on is attached to the root, so the dependency graph
stays connected (Dependency-Track shows it as the component tree).

usage: merge.py --name NAME --version VER first.cdx.json other.cdx.json ... > merged.cdx.json
"""

import argparse
import datetime
import json
import sys
import uuid


def refs_of(comps):
    for c in comps:
        yield c.get("bom-ref")
        yield from refs_of(c.get("components", []))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--name", required=True)
    ap.add_argument("--version", required=True)
    ap.add_argument("boms", nargs="+")
    a = ap.parse_args()
    boms = [json.load(open(p)) for p in a.boms]
    root = dict(boms[0]["metadata"]["component"])
    root["name"], root["version"] = a.name, a.version
    root_ref = root["bom-ref"]

    comps, seen, deps = [], set(), {}
    for b in boms:
        b_root = b.get("metadata", {}).get("component", {}).get("bom-ref")
        for c in b.get("components", []):
            r = c.get("bom-ref") or f"{c.get('purl') or c['name']}"
            c["bom-ref"] = r
            if r in seen:
                continue
            seen.add(r)
            comps.append(c)
        depended = set()
        for d in b.get("dependencies", []):
            ref = root_ref if d["ref"] == b_root else d["ref"]
            deps.setdefault(ref, set()).update(d.get("dependsOn", []))
            depended.update(d.get("dependsOn", []))
        # attach orphans of this BOM to the root
        for c in b.get("components", []):
            if c["bom-ref"] not in depended and c["bom-ref"] != root_ref:
                deps.setdefault(root_ref, set()).add(c["bom-ref"])

    known = set(refs_of(comps)) | {root_ref}
    bom = {
        "bomFormat": "CycloneDX",
        "specVersion": "1.6",
        "serialNumber": f"urn:uuid:{uuid.uuid4()}",
        "version": 1,
        "metadata": {
            "timestamp": datetime.datetime.now(datetime.timezone.utc).isoformat(
                timespec="seconds"
            ),
            "tools": {
                "components": [
                    {
                        "type": "application",
                        "name": "calling-sbom/merge.py",
                        "version": "0.1",
                    }
                ]
            },
            "component": root,
        },
        "components": comps,
        "dependencies": [
            {"ref": k, "dependsOn": sorted(r for r in v if r in known)}
            for k, v in deps.items()
            if k in known
        ],
    }
    json.dump(bom, sys.stdout, indent=2)


if __name__ == "__main__":
    main()
