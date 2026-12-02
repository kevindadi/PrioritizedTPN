# Linux TINA 4.0.0 runtime image for cross-tool benchmarks (avoids Windows -W crash)
#
# Build example (with tina-4.0.0-amd64-linux.tgz placed in benchmarks/tools/tina/):
#   docker build -f benchmarks/hw_comparison/tina/Dockerfile -t ptpn-tina:4.0.0 benchmarks/tools/tina
#
# Or install directly into the shared `ubuntu-test` container via:
#   powershell -ExecutionPolicy Bypass -File benchmarks\hw_comparison\tina\setup_ubuntu_test.ps1

FROM ubuntu:latest

ARG TINA_TGZ=tina-4.0.0-amd64-linux.tgz
COPY ${TINA_TGZ} /tmp/tina.tgz

RUN tar -xzf /tmp/tina.tgz -C /opt \
 && ln -sf /opt/tina-4.0.0/bin/* /usr/local/bin/ \
 && echo "/opt/tina-4.0.0/lib" > /etc/ld.so.conf.d/tina.conf \
 && ldconfig \
 && rm -f /tmp/tina.tgz \
 && mkdir -p /workspace

WORKDIR /workspace
CMD ["/bin/bash"]
