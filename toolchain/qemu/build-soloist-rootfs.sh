#!/usr/bin/env bash
set -euo pipefail

repo="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
rootfs="${1:?usage: build-soloist-rootfs.sh ROOTFS_DIR OUTPUT_TAR_XZ}"
archive="${2:?usage: build-soloist-rootfs.sh ROOTFS_DIR OUTPUT_TAR_XZ}"
packages_file="${archive}.packages.txt"

if [[ -e "$rootfs" ]]; then
    echo "rootfs destination already exists: $rootfs" >&2
    exit 2
fi
if [[ -e "$archive" || -e "${archive}.sha256.txt" || -e "$packages_file" || \
      -e "${archive}.pipewire-ldd.txt" || -e "${archive}.alsa-plugin-ldd.txt" ]]; then
    echo "rootfs output already exists beside archive: $archive" >&2
    exit 2
fi
mkdir -p "$(dirname -- "$rootfs")" "$(dirname -- "$archive")"

sudo debootstrap --arch=amd64 --variant=minbase noble "$rootfs" \
    http://archive.ubuntu.com/ubuntu/

sudo chroot "$rootfs" apt-get update
sudo chroot "$rootfs" env DEBIAN_FRONTEND=noninteractive \
    apt-get install --no-install-recommends -y \
        ca-certificates \
        libasound2t64 \
        libpipewire-0.3-0 \
        libpipewire-0.3-modules \
        libpulse0 \
        libspa-0.2-modules \
        libstdc++6 \
        pipewire \
        pipewire-alsa \
        pipewire-bin
sudo chroot "$rootfs" update-ca-certificates

make -C "$repo/native/gta6-fm/spotify-daemon/alsa"
sudo install -D -m 0755 \
    "$repo/native/gta6-fm/spotify-daemon/alsa/build/libasound_module_pcm_gta6fm.so" \
    "$rootfs/opt/gta6fm/alsa-lib/libasound_module_pcm_gta6fm.so"
sudo install -D -m 0644 \
    "$repo/native/gta6-fm/spotify-daemon/ps5/pipewire.conf" \
    "$rootfs/opt/gta6fm/pipewire/pipewire.conf"
sudo install -D -m 0644 \
    "$repo/native/gta6-fm/spotify-daemon/alsa/asound.conf" \
    "$rootfs/opt/gta6fm/asound.conf"
sudo mkdir -p "$rootfs/opt/spotify"
sudo tee "$rootfs/opt/spotify/README.txt" >/dev/null <<'EOF'
Place Spotify's official Soloist Linux x86-64 executable here as `soloist`.
This rootfs intentionally does not contain the proprietary Soloist binary or
the user's Spotify developer API key.
EOF

sudo tee "$rootfs/etc/resolv.conf" >/dev/null <<'EOF'
# Replace these with DNS servers reachable from the PS5 network if needed.
nameserver 1.1.1.1
nameserver 8.8.8.8
options timeout:2 attempts:2
EOF

sudo chroot "$rootfs" /usr/bin/pipewire --version
sudo chroot "$rootfs" /usr/bin/ldd /usr/bin/pipewire \
    | tee "${archive}.pipewire-ldd.txt"
! grep -F 'not found' "${archive}.pipewire-ldd.txt"
sudo chroot "$rootfs" /usr/bin/ldd \
    /opt/gta6fm/alsa-lib/libasound_module_pcm_gta6fm.so \
    | tee "${archive}.alsa-plugin-ldd.txt"
! grep -F 'not found' "${archive}.alsa-plugin-ldd.txt"
sudo chroot "$rootfs" dpkg-query -W \
    -f='${binary:Package}\t${Version}\n' | sort > "$packages_file"

sudo tar --numeric-owner -cJf "$archive" -C "$rootfs" .
sha256sum "$archive" > "${archive}.sha256.txt"
printf 'Soloist PS5 Linux rootfs archive: %s\n' "$archive"
