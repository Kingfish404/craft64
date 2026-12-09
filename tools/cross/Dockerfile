FROM ubuntu:24.04
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    make clang-18 llvm-18 lld-18 libclang-rt-18-dev gcc-14-riscv64-linux-gnu libc6-dev-riscv64-cross \
    g++-aarch64-linux-gnu unzip libc6-dev-arm64-cross qemu-user scons python3 ca-certificates curl git \
    && rm -rf /var/lib/apt/lists/*
ENV CC=clang-18 AARCH64_CC="clang-18 --target=aarch64-linux-gnu" RV64_CC=riscv64-linux-gnu-gcc-14
WORKDIR /work
CMD ["/bin/bash"]
