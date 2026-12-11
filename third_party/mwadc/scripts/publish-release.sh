#!/usr/bin/env bash
# scripts/publish-release.sh
#
# Creates the GitHub release v<version> (the workspace version in Cargo.toml) with the
# files in DIR (the mwadc zip, MWCaptureRT.exe and its licence) and a SHA256SUMS.txt, on the commit
# that is checked out. Uses the GitHub CLI (gh, logged in or GH_TOKEN set) and jq. The CI
# workflow (.github/workflows/build.yml, see docs/ci.md) runs it after building; it works
# the same from a local checkout with the files collected in one folder.
#
# Refuses (exit 1) when a release for the tag already exists (drafts included), or the
# tag exists on another commit: bump the version in Cargo.toml first. The commit must be
# pushed.
#
# Usage:
#   scripts/publish-release.sh [--draft] [--title TITLE] [--notes NOTES] DIR
#   scripts/publish-release.sh --check
#
#   DIR             folder with mwadc-<version>-windows-x86_64.zip, MWCaptureRT.exe and
#                   MWCaptureRT-RedistLicense.rtf
#   --draft         create a draft (published later on the Releases page)
#   --title TITLE   default "mwadc <version>"
#   --notes NOTES   Markdown, put before the "Verifying the downloads" section and the notes
#                   GitHub generates from the commits
#   --check         only check that the release can be created (nothing is changed)
#   --repo OWNER/NAME   default: gh's (the checkout's GitHub remote)

set -euo pipefail

usage() { sed -n '/^# Usage:/,/^$/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; }
die() { echo "publish-release.sh: $*" >&2; exit 1; }

DRAFT=0
CHECK=0
TITLE=""
NOTES=""
DIR=""
REPO_ARGS=()
while [[ $# -gt 0 ]]; do
    case "$1" in
        --draft) DRAFT=1; shift ;;
        --check) CHECK=1; shift ;;
        --title) [[ $# -ge 2 ]] || die "--title needs a value"; TITLE="$2"; shift 2 ;;
        --notes) [[ $# -ge 2 ]] || die "--notes needs a value"; NOTES="$2"; shift 2 ;;
        --repo)  [[ $# -ge 2 ]] || die "--repo needs a value"; REPO_ARGS=(--repo "$2"); shift 2 ;;
        -h|--help) usage; exit 0 ;;
        -*) die "unknown option '$1'" ;;
        *) [[ -z "${DIR}" ]] || die "only one DIR"; DIR="$1"; shift ;;
    esac
done
[[ "${CHECK}" -eq 1 || -n "${DIR}" ]] || { usage >&2; exit 2; }

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
command -v gh >/dev/null 2>&1 || die "the GitHub CLI (gh) is not installed"
command -v jq >/dev/null 2>&1 || die "jq is not installed"
command -v cargo >/dev/null 2>&1 || die "cargo is not installed"

VERSION="$(cargo metadata --manifest-path "${ROOT}/Cargo.toml" --no-deps --format-version 1 |
           jq -r '.packages[] | select(.name == "mwadc") | .version')"
[[ -n "${VERSION}" && "${VERSION}" != null ]] || die "no version for package mwadc in Cargo.toml"
TAG="v${VERSION}"
COMMIT="$(git -C "${ROOT}" rev-parse HEAD)"
REPO="$(gh repo view ${REPO_ARGS[@]+"${REPO_ARGS[@]}"} --json nameWithOwner --jq .nameWithOwner)"

# --- checks --------------------------------------------------------------------------
if gh release view "${TAG}" --repo "${REPO}" >/dev/null 2>&1; then
    die "a release for ${TAG} already exists in ${REPO} (maybe a draft): bump the version in Cargo.toml, or delete that release"
fi
# gh prints the error body to stdout on failure (no such tag), so only trust the output on success
TAG_COMMIT="$(gh api "repos/${REPO}/commits/${TAG}" --jq .sha 2>/dev/null)" || TAG_COMMIT=""
if [[ -n "${TAG_COMMIT}" && "${TAG_COMMIT}" != "${COMMIT}" ]]; then
    die "tag ${TAG} already exists on another commit (${TAG_COMMIT}): bump the version in Cargo.toml"
fi
gh api "repos/${REPO}/commits/${COMMIT}" --jq .sha >/dev/null 2>&1 || die "commit ${COMMIT} is not on GitHub: push it first"
if [[ "${CHECK}" -eq 1 ]]; then
    echo "OK: ${TAG} can be released from ${COMMIT} in ${REPO}"
    exit 0
fi

# --- release ---------------------------------------------------------------------------
[[ -d "${DIR}" ]] || die "${DIR} is not a folder"
ZIP="${DIR}/mwadc-${VERSION}-windows-x86_64.zip"
RT="${DIR}/MWCaptureRT.exe"
[[ -f "${ZIP}" ]] || die "no $(basename "${ZIP}") in ${DIR} (a zip of another version would be published under ${TAG})"
RTLIC="${DIR}/MWCaptureRT-RedistLicense.rtf"
[[ -f "${RT}" ]] || die "no MWCaptureRT.exe in ${DIR}"
[[ -f "${RTLIC}" ]] || die "no MWCaptureRT-RedistLicense.rtf in ${DIR}"
FILES=("${ZIP}" "${RT}" "${RTLIC}")

SUMS="${DIR}/SHA256SUMS.txt"
(
    cd "${DIR}"
    names=()
    for f in "${FILES[@]}"; do names+=("$(basename "${f}")"); done
    if command -v sha256sum >/dev/null 2>&1; then sha256sum -- "${names[@]}"; else shasum -a 256 -- "${names[@]}"; fi
) > "${SUMS}"
cat "${SUMS}"

[[ -n "${TITLE}" ]] || TITLE="mwadc ${VERSION}"
# The CI build attests each file (actions/attest); the notes say how to check that.
VERIFY="### Verifying the downloads

Each file comes from this repository's GitHub Actions workflow, which signed its build provenance. To check a downloaded file, with the [GitHub CLI](https://cli.github.com/):

\`\`\`
gh attestation verify $(basename "${ZIP}") --repo ${REPO}
\`\`\`

\`MWCaptureRT.exe\` (and its licence) is Magewell's runtime installer, taken unchanged from Magewell's Capture SDK; its attestation shows that the workflow took it from there, not that Magewell signed it. \`SHA256SUMS.txt\` has the files' SHA-256 hashes."
[[ -z "${NOTES}" ]] || VERIFY="${NOTES}

${VERIFY}"
# --notes is put before the notes GitHub generates from the commits
ARGS=(--repo "${REPO}" --title "${TITLE}" --target "${COMMIT}" --notes "${VERIFY}" --generate-notes)
[[ "${DRAFT}" -eq 1 ]] && ARGS+=(--draft)
gh release create "${TAG}" "${ARGS[@]}" "${FILES[@]}" "${SUMS}"
gh release view "${TAG}" --repo "${REPO}" --json url --jq .url
