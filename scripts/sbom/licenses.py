#!/usr/bin/env python3
"""Add licences to a CycloneDX SBOM and generate a third-party notices file from it.

The config maps component names to an SPDX id and a licence file. File paths are
relative to --root (the product checkout), or start with "@" for a path relative
to this package (e.g. "@licenses/boringssl-b3a767e.LICENSE"). A component with "notice": false gets its licence
in the SBOM but no entry in the notices file (not linked, or Wire's own code).

Only components with scope != excluded and a non-OS purl go into the notices.
OS packages in the image carry their own copyright files under /usr/share/doc.

usage: licenses.py --config c.json --root CHECKOUT --sbom in.cdx.json --out-sbom out.cdx.json --notices NOTICES.txt
"""

import argparse
import hashlib
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def resolve(root, path):
    if path.startswith("@"):
        return os.path.join(HERE, path[1:])
    return os.path.join(root, path)


def walk(comps):
    for c in comps:
        yield c
        yield from walk(c.get("components", []))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--config", required=True)
    ap.add_argument(
        "--root",
        required=True,
        help="product checkout the licence file paths are relative to",
    )
    ap.add_argument("--sbom", required=True)
    ap.add_argument("--out-sbom", required=True)
    ap.add_argument("--notices", required=True)
    a = ap.parse_args()
    cfg = json.load(open(a.config))
    root = os.path.abspath(os.path.expanduser(a.root))
    bom = json.load(open(a.sbom))
    problems, entries = [], []

    prod = bom["metadata"]["component"]
    prod["licenses"] = [{"license": {"id": cfg["product"]["spdx"]}}]

    for c in walk(bom.get("components", [])):
        from_image = c.get("type") == "operating-system" or any(
            pr["name"].startswith("syft:") for pr in c.get("properties", [])
        )
        if from_image:
            continue  # base image content; syft fills licences from package metadata
        spec = cfg["components"].get(c["name"])
        if not spec:
            if c.get("scope") != "excluded":
                problems.append(
                    f"no licence configured for {c['name']} {c.get('version')}"
                )
            continue
        c["licenses"] = [{"license": {"id": spec["spdx"]}}]
        props = c.setdefault("properties", [])
        text = None
        files = spec.get("file") or []
        files = [files] if isinstance(files, str) else files
        texts = []
        for f in files:
            path = resolve(root, f)
            if not os.path.exists(path):
                problems.append(f"{c['name']}: licence file missing: {path}")
                continue
            t = open(path, encoding="utf-8", errors="replace").read()
            texts.append(t.rstrip())
            props.append({"name": "license:file", "value": f})
            props.append(
                {
                    "name": "license:file-sha256",
                    "value": hashlib.sha256(t.encode()).hexdigest(),
                }
            )
        if spec.get("source"):
            props.append({"name": "license:source", "value": spec["source"]})
        if texts and len(texts) == len(files):
            text = ("\n\n" + "-" * 40 + "\n\n").join(texts)
        shipped = c.get("scope") != "excluded"
        if shipped and spec.get("notice", True):
            if text is None:
                problems.append(
                    f"{c['name']}: shipped and needs a notice, but has no licence text"
                )
            else:
                entries.append((c, spec, text))

    json.dump(bom, open(a.out_sbom, "w"), indent=2)

    p = prod
    out = [
        "THIRD-PARTY NOTICES",
        "",
        f"{p['name']} {p['version']} ({cfg['product']['spdx']}) contains the third-party code listed below.",
        "The list is generated from the product SBOM and covers the code linked into the binary.",
        "Packages of the container base image carry their copyright files under /usr/share/doc.",
        "",
    ]
    for c, spec, _ in entries:
        url = next(
            (r["url"] for r in c.get("externalReferences", []) if r["type"] == "vcs"),
            "",
        )
        out.append(f"  - {c['name']} {c.get('version', '')}  {spec['spdx']}  {url}")
    for c, spec, text in entries:
        out += [
            "",
            "=" * 78,
            f"{c['name']} {c.get('version', '')}",
            f"License: {spec['spdx']}",
            "-" * 78,
            text.rstrip(),
        ]
    open(a.notices, "w").write("\n".join(out) + "\n")

    for pr in problems:
        print("error:", pr, file=sys.stderr)
    print(f"{len(entries)} notices, {len(problems)} problems", file=sys.stderr)
    sys.exit(1 if problems else 0)


if __name__ == "__main__":
    main()
