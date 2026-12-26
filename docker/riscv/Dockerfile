# syntax=docker/dockerfile:1
#
# Build and test environment for the RISC-V (Milk-V Duo) version of nd100x.
#
# The image holds the TOOLS only: Milk-V's musl cross compiler, cmake, and QEMU to
# run the result. The source is never copied in; `make riscv-docker` mounts the
# working tree, so the binary lands in build_riscv/ exactly as in a local build and
# a source change never rebuilds the image.
#
# Use it through the Makefile: make riscv, make riscv-test. By hand:
#   docker build --platform linux/amd64 -t nd100x-riscv-build docker/riscv
#
# amd64 only: Milk-V publishes the compiler as x86_64 Linux programs.
# The base image is pinned by digest so that everybody gets the same one. To move
# to a newer one: docker buildx imagetools inspect debian:trixie-slim
FROM debian:trixie-slim@sha256:faa19aad47c2bab02ff384beff2e98af8a452d6a089015a639b502e123d48979

# The compiler comes first, so a change to the package list further down does not
# download it again (881 MB).
#
# One RUN for download, check and unpack: the archive is deleted in the same layer
# and takes no room in the image. (ADD --checksum would leave it in a layer.)
# Only the musl compiler is unpacked; the archive holds two more that nd100x does
# not use.
#
# The archive must be this one. Distribution packages (gcc-riscv64-linux-gnu) link
# with glibc, which the Duo's musl system cannot run.
ARG MILKV_HOST_TOOLS_URL=https://sophon-file.sophon.cn/sophon-prod-s3/drive/23/03/07/16/host-tools.tar.gz
ARG MILKV_HOST_TOOLS_SHA256=ff9a58e8e192b20ea42e1d729c42d2219523209706cb3f0cf134582f6c70f805
RUN set -eu; \
    apt-get update; \
    apt-get install -y --no-install-recommends ca-certificates curl; \
    rm -rf /var/lib/apt/lists/*; \
    curl -fSL --retry 5 --retry-delay 10 -o /tmp/host-tools.tar.gz "$MILKV_HOST_TOOLS_URL"; \
    echo "$MILKV_HOST_TOOLS_SHA256  /tmp/host-tools.tar.gz" | sha256sum -c -; \
    mkdir -p /opt/milkv; \
    tar -xzf /tmp/host-tools.tar.gz -C /opt/milkv --no-same-owner \
        host-tools/gcc/riscv64-linux-musl-x86_64; \
    rm /tmp/host-tools.tar.gz

# build-essential  make, and the native gcc for tools/mkptypes
# git              the version stamp (cmake/git_stamp.cmake)
# zlib1g           needed by the cross compiler's cc1
# qemu-user        runs the RISC-V binary (tests/riscv/run_tests.sh)
# python3          the tests
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        build-essential \
        cmake \
        file \
        git \
        python3 \
        qemu-user \
        zlib1g \
    && rm -rf /var/lib/apt/lists/*

# Read by the Makefile, riscv64-toolchain.cmake and tests/riscv/run_tests.sh.
ENV MILKV_HOST_TOOLS=/opt/milkv/host-tools
