#!/usr/bin/env bash
# Download Cloud Hypervisor's prebuilt EDK2 CloudHv OVMF firmware.
set -euo pipefail

usage() {
    cat <<'EOF'
usage: fetch-cloudhv-ovmf.sh [options]

Options:
  --output <path>     Firmware output path (default: ./CLOUDHV.fd)
  --tag <tag>         cloud-hypervisor/edk2 release tag (default: ch-1e1b96f126)
  --asset <name>      Release asset to download (default: CLOUDHV.fd)
  --sha256 <digest>   Expected SHA-256 digest. The default tag/assets are known.
  --help              Show this help
EOF
}

absolute_path() {
    case "$1" in
    /*)
        printf '%s\n' "$1"
        ;;
    *)
        printf '%s/%s\n' "$PWD" "$1"
        ;;
    esac
}

known_digest() {
    if [[ "$1" == "ch-1e1b96f126" && "$2" == "CLOUDHV.fd" ]]; then
        printf '%s\n' "9fb511fc0dd423d90a79615a90a8ace9b9e078b4a115ea2c459e0ac2f4e60218"
    elif [[ "$1" == "ch-1e1b96f126" && "$2" == "CLOUDHV_EFI.fd" ]]; then
        printf '%s\n' "460cefa75c72461745ac2f8e828ac8646475f93823101980dfc3f5967175c1ef"
    fi
}

require_tool() {
    if ! command -v "$1" >/dev/null 2>&1; then
        echo "missing required tool: $1" >&2
        exit 1
    fi
}

output="$(absolute_path CLOUDHV.fd)"
tag="ch-1e1b96f126"
asset="CLOUDHV.fd"
sha256=""

while (($#)); do
    case "$1" in
    --output)
        if (($# < 2)); then
            echo "--output requires a path" >&2
            exit 1
        fi
        output="$(absolute_path "$2")"
        shift 2
        ;;
    --tag)
        if (($# < 2)); then
            echo "--tag requires a release tag" >&2
            exit 1
        fi
        tag="$2"
        shift 2
        ;;
    --asset)
        if (($# < 2)); then
            echo "--asset requires a file name" >&2
            exit 1
        fi
        asset="$2"
        shift 2
        ;;
    --sha256)
        if (($# < 2)); then
            echo "--sha256 requires a digest" >&2
            exit 1
        fi
        sha256="$2"
        shift 2
        ;;
    --help)
        usage
        exit 0
        ;;
    *)
        echo "unknown option: $1" >&2
        usage >&2
        exit 1
        ;;
    esac
done

require_tool curl
require_tool sha256sum

if [[ -z "$sha256" ]]; then
    sha256="$(known_digest "$tag" "$asset")"
fi

url="https://github.com/cloud-hypervisor/edk2/releases/download/${tag}/${asset}"
tmp="$(mktemp)"
trap 'rm -f "$tmp"' EXIT

curl -fL --retry 3 --retry-delay 1 -o "$tmp" "$url"

if [[ -n "$sha256" ]]; then
    printf '%s  %s\n' "$sha256" "$tmp" | sha256sum -c -
else
    echo "warning: no SHA-256 digest is known for ${tag}/${asset}; skipping verification" >&2
fi

mkdir -p "$(dirname "$output")"
install -m 0644 "$tmp" "$output"
echo "wrote $output"
