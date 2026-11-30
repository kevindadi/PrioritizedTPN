# PTPN — Offline Linux build image (all third-party deps bundled in third_party/).
#
# Run this command from the repository root after checking out submodules:
#   git submodule update --init --recursive
#   docker build -f Dockerfile -t ptpn .
#
# Force x86_64 Linux:
#   docker build -f Dockerfile --platform linux/amd64 -t ptpn .
#
# Run (TDG example; test/fixtures/ is mounted at /data, the default WORKDIR):
#   docker run --rm -v "$PWD/test/fixtures:/data" ptpn analyze \
#     -f /data/l-bench/pipeline-40t-8c-5l.json

# syntax=docker/dockerfile:1

ARG UBUNTU_VERSION=24.04

FROM ubuntu:${UBUNTU_VERSION} AS base

ARG DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates \
        g++ \
        gcc \
        ninja-build \
        cmake \
    && rm -rf /var/lib/apt/lists/*


FROM base AS builder

ARG CMAKE_BUILD_TYPE=Release

WORKDIR /src

COPY . .

RUN cmake -S . -B build -G Ninja \
        -DCMAKE_BUILD_TYPE="${CMAKE_BUILD_TYPE}" \
    && cmake --build build \
    && ctest --test-dir build --output-on-failure


FROM ubuntu:${UBUNTU_VERSION} AS runtime

ARG DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates \
        libstdc++6 \
    && rm -rf /var/lib/apt/lists/*

COPY --from=builder /src/build/ptpn /usr/local/bin/ptpn
COPY --from=builder /src/build/test/ptpn_test /usr/local/bin/ptpn_test

WORKDIR /data
ENTRYPOINT ["ptpn"]
CMD ["--help"]
