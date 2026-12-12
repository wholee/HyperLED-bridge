FROM debian:bookworm

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    ca-certificates \
    libdrm-dev \
    libegl-dev \
    libgles-dev \
    libglvnd-dev \
    libpipewire-0.3-dev \
    libsystemd-dev \
    libx11-dev \
    libxext-dev \
    pkg-config && \
    rm -rf /var/lib/apt/lists/*

WORKDIR /workspace
COPY Makefile /workspace/Makefile
COPY src /workspace/src
COPY tray /workspace/tray

RUN set -eux && \
    mkdir -p /out && \
    ARCH="$(uname -m)" && \
    make clean && \
    make OUT="/out/hyperled-bridge-linux-${ARCH}" && \
    strip --strip-unneeded "/out/hyperled-bridge-linux-${ARCH}" && \
    make kms && \
    mv hyperled-bridge-kms "/out/hyperled-bridge-kms-linux-${ARCH}" && \
    strip --strip-unneeded "/out/hyperled-bridge-kms-linux-${ARCH}" && \
    make tray TRAY_OUT="/out/hyperled-tray-linux-${ARCH}" && \
    strip --strip-unneeded "/out/hyperled-tray-linux-${ARCH}" && \
    cd /out && \
    sha256sum hyperled-* > SHA256SUMS

WORKDIR /out
CMD ["sh", "-c", "cp -a /out/* /export/"]
