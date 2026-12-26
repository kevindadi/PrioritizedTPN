# PrioritizedTPN — Unified Linux build & benchmark runner image.
# All C++ third-party dependencies are bundled in third_party/ (offline build).
#
# IMPORTANT — External Tool Paths (Linux Only):
#   Local binaries under benchmarks/tools/ on Windows hosts are Windows (.exe)
#   builds and are intentionally excluded by .dockerignore. Inside this Linux
#   container, users must mount their own Linux tool installations and set the
#   corresponding tool paths via environment variables or PTPN_TOOLS_CONFIG.
#   See benchmarks/README.md for pinned versions and official Linux download URLs.
#
# Build from repository root:
#   git submodule update --init --recursive
#   docker build -t prioritized-tpn:bench .
#
# Probe P-TPN + configured external tools (default entrypoint: benchmarks/multi_tool_eval/run_all.py):
#   docker run --rm prioritized-tpn:bench --probe
#
# Option 1: Mount a Linux tools root (/opt/tools/{uppaal,oris,romeo,tina,ptopner}) and results volume:
#   docker run --rm \
#     -v /path/to/linux-tools:/opt/tools:ro \
#     -v "$PWD/out:/results" \
#     -e BENCH_TOOLS_ROOT=/opt/tools \
#     -e PTPN_RESULTS_DIR=/results \
#     prioritized-tpn:bench --all
#
# Option 2: Set individual Linux tool paths via environment variables:
#   docker run --rm \
#     -v /host/tina-4.0.0:/opt/tina:ro \
#     -v /host/romeo:/opt/romeo:ro \
#     -v /host/uppaal:/opt/uppaal:ro \
#     -v /host/oris:/opt/oris:ro \
#     -v /host/ptopner:/opt/ptopner:ro \
#     -v "$PWD/out:/results" \
#     -e TINA_HOME=/opt/tina \
#     -e ROMEO_HOME=/opt/romeo \
#     -e UPPAAL_HOME=/opt/uppaal \
#     -e ORIS_HOME=/opt/oris \
#     -e PTOPNER_BIN=/opt/ptopner/ptopner \
#     prioritized-tpn:bench --probe
#
# Run the unified one-click script or P-TPN CLI directly:
#   docker run --rm --entrypoint python3 -v "$PWD/out:/results" prioritized-tpn:bench \
#     run.py bench all --out-dir /results/benchmarks
#   docker run --rm --entrypoint ptpn prioritized-tpn:bench \
#     analyze -f /workspace/benchmarks/scalability/cases/pipelines/pipeline_40t_8c_5l.json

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
    python3 \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt run.py ./
COPY third_party ./third_party
COPY src ./src
COPY benchmarks/tools/ptopner ./benchmarks/tools/ptopner

RUN python3 run.py build \
      --build-dir /src/builds/release \
      --build-type "${CMAKE_BUILD_TYPE}" \
      --no-tests \
      --target ptpn \
      --no-init-submodules \
    && strip /src/builds/release/bin/ptpn \
    && cmake -S benchmarks/tools/ptopner -B /src/builds/ptopner -G Ninja \
      -DCMAKE_BUILD_TYPE="${CMAKE_BUILD_TYPE}" \
      -DPTOPNER_BUILD_TESTING=OFF \
    && cmake --build /src/builds/ptopner --target ptopner -j "$(nproc)" \
    && strip /src/builds/ptopner/ptopner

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

COPY --from=builder /src/builds/release/bin/ptpn /usr/local/bin/ptpn
COPY --from=builder /src/builds/ptopner/ptopner /usr/local/bin/ptopner

WORKDIR /workspace
COPY run.py ./
COPY benchmarks/README.md ./benchmarks/README.md
COPY benchmarks/_common ./benchmarks/_common
COPY benchmarks/examples ./benchmarks/examples
COPY benchmarks/tdg_to_ptpn ./benchmarks/tdg_to_ptpn
COPY benchmarks/lock_protocols ./benchmarks/lock_protocols
COPY benchmarks/scheduling_policies ./benchmarks/scheduling_policies
COPY benchmarks/scalability ./benchmarks/scalability
COPY benchmarks/hw_mutations ./benchmarks/hw_mutations
COPY benchmarks/multi_tool_hw ./benchmarks/multi_tool_hw
COPY benchmarks/multi_tool_eval ./benchmarks/multi_tool_eval
COPY benchmarks/tools ./benchmarks/tools

RUN mkdir -p /opt/tools /results

# User-configurable tool paths (leave per-tool vars empty to discover under BENCH_TOOLS_ROOT)
ENV PTPN_ROOT=/workspace \
    PTPN_BIN=/usr/local/bin/ptpn \
    PTPN_RESULTS_DIR=/results \
    BENCH_TOOLS_ROOT=/opt/tools \
    PTPN_TOOLS_CONFIG="" \
    PTOPNER_BIN="" \
    TINA_BIN="" \
    TINA_HOME="" \
    ROMEO_CLI="" \
    ROMEO_HOME="" \
    ORIS_HOME="" \
    ORIS_JAR="" \
    JDK24_HOME="" \
    UPPAAL_VERIFYTA="" \
    UPPAAL_HOME="" \
    PYTHONUNBUFFERED=1

ENTRYPOINT ["python3", "benchmarks/multi_tool_eval/run_all.py"]
CMD ["--probe"]
