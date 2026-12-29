# Linux aarch64 cross toolchain (Ubuntu 24.04, like Mint 22) + qemu to run the tests.
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN dpkg --add-architecture arm64 \
 && sed -i 's/^Components:/Architectures: amd64\nComponents:/' /etc/apt/sources.list.d/ubuntu.sources \
 && printf 'Types: deb\nURIs: http://ports.ubuntu.com/ubuntu-ports\nSuites: noble noble-updates noble-security\nComponents: main universe\nArchitectures: arm64\n' \
      > /etc/apt/sources.list.d/arm64.sources \
 && apt-get update \
 && apt-get install -y --no-install-recommends crossbuild-essential-arm64 cmake ninja-build ccache git pkg-config \
      ca-certificates python3 qemu-user \
      libavcodec-dev:arm64 libavformat-dev:arm64 libavutil-dev:arm64 libswresample-dev:arm64 libswscale-dev:arm64 \
      libx11-dev:arm64 libxrandr-dev:arm64 libxinerama-dev:arm64 libxcursor-dev:arm64 libxi-dev:arm64 \
      libgl-dev:arm64 libegl-dev:arm64 libasound2-dev:arm64 libgl1-mesa-dri:arm64 libegl1:arm64 \
 && rm -rf /var/lib/apt/lists/*
