#!/usr/bin/env python3
"""Turn a repo's git submodules (recursively) into a CycloneDX 1.6 SBOM.

Reads pinned commits from the superproject's gitlinks (`git ls-tree`), so it
works even when submodules are not checked out. Recurses into submodules that
are checked out. Optionally resolves each commit to a release tag with
`git ls-remote --tags` (network) so the component gets a usable version.

usage: submodules2cdx.py <repo> [--ref REF] [--resolve-tags] [--cpe-map cpe.json]
                         [--exclude PATH=REASON ...] > out.cdx.json
"""

import argparse
import configparser
import json
import os
import re
import subprocess
import sys
import uuid
import datetime


def git(repo, *args, check=True):
    r = subprocess.run(["git", "-C", repo, *args], capture_output=True, text=True)
    if check and r.returncode:
        raise RuntimeError(f"git {' '.join(args)} in {repo}: {r.stderr.strip()}")
    return r.stdout.strip()


def parse_gitmodules(repo):
    path = os.path.join(repo, ".gitmodules")
    if not os.path.exists(path):
        return []
    cp = configparser.ConfigParser()
    cp.read(path)
    out = []
    for sec in cp.sections():
        if sec.startswith("submodule "):
            out.append((sec[len('submodule "') : -1], cp[sec]["path"], cp[sec]["url"]))
    return out


def gh_owner_repo(url):
    m = re.match(r"(?:https://|git@)github\.com[/:]([^/]+)/(.+?)(?:\.git)?/?$", url)
    return (m.group(1), m.group(2)) if m else None


_tag_cache = {}


def tag_for(url, sha):
    if url not in _tag_cache:
        r = subprocess.run(
            ["git", "ls-remote", "--tags", url],
            capture_output=True,
            text=True,
            timeout=120,
        )
        tags = {}
        for line in r.stdout.splitlines():
            s, ref = line.split("\t")
            name = ref.removeprefix("refs/tags/")
            peeled = name.endswith("^{}")
            name = name.removesuffix("^{}")
            # peeled (^{}) entry points at the commit for annotated tags; prefer it
            if peeled or s not in tags:
                tags.setdefault(s, []).append(name)
        _tag_cache[url] = tags
    names = _tag_cache[url].get(sha, [])
    return sorted(set(names), key=len)[0] if names else None


EXCLUDES = []


def excluded(path):
    for pfx, reason in EXCLUDES:
        # "a/b" matches a/b and everything below it; "a/b/" matches only what is below it
        if (
            path.startswith(pfx)
            if pfx.endswith("/")
            else (path == pfx or path.startswith(pfx + "/"))
        ):
            return reason
    return None


def gitmodules_at(repo, ref):
    """.gitmodules content at a ref (falls back to the working tree)."""
    txt = git(repo, "show", f"{ref}:.gitmodules", check=False)
    if not txt:
        return parse_gitmodules(repo)
    cp = configparser.ConfigParser()
    cp.read_string(txt)
    return [
        (sec[len('submodule "') : -1], cp[sec]["path"], cp[sec]["url"])
        for sec in cp.sections()
        if sec.startswith("submodule ")
    ]


def walk(repo, prefix, resolve, cpe_map, comps, deps, parent_ref, ref="HEAD"):
    for name, path, url in gitmodules_at(repo, ref):
        line = git(repo, "ls-tree", ref, path, check=False)
        if not line or " commit " not in line:
            print(f"warn: {prefix}{path} has no gitlink at {ref}", file=sys.stderr)
            continue
        sha = line.split()[2]
        orr = gh_owner_repo(url)
        tag = tag_for(url, sha) if resolve else None
        cname = orr[1] if orr else os.path.basename(path)
        if orr:
            # purl-spec: github namespace/name are lowercase; the version keeps its case
            purl = f"pkg:github/{orr[0].lower()}/{orr[1].lower()}@{tag or sha}"
        else:
            purl = f"pkg:generic/{cname}@{sha}?vcs_url=git%2B{url}%40{sha}"
        cref = f"submodule:{prefix}{path}@{sha}"
        comp = {
            "type": "library",
            "bom-ref": cref,
            "name": cname,
            "version": tag or sha,
            "purl": purl,
            "externalReferences": [{"type": "vcs", "url": url}],
            "properties": [
                {"name": "git:commit", "value": sha},
                {"name": "git:submodule-path", "value": prefix + path},
            ],
        }
        if orr and f"{orr[0]}/{orr[1]}".lower() in cpe_map and tag:
            cpe = cpe_map[f"{orr[0]}/{orr[1]}".lower()]
            ver = re.sub(
                r"^(v|openssl-|release-|libsodium-)", "", tag.split("-RELEASE")[0]
            )
            comp["cpe"] = cpe.replace("{version}", ver)
        if not tag and resolve:
            comp["properties"].append(
                {"name": "note", "value": "commit is not a tagged release"}
            )
        why = excluded(prefix + path)
        if why:
            comp["scope"] = "excluded"
            comp["properties"].append({"name": "excluded-reason", "value": why})
        comps.append(comp)
        deps.setdefault(parent_ref, []).append(cref)
        sub = os.path.join(repo, path)
        if (
            os.path.exists(os.path.join(sub, ".git"))
            and git(sub, "cat-file", "-t", sha, check=False) == "commit"
        ):
            walk(sub, prefix + path + "/", resolve, cpe_map, comps, deps, cref, sha)
        else:
            print(
                f"warn: {prefix}{path} @{sha[:7]} not available locally; its nested submodules are not listed",
                file=sys.stderr,
            )


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("repo")
    ap.add_argument("--resolve-tags", action="store_true")
    ap.add_argument(
        "--ref",
        default="HEAD",
        help="read submodule pins at this git ref (tag, branch, commit)",
    )
    ap.add_argument("--cpe-map")
    ap.add_argument(
        "--exclude",
        action="append",
        default=[],
        help="PATH=REASON; submodule path prefix to mark scope=excluded (not shipped)",
    )
    a = ap.parse_args()
    cpe_map = json.load(open(a.cpe_map)) if a.cpe_map else {}
    EXCLUDES.extend(
        tuple(e.split("=", 1)) if "=" in e else (e, "excluded") for e in a.exclude
    )
    top = os.path.abspath(a.repo)
    url = git(top, "remote", "get-url", "origin", check=False)
    head = git(top, "rev-parse", a.ref)
    orr = gh_owner_repo(url) if url else None
    root_ref = f"root:{head}"
    comps, deps = [], {}
    walk(top, "", a.resolve_tags, cpe_map, comps, deps, root_ref, a.ref)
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
                    {"type": "application", "name": "submodules2cdx", "version": "0.1"}
                ]
            },
            "component": {
                "type": "application",
                "bom-ref": root_ref,
                "name": orr[1] if orr else os.path.basename(top),
                "version": head,
                **(
                    {"purl": f"pkg:github/{orr[0]}/{orr[1]}@{head}".lower()}
                    if orr
                    else {}
                ),
            },
        },
        "components": comps,
        "dependencies": [{"ref": k, "dependsOn": v} for k, v in deps.items()],
    }
    json.dump(bom, sys.stdout, indent=2)


if __name__ == "__main__":
    main()
