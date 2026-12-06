# PrioritizedTPN — Unified Linux build & Round-3 benchmark runner image.
# All C++ third-party dependencies are bundled in third_party/ (offline build).
#
# Build from repository root:
#   git submodule update --init --recursive
#   docker build -t prioritized-tpn:bench .
#
# Probe P-TPN + external tools (default entrypoint: benchmarks/round3_evaluation/run_all.py):
#   docker run --rm prioritized-tpn:bench --probe
#
# Run benchmarks with user-mounted external tools (/opt/tools) and persistent results (/results):
#   docker run --rm -v /path/to/tools:/opt/tools:ro -v "$PWD/out:/results" \
#     -e PTPN_RESULTS_DIR=/results prioritized-tpn:bench --all
#
# Run the P-TPN CLI directly:
#   docker run --rm --entrypoint ptpn -v "$PWD/test/fixtures:/data" prioritized-tpn:bench \
#     analyze -f /data/l-bench/pipeline-40t-8c-5l.json

# syntax=docker/dockerfile:1

ARG UBUNTU_VERSION=24.04

FROM ubuntu:${UBUNTU_VERSION} AS builder

ARG DEBIAN_FRONTEND=noninteractive
ARG CMAKE_BUILD_TYPE=Release

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    build-essential \
    cmake \
    ninja-build \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt ./
COPY third_party ./third_party
COPY src ./src

RUN cmake -S . -B /build -G Ninja \
      -DCMAKE_BUILD_TYPE="${CMAKE_BUILD_TYPE}" \
      -DBUILD_TESTING=OFF \
      -DPTPN_ENABLE_AVX2=ON \
    && cmake --build /build --target ptpn -j "$(nproc)" \
    && strip /build/ptpn

FROM ubuntu:${UBUNTU_VERSION} AS runtime

ARG DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    python3 \
    time \
    util-linux \
    procps \
    default-jdk-headless \
    && rm -rf /var/lib/apt/lists/*

COPY --from=builder /build/ptpn /usr/local/bin/ptpn

WORKDIR /workspace
COPY test/fixtures ./test/fixtures
COPY benchmarks/hw_comparison ./benchmarks/hw_comparison
COPY benchmarks/tools ./benchmarks/tools
COPY benchmarks/round3_evaluation ./benchmarks/round3_evaluation

RUN mkdir -p /opt/tools /results

ENV PTPN_ROOT=/workspace \
    PTPN_BIN=/usr/local/bin/ptpn \
    BENCH_TOOLS_ROOT=/opt/tools \
    PYTHONUNBUFFERED=1

ENTRYPOINT ["python3", "benchmarks/round3_evaluation/run_all.py"]
CMD ["--probe"]
