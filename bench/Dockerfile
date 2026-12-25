# syntax=docker/dockerfile:1.7
# Multi-arch (linux/amd64, linux/arm64) workerlet local benchmark container image.
# Packages official workerlet Linux release binaries (manylinux_2_28 linux-gnu on
# v0.5.0+, or static linux-musl on historical v0.4.x), bench/loadgen,
# bench/cold-start, the exact pinned reference runtimes from
# docs/reference/benchmarks.md, and bench/bench.py as ENTRYPOINT.
#
# Build (after extracting a workerlet Linux release archive into sdk-stage/):
#   docker build --build-arg WORKERLET_SDK_DIR=sdk-stage --build-arg WORKERLET_SDK_LIBC=gnu \
#     -f bench/Dockerfile -t workerlet-bench .
# Run:
#   docker run --rm --privileged --cgroupns=private workerlet-bench

ARG WORKERLET_SDK_DIR=sdk-stage
ARG WORKERLET_SDK_LIBC=musl
ARG NODE_VERSION=26.15.1
ARG BUN_VERSION=1.5.0
ARG DENO_VERSION=2.9.10
ARG WORKERD_VERSION=v1.20261217.1

FROM golang:1.24-alpine AS builder-loadgen
WORKDIR /src/bench/loadgen
COPY bench/loadgen/ ./
RUN CGO_ENABLED=0 go build -trimpath -ldflags="-s -w" -o /out/loadgen .

FROM alpine:3.24 AS builder-workerlet-musl
ARG WORKERLET_SDK_DIR
RUN apk add --no-cache build-base
COPY ${WORKERLET_SDK_DIR}/ /sdk/
COPY bench/cold-start.cc bench/cold_start_measurement.h /src/bench/
RUN mkdir -p /out \
    && cp /sdk/bin/workerlet /sdk/bin/workerlet-core /sdk/bin/workerlet-compile /out/ \
    && if [ -x /sdk/bin/cold-start ]; then \
         cp /sdk/bin/cold-start /out/cold-start; \
       else \
         g++ -std=c++20 -O2 -flto=auto -static \
           -I/sdk/include -I/src/bench \
           /src/bench/cold-start.cc /sdk/lib/libworkerlet_runtime.a \
           -lpthread -o /out/cold-start; \
       fi \
    && chmod 0755 /out/workerlet /out/workerlet-core /out/workerlet-compile /out/cold-start

FROM ubuntu:22.04 AS builder-workerlet-gnu
ARG WORKERLET_SDK_DIR
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
    && apt-get install -y --no-install-recommends build-essential \
    && rm -rf /var/lib/apt/lists/*
COPY ${WORKERLET_SDK_DIR}/ /sdk/
COPY bench/cold-start.cc bench/cold_start_measurement.h /src/bench/
RUN mkdir -p /out \
    && cp /sdk/bin/workerlet /sdk/bin/workerlet-core /sdk/bin/workerlet-compile /out/ \
    && if [ -x /sdk/bin/cold-start ]; then \
         cp /sdk/bin/cold-start /out/cold-start; \
       else \
         g++ -std=c++20 -O2 -static-libstdc++ -static-libgcc \
           -I/sdk/include -I/src/bench \
           /src/bench/cold-start.cc /sdk/lib/libworkerlet_runtime.a \
           -lpthread -o /out/cold-start; \
       fi \
    && chmod 0755 /out/workerlet /out/workerlet-core /out/workerlet-compile /out/cold-start

FROM builder-workerlet-${WORKERLET_SDK_LIBC} AS builder-workerlet

FROM ubuntu:22.04 AS runtime
ARG TARGETARCH
ARG NODE_VERSION
ARG BUN_VERSION
ARG DENO_VERSION
ARG WORKERD_VERSION

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
         ca-certificates curl gzip libatomic1 libstdc++6 procps python3 unzip xz-utils \
    && rm -rf /var/lib/apt/lists/* \
    && case "${TARGETARCH}" in \
         amd64) \
           NODE_ARCH="x64"; \
           BUN_ARCH="x64"; \
           DENO_ARCH="x86_64"; \
           WORKERD_ARCH="64"; \
           ;; \
         arm64) \
           NODE_ARCH="arm64"; \
           BUN_ARCH="aarch64"; \
           DENO_ARCH="aarch64"; \
           WORKERD_ARCH="arm64"; \
           ;; \
         *) echo "Unsupported TARGETARCH: ${TARGETARCH}" >&2; exit 1 ;; \
       esac \
    && curl -fsSL "https://nodejs.org/dist/v${NODE_VERSION}/node-v${NODE_VERSION}-linux-${NODE_ARCH}.tar.xz" \
         | tar -xJ --strip-components=1 -C /usr/local "node-v${NODE_VERSION}-linux-${NODE_ARCH}/bin/node" \
    && curl -fsSL -o /tmp/bun.zip \
         "https://github.com/oven-sh/bun/releases/download/bun-v${BUN_VERSION}/bun-linux-${BUN_ARCH}.zip" \
    && unzip -q -j /tmp/bun.zip "*/bun" -d /usr/local/bin \
    && chmod 0755 /usr/local/bin/bun \
    && rm -f /tmp/bun.zip \
    && curl -fsSL -o /tmp/deno.zip \
         "https://github.com/denoland/deno/releases/download/v${DENO_VERSION}/deno-${DENO_ARCH}-unknown-linux-gnu.zip" \
    && unzip -q -o /tmp/deno.zip deno -d /usr/local/bin \
    && chmod 0755 /usr/local/bin/deno \
    && rm -f /tmp/deno.zip \
    && curl -fsSL "https://github.com/cloudflare/workerd/releases/download/${WORKERD_VERSION}/workerd-linux-${WORKERD_ARCH}.gz" \
         | gunzip > /usr/local/bin/workerd \
    && chmod 0755 /usr/local/bin/workerd \
    && node --version && bun --version && deno --version && workerd --version \
    && if [ ! -s /etc/machine-id ]; then \
         printf '00000000000000000000000000000000\n' > /etc/machine-id; \
       fi

COPY --from=builder-loadgen /out/loadgen /usr/local/bin/loadgen
COPY --from=builder-workerlet /out/workerlet /out/workerlet-core /out/workerlet-compile /out/cold-start /usr/local/bin/

WORKDIR /opt/workerlet-bench
COPY bench/*.py bench/*.sh bench/cold-start.cc bench/cold_start_measurement.h /opt/workerlet-bench/bench/
COPY bench/bench-apps /opt/workerlet-bench/bench/bench-apps
RUN mkdir -p /opt/workerlet-bench/bench/results \
    && chmod +x /opt/workerlet-bench/bench/bench.py /opt/workerlet-bench/bench/*.sh

ENV WORKERLET_BENCH_BIN_DIR=/usr/local/bin
ENV WORKERLET_MANAGED=1
ENV WORKERLET_STRICT=1

LABEL org.opencontainers.image.source="https://github.com/rowanellis-113/workerlet" \
      org.opencontainers.image.description="workerlet reproducible multi-stack Linux benchmark runner (--observation mode)" \
      org.opencontainers.image.licenses="Apache-2.0"

ENTRYPOINT ["python3", "-B", "/opt/workerlet-bench/bench/bench.py"]
CMD ["--quick"]
