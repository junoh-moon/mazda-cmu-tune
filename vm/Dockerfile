# Disposable QEMU build/run image for the CMU firmware VM (sabrelite + CMU GPIO read-back patch).
FROM debian:bookworm
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      build-essential python3 python3-venv ninja-build pkg-config libglib2.0-dev libpixman-1-dev \
      libfdt-dev zlib1g-dev xz-utils curl ca-certificates cpio flex bison && rm -rf /var/lib/apt/lists/*
WORKDIR /build
COPY qemu-7.2.22-cmu-gpio-readback.patch /build/
RUN curl -fsSLO https://download.qemu.org/qemu-7.2.22.tar.xz && \
    echo "c74b398c1950526686cb7784e23bd8945ef138b0e6541ba0495015aad3ac9532  qemu-7.2.22.tar.xz" | sha256sum -c - && \
    tar xf qemu-7.2.22.tar.xz && cd qemu-7.2.22 && patch -p1 < /build/qemu-7.2.22-cmu-gpio-readback.patch && \
    printf '%s\n' CONFIG_SABRELITE=y CONFIG_ARM_V7M=y > configs/devices/arm-softmmu/cmu.mak && \
    ./configure --target-list=arm-softmmu --without-default-features --enable-tcg --enable-fdt=system \
      --without-default-devices --with-devices-arm=cmu --enable-pie && \
    ninja -C build -j"$(nproc)" qemu-system-arm && install -m 0755 build/qemu-system-arm /usr/local/bin/ && \
    cd /build && rm -rf qemu-7.2.22 qemu-7.2.22.tar.xz
