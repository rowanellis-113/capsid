# syntax=docker/dockerfile:1.7
# Multi-arch (linux/amd64, linux/arm64) Capsid developer & CDP debugger image.
# Runtime base: Ubuntu 22.04 LTS (glibc 2.35).
# Built with -DCAPSID_ENABLE_DEBUGGER=ON so --inspect, --inspect-brk, and
# --inspect-wait work out of the box without compiling Capsid from source.
#
# Build locally from a clean checkout:
#   docker build -f docker/Dockerfile -t capsid:local .
#
# Run locally with Chrome DevTools attached over host loopback:
#   # Linux --network=host (loopback-only, no relay needed):
#   docker run --rm -it --network=host -u "$(id -u):$(id -g)" \
#     -v "$PWD:/app:ro" \
#     ghcr.io/rowanellis-113/capsid:latest \
#     --app-dir /app --listen 127.0.0.1:8080 --strict-sandbox off --inspect-brk on
#
#   # macOS / Windows Docker Desktop or isolated bridge container (opt-in relay):
#   docker run --rm -it \
#     -e CAPSID_CONTAINER_INSPECT_BRIDGE=1 \
#     -p 127.0.0.1:8080:8080 -p 127.0.0.1:9229:9229 \
#     -v "$PWD:/app:ro" \
#     ghcr.io/rowanellis-113/capsid:latest \
#     --app-dir /app --listen 0.0.0.0:8080 --strict-sandbox off --inspect-brk on

ARG OPENSSL_VERSION=3.5.10
ARG OPENSSL_SHA256=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
ARG CARES_COMMIT=bc91829cce983a35ec01f5dbc05465858a3df469
ARG CARES_SHA256=35a5dea65375c6050695cbea5c670f13f215af13c06b9d3918b99ac7a8ea9fa7

FROM alpine:3.24 AS builder
ARG OPENSSL_VERSION
ARG OPENSSL_SHA256
ARG CARES_COMMIT
ARG CARES_SHA256
ARG BUILD_JOBS=2

RUN apk add --no-cache \
        build-base cmake ninja linux-headers \
        nodejs npm git perl python3 binutils curl \
        boost-dev boost1.84-static

WORKDIR /src
COPY . /src

RUN git config --global --add safe.directory "*" \
    && mkdir -p /opt/capsid-providers/share \
    && cd /tmp \
    && printf '%s  openssl-%s.tar.gz\n' "${OPENSSL_SHA256}" "${OPENSSL_VERSION}" > openssl.sha256 \
    && curl -fsSL --retry 3 -o "openssl-${OPENSSL_VERSION}.tar.gz" \
         "https://www.openssl.org/source/openssl-${OPENSSL_VERSION}.tar.gz" \
    && sha256sum -c openssl.sha256 \
    && tar -xzf "openssl-${OPENSSL_VERSION}.tar.gz" \
    && cd "openssl-${OPENSSL_VERSION}" \
    && python3 /src/tools/apply-native-provider-patches.py \
         --provider openssl --source "$PWD" > /tmp/openssl-source.json \
    && ./config --prefix=/opt/capsid-providers --openssldir=/opt/capsid-providers no-shared no-tests \
    && make -j"${BUILD_JOBS}" \
    && make install_sw \
    && python3 /src/tools/record-native-provider-install.py \
         --provider openssl \
         --preparation-report /tmp/openssl-source.json \
         --prefix /opt/capsid-providers \
         --output /opt/capsid-providers/share/capsid-provider-openssl.json \
    && cd /tmp \
    && printf '%s  capsid-cares.tar.gz\n' "${CARES_SHA256}" > cares.sha256 \
    && curl -fsSL --retry 3 -o capsid-cares.tar.gz \
         "https://codeload.github.com/c-ares/c-ares/tar.gz/${CARES_COMMIT}" \
    && sha256sum -c cares.sha256 \
    && tar -xzf capsid-cares.tar.gz \
    && python3 /src/tools/apply-native-provider-patches.py \
         --provider cares --source "/tmp/c-ares-${CARES_COMMIT}" > /tmp/cares-source.json \
    && cmake -S "/tmp/c-ares-${CARES_COMMIT}" -B /tmp/cares-build -G Ninja \
         -DCMAKE_BUILD_TYPE=Release \
         -DCMAKE_INSTALL_PREFIX=/opt/capsid-providers \
         -DCARES_STATIC=ON -DCARES_SHARED=OFF \
         -DCARES_BUILD_TESTS=OFF -DCARES_BUILD_TOOLS=OFF \
    && cmake --build /tmp/cares-build --parallel "${BUILD_JOBS}" \
    && cmake --install /tmp/cares-build \
    && python3 /src/tools/record-native-provider-install.py \
         --provider cares \
         --preparation-report /tmp/cares-source.json \
         --prefix /opt/capsid-providers \
         --output /opt/capsid-providers/share/capsid-provider-cares.json \
    && cd /src \
    && if [ ! -x node_modules/.bin/esbuild ]; then npm ci --ignore-scripts; fi \
    && cmake -S . -B /tmp/capsid-build -G Ninja \
         -DCMAKE_BUILD_TYPE=Release \
         -DCAPSID_BUILD_HOST=ON \
         -DCAPSID_BUILD_WORKER=ON \
         -DCAPSID_ENABLE_DEBUGGER=ON \
         -DCAPSID_BUILD_BENCH_TOOLS=OFF \
         -DBUILD_TESTING=OFF \
         -DCMAKE_EXE_LINKER_FLAGS="-static" \
         -DCMAKE_PREFIX_PATH=/opt/capsid-providers \
         -DCAPSID_OPENSSL_PROVIDER_REPORT=/opt/capsid-providers/share/capsid-provider-openssl.json \
         -DCAPSID_CARES_PROVIDER_REPORT=/opt/capsid-providers/share/capsid-provider-cares.json \
    && cmake --build /tmp/capsid-build --parallel "${BUILD_JOBS}" \
    && mkdir -p /out \
    && cp /tmp/capsid-build/capsid-host \
          /tmp/capsid-build/capsid-worker \
          /tmp/capsid-build/capsid-bytecode-compile \
          /out/ \
    && chmod 0755 /out/capsid-host /out/capsid-worker /out/capsid-bytecode-compile

FROM ubuntu:22.04 AS runtime

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
         ca-certificates curl iproute2 socat \
    && rm -rf /var/lib/apt/lists/* \
    && if [ ! -s /etc/machine-id ]; then \
         printf '00000000000000000000000000000000\n' > /etc/machine-id; \
       fi

COPY --from=builder /out/capsid-host /out/capsid-worker /out/capsid-bytecode-compile /usr/local/bin/
COPY docker/capsid-entrypoint.sh /usr/local/bin/capsid-entrypoint.sh
RUN chmod 0755 /usr/local/bin/capsid-entrypoint.sh \
    && capsid-host --version \
    && capsid-bytecode-compile --print-compatibility-id

WORKDIR /app
EXPOSE 8080 9229

LABEL org.opencontainers.image.source="https://github.com/rowanellis-113/capsid" \
      org.opencontainers.image.description="Capsid Ubuntu 22.04 multi-arch developer & CDP debugger image (CAPSID_ENABLE_DEBUGGER=ON)" \
      org.opencontainers.image.licenses="Apache-2.0"

ENTRYPOINT ["/usr/local/bin/capsid-entrypoint.sh"]
CMD ["--help"]
