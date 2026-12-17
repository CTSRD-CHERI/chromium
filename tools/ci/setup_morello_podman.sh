#!/usr/bin/env bash
# Prepare or run a Morello Chromium build in Ubuntu 24.04 on Technos.
set -euo pipefail

usage() {
  echo "Usage: $0 [--build [ninja targets...]]"
  echo "Defaults to generating Ninja files in out/Podman."
  echo "Overrides: CHERI_HOME, CHROMIUM_ARGS, CHROMIUM_OUT, PODMAN_STATE_DIR."
  echo "Set PODMAN_SOURCE_OVERLAY to store container writes outside the checkout."
}

case "${1:-}" in
  "") build=false ;;
  --build) build=true; shift ;;
  -h|--help) usage; exit 0 ;;
  *) usage >&2; exit 2 ;;
esac
if [ "$#" -eq 0 ]; then
  set -- chrome
fi

src=$(cd "$(dirname "$0")/../.." && pwd -P)
scratch=$(dirname "$(dirname "$src")")
cheri=$(realpath "${CHERI_HOME:-$scratch/cheri}")
args=${CHROMIUM_ARGS:-$src/out/Debug/args.gn}
out=$(realpath -m "${CHROMIUM_OUT:-$src/out/Podman}")
state=$(realpath -m "${PODMAN_STATE_DIR:-$scratch/.podman-chromium}")
image=localhost/chromium-morello-ubuntu24.04
build_tag=$(printf '%s\n%s' "$(hostname -f)" "$out" | sha256sum | cut -c1-16)
snapshot_dir="/tmp/mksnapshot_tmp_$build_tag"
sdk="$cheri/output/morello-sdk"
sysroot="$cheri/output/rootfs-morello-purecap"

if [[ "$out" != "$src/out/"* || "$args" -ef "$out/args.gn" ]]; then
  echo "Choose a separate output directory under $src/out." >&2
  exit 1
fi
for path in "$args" "$sdk/bin/clang" "$src/buildtools/linux64/gn" \
    "$src/third_party/rust-toolchain/bin/rustc"; do
  if [ ! -f "$path" ]; then
    echo "Required build input is missing: $path" >&2
    exit 1
  fi
done
test -d "$sysroot/usr/lib"

mkdir -p "$state"/{root,run,ccache} "$out"
podman_cmd=(podman --root "$state/root" --runroot "$state/run"
  --storage-driver=vfs --storage-opt vfs.ignore_chown_errors=true)

# An empty context keeps Podman from sending the Chromium checkout to Buildah.
context=$(mktemp -d)
trap 'rmdir "$context"' EXIT
"${podman_cmd[@]}" build --isolation=rootless --format=docker --layers -t "$image" -f - "$context" <<'CONTAINERFILE'
FROM docker.io/library/ubuntu:24.04
# Extract build tools without running package service setup, which needs
# additional UID and GID mappings unavailable on Technos.
SHELL ["/bin/bash", "-o", "pipefail", "-c"]
RUN apt-get -o APT::Sandbox::User=root update && \
    apt-get -o APT::Sandbox::User=root install -y --download-only --no-install-recommends \
      binutils build-essential ca-certificates ccache clang curl file git gperf \
      libasound2-dev libatk-bridge2.0-dev libcups2-dev libdbus-1-dev libdrm-dev \
      libgbm-dev libglib2.0-dev libgtk-3-dev libjpeg-dev libnss3-dev libpci-dev \
      libx11-xcb-dev libxkbcommon-dev libxrandr-dev ninja-build openssh-client \
      pkg-config python-is-python3 python3-jinja2 python3-setuptools xz-utils && \
    for package in /var/cache/apt/archives/*.deb; do \
      dpkg-deb --fsys-tarfile "$package" | tar --no-same-owner -xf - -C / || exit 1; \
    done && \
    ldconfig && apt-get clean
# Preserve Ubuntu's merged /usr layout if a package shipped a directory in
# place of one of the base image's compatibility symlinks.
RUN for directory in bin sbin lib lib64; do \
      if [ -d "/$directory" ] && [ ! -L "/$directory" ]; then \
        cp -an "/$directory/." "/usr/$directory/" && \
        rm -rf "/$directory" && ln -s "usr/$directory" "/$directory" || exit 1; \
      fi; \
    done && mkdir -p /root/.ssh && chmod 700 /root/.ssh && ldconfig
# Host Clang uses GCC 14's libraries, and Chromium's HTTP Negotiate code uses GSSAPI.
RUN cd /var/cache/apt/archives && \
    apt-get -o APT::Sandbox::User=root update && \
    apt-get -o APT::Sandbox::User=root download libstdc++-14-dev libgcc-14-dev libstdc++6 libgcc-s1 \
      libkrb5-dev krb5-multidev && \
    for package in ./*.deb; do \
      dpkg-deb --fsys-tarfile "$package" | tar --no-same-owner -xf - -C / || exit 1; \
    done && ldconfig && apt-get clean
CONTAINERFILE

if [ ! -e "$out/args.gn" ]; then
  cp "$args" "$out/args.gn"
fi

if grep -qE '^[[:space:]]*snapshot_remote_host[[:space:]]*=[[:space:]]*"[^"]+"' "$out/args.gn"; then
  if ! grep -qE '^[[:space:]]*snapshot_remote_dir[[:space:]]*=' "$out/args.gn"; then
    echo "snapshot_remote_host is set but snapshot_remote_dir is missing from $out/args.gn" >&2
    exit 1
  fi
  sed -i -E "s#^[[:space:]]*snapshot_remote_dir[[:space:]]*=.*#snapshot_remote_dir = \"$snapshot_dir\"#" "$out/args.gn"
  printf 'Remote mksnapshot directory: %s\n' "$snapshot_dir"
fi

# Reuse a sibling overlay if this checkout already has one.
source_overlay=${PODMAN_SOURCE_OVERLAY:-}
if [[ -z "$source_overlay" && -d "${src%/*}-overlay/upper" ]]; then
  source_overlay="${src%/*}-overlay"
fi
source_mount="$src:$src:ro"
if [[ -n "$source_overlay" ]]; then
  source_overlay=$(realpath -m "$source_overlay")
  mkdir -p "$source_overlay/upper" "$source_overlay/work"
  source_mount="$src:$src:O,upperdir=$source_overlay/upper,workdir=$source_overlay/work"
fi

mounts=(
  --volume "$source_mount"
  --volume "$out:$out"
  --volume "$sdk:$sdk:ro"
  --volume "$sysroot:$sysroot:ro"
  --volume "$state/ccache:/ccache"
)

if "$build"; then
  key=$(sed -nE 's/^[[:space:]]*snapshot_remote_sshkey[[:space:]]*=[[:space:]]*"([^"]+)".*/\1/p' "$out/args.gn")
  if [ -n "$key" ]; then
    test -r "$key" || { echo "Cannot read snapshot SSH key: $key" >&2; exit 1; }
    mounts+=(--volume "$key:$key:ro")
    known_hosts="$HOME/.ssh/known_hosts"
    test -r "$known_hosts" || { echo "Cannot read SSH known-hosts file: $known_hosts" >&2; exit 1; }
    mounts+=(--volume "$known_hosts:/root/.ssh/known_hosts:ro")
  fi
fi

log=$(mktemp "$out/build.XXXXXXXX.log")
latest_log="$out/build.log"
if [[ -e "$latest_log" && ! -L "$latest_log" ]]; then
  printf 'Keeping existing log file: %s\n' "$latest_log" >&2
else
  ln -s "${log##*/}" "$log.link"
  mv -Tf -- "$log.link" "$latest_log"
fi
printf "Build log: %s\n" "$log"
"${podman_cmd[@]}" run --rm "${mounts[@]}" --workdir "$src" \
  --env CHROMIUM_LINUX_X64_GCC_INSTALL_DIR=/usr/lib/gcc/x86_64-linux-gnu/14 \
  --env "CHERI_HOME=$cheri" --env CCACHE_DIR=/ccache "$image" \
  bash -ec '
    out=$1
    build=$2
    shift 2
    buildtools/linux64/gn gen "$out"
    if "$build"; then
      ninja -C "$out" -v "$@"
    fi
  ' bash "$out" "$build" "$@" 2>&1 | tee "$log"
