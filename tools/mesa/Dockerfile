FROM ubuntu:26.04@sha256:d66b366dac61b575bee2aef07e9c26e8070096fbe84a3d4d3eb0da069b5d76db

RUN dpkg --add-architecture arm64 \
    && sed -i '/^Types: deb$/a Architectures: amd64' /etc/apt/sources.list.d/ubuntu.sources \
    && printf '%s\n' 'deb [arch=arm64] http://ports.ubuntu.com/ubuntu-ports resolute main universe' \
       'deb [arch=arm64] http://ports.ubuntu.com/ubuntu-ports resolute-updates main universe' \
       'deb [arch=arm64] http://ports.ubuntu.com/ubuntu-ports resolute-security main universe' \
       > /etc/apt/sources.list.d/arm64.list \
    && apt-get update -qq \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
       bison flex gcc g++ gcc-aarch64-linux-gnu g++-aarch64-linux-gnu libdrm-dev:arm64 \
       libelf-dev:arm64 libexpat1-dev:arm64 libglvnd-dev:arm64 libx11-dev:arm64 \
       libx11-xcb-dev:arm64 libxcb-dri3-dev:arm64 libxcb-glx0-dev:arm64 libxcb-present-dev:arm64 \
       libxcb-randr0-dev:arm64 libxcb-shm0-dev:arm64 libxcb-sync-dev:arm64 libxcb-xfixes0-dev:arm64 \
       libxext-dev:arm64 libxfixes-dev:arm64 libxrandr-dev:arm64 libxshmfence-dev:arm64 libxxf86vm-dev:arm64 \
       libzstd-dev:arm64 meson ninja-build patch pkgconf python3-mako python3-ply python3-yaml zlib1g-dev:arm64 \
    && rm -rf /var/lib/apt/lists/*
