# SBOM tooling

This tooling generates CycloneDX 1.6 SBOMs for Wire's calling stack from git submodule pins and curated entries for components absent from those pins.

| Target | Subject | Shipped components |
|---|---|---|
| `avs-native` | wire-avs on Android, iOS, macOS and Linux | re, rew, rem, libsodium, baresip on Linux and macOS from 11.0; prebuilt WebRTC with BoringSSL, abseil-cpp, opus, libvpx, libyuv, protobuf and libsrtp |
| `avs-wasm` | wire-avs, npm `@wireapp/avs` | re, libsodium, OpenSSL |
| `sftd` | A wire-avs-service checkout | C libraries linked into sftd and Ubuntu packages in the runtime base image |

Declared components outside a target's shipped scope remain in its SBOM with `scope: excluded` and an `excluded-reason` property. Each run also generates `<target>.THIRD_PARTY_NOTICES.txt` from the SBOM.

## Prerequisites

Install Python 3.9+ with `jsonschema` 4.18+, which pulls in `referencing`:

```sh
pip install 'jsonschema>=4.18'
```

Git needs network access to GitHub for `git ls-remote --tags` during tag resolution. The sftd target also needs `syft` and registry access to Docker Hub; it was tested with syft 0.104.0. Initialise the checkout's submodules and check out `<ref>` because licence texts are read from its working tree.

## Run

```sh
scripts/sbom/run.sh avs-native <wire-avs checkout> <ref> [version]
scripts/sbom/run.sh avs-wasm <wire-avs checkout> <ref> [version]
scripts/sbom/run.sh sftd <wire-avs-service checkout> <ref> [version]
```

The arguments are the target, checkout path, git ref for submodule pins and optional root-component version, which defaults to the ref. Output goes to `$OUT`, or `build/sbom/` in this repo by default. `run.sh` validates `<target>.final.licensed.cdx.json` as its last step and reads the checkout without modifying it.

For the current wire-avs checkout:

```sh
make sbom-avs-native # SBOM_REF defaults to HEAD, SBOM_VERSION to AVS_VERSION
make sbom-avs-wasm SBOM_REF=11.0.74 SBOM_VERSION=11.0.74
make sbom_clean
```

`SFTD_BASE_IMAGE` overrides the default `ubuntu@sha256:076e7bf82319619f28dd0aa9c02ab34b055ad37100395b4f49a2ffba04fb5e11`, the pinned ubuntu:22.04 in sftd's Dockerfile.

Validate an SBOM offline:

```sh
python3 scripts/sbom/validate.py some.cdx.json
```

The validator checks the bundled CycloneDX 1.6 schema, including the SPDX licence ID list. It also checks for duplicate bom-refs, dependency refs with no matching component and purls that don't parse.

## Layout

| Path | Purpose |
|---|---|
| `run.sh` | Per-target pipeline and exclusion lists |
| `submodules2cdx.py` | Converts gitlinks at a ref to CycloneDX, resolves exact tags, applies the CPE map and accepts `--exclude PATH=REASON` |
| `merge.py` | Merges BOMs using the first BOM's root and attaches orphans to that root |
| `licenses.py` | Adds SPDX IDs, licence paths and SHA-256 values from per-target config; writes notices; exits 1 when a shipped component lacks a licence entry or text |
| `validate.py` | Offline schema validation and lint |
| `config/cpe-map.json` | GitHub repository to NVD CPE template |
| `config/<target>-licenses.json` | Curated component licences |
| `config/sftd-extra.cdx.json`, `config/avs-native-extra.cdx.json` | Curated prebuilt WebRTC and linked third-party libraries |
| `config/avs-wasm-npm-root.cdx.json` | npm tarball name, version and SHA-512 for the wasm root component |
| `licenses/` | Licence texts fetched at pinned upstream commits for components outside the submodules |
| `schema/` | CycloneDX 1.6 schema with SPDX and JSF sub-schemas |
| `../../mk/sbom.mk` | The `make sbom-*` targets |

## Curated components

Scans with syft 0.104 `dir:`, trivy 0.66 `fs`, cdxgen 11.7 `-t c` and syft on the static binary found none of the C libraries shipped in sftd. The scanners listed OpenSSL's test submodules.

Native avs and sftd declare OpenSSL as a submodule but link BoringSSL from prebuilt libwebrtc with `HAVE_WEBRTC=1`; the binaries have no OpenSSL 3 symbols. Only wasm links OpenSSL. The prebuilt WebRTC includes BoringSSL, abseil-cpp, opus, libvpx, libyuv, protobuf and libsrtp. Their versions come from WebRTC DEPS at `branch-heads/7827` and Chromium's `README.chromium` files.

## Known gaps

Exclusions and WebRTC contents were checked against macOS arm64 symbols only. Android, iOS and Linux release binaries weren't inspected. The baresip entries come from `mk/contrib.mk` and `mk/avs.mk`; they haven't been checked against symbols. One avs-native SBOM covers all four platforms, although baresip is linked only on Linux and macOS.

WebRTC third-party commits come from the current `branch-heads/7827` DEPS tip, so the prebuilt may be older. An SBOM from prebuilt-webrtc-binaries would provide its component versions.

`config/*-extra.cdx.json` is pinned to WebRTC 20260605.102, and `config/avs-wasm-npm-root.cdx.json` is pinned to npm 10.5.49. Edit them for another release because the version argument sets only the root version and leaves the pinned hash unchanged.

Licence texts come from the checkout's working tree, so they may belong to another version when the checkout differs from `<ref>`. Nested submodules are omitted when their parent submodule isn't checked out locally; `<target>.submodules.log` warns about this. The omission affects OpenSSL's excluded test and fuzz submodules.

The sftd scan covers the pinned ubuntu:22.04 base image. Packages installed by the runtime stage, including ca-certificates, curl, jq, dumb-init and their dependencies, need a scan of the built image in CI. Syft emits CycloneDX 1.5, which `merge.py` relabels as 1.6. The merged sftd SBOM passes `validate.py` against the CycloneDX 1.6 schema. Some Ubuntu packages have no licence because syft couldn't parse their copyright files.

Untagged commits use the commit SHA as their version and have no CPE. Dependency-Track matching is weak for libsodium, which has no NVD CPE, as well as libre's Wire fork and BoringSSL. OSV commit queries cover usrsctp.

The SBOMs omit Gradle dependencies of the Android AAR and the `kmp` module, WebRTC Java jars in the AAR and hashes of deployable native artefacts such as the AAR, xcframework and sftd binary.

BSI TR-03183-2 gaps include the deployable's SHA-512 and filename, executable/archive/structured properties, and creator fields on components and the SBOM.
