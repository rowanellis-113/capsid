# syntax=docker/dockerfile:1.7
# Multi-arch (linux/amd64, linux/arm64) workerlet developer & CDP debugger image.
# Builder: manylinux_2_28 (glibc <= 2.28, GCC 14 native ASM VM, static C++/OpenSSL/c-ares/Boost).
# Runtime base: Ubuntu 22.04 LTS (glibc 2.35).
# Built with -DWORKERLET_ENABLE_DEBUGGER=ON so --inspect, --inspect-brk, and
# --inspect-wait work out of the box without compiling workerlet from source.
#
# Build locally from a clean checkout:
#   docker build -f docker/Dockerfile -t workerlet:local .
#
# Run locally with Chrome DevTools attached over host loopback:
#   # Linux --network=host (loopback-only, no relay needed):
#   docker run --rm -it --network=host -u "$(id -u):$(id -g)" \
#     -v "$PWD:/app:ro" \
#     ghcr.io/rowanellis-113/workerlet:latest \
#     --app-dir /app --listen 127.0.0.1:8080 --strict-sandbox off --inspect-brk on
#
#   # macOS / Windows Docker Desktop or dedicated Linux bridge (opt-in relay):
#   docker network create workerlet-dev 2>/dev/null || true
#   docker run --rm -it --network workerlet-dev \
#     -e WORKERLET_CONTAINER_INSPECT_BRIDGE=1 \
#     -p 127.0.0.1:8080:8080 -p 127.0.0.1:9229:9229 \
#     -v "$PWD:/app:ro" \
#     ghcr.io/rowanellis-113/workerlet:latest \
#     --app-dir /app --listen 0.0.0.0:8080 --strict-sandbox off --inspect-brk on

ARG OPENSSL_VERSION=3.5.10
ARG OPENSSL_SHA256=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
ARG CARES_COMMIT=bc91829cce983a35ec01f5dbc05465858a3df469
ARG CARES_SHA256=35a5dea65375c6050695cbea5c670f13f215af13c06b9d3918b99ac7a8ea9fa7
ARG BOOST_VERSION=1.87.0
ARG BOOST_TAG=boost_1_87_0
ARG BOOST_SHA256=f55c340aa49763b1925ccf02b2e83f35fdcf634c9d5164a2acb87540173c741d
ARG NODE_BUILD_VERSION=24.14.0

FROM quay.io/pypa/manylinux_2_28_x86_64 AS builder-base-amd64
FROM quay.io/pypa/manylinux_2_28_aarch64 AS builder-base-arm64

FROM builder-base-${TARGETARCH} AS builder
ARG TARGETARCH
ARG NODE_BUILD_VERSION
ARG OPENSSL_VERSION
ARG OPENSSL_SHA256
ARG CARES_COMMIT
ARG CARES_SHA256
ARG BOOST_VERSION
ARG BOOST_TAG
ARG BOOST_SHA256
ARG BUILD_JOBS=2

ENV PATH="/opt/node/bin:/opt/python/cp312-cp312/bin:${PATH}"

# Layer 1: System build tools and pinned Node.js runtime (cached across source edits).
RUN set -eux; \
    dnf install -y perl-core; \
    if ! command -v cmake >/dev/null 2>&1; then dnf install -y cmake; fi; \
    if ! command -v ninja >/dev/null 2>&1; then dnf --enablerepo=powertools install -y ninja-build; fi; \
    dnf clean all; \
    case "${TARGETARCH}" in \
      amd64) NODE_ARCH="x64" ;; \
      arm64) NODE_ARCH="arm64" ;; \
      *) echo "Unsupported TARGETARCH: ${TARGETARCH}" >&2; exit 1 ;; \
    esac; \
    mkdir -p /opt/node /opt/workerlet-providers/include /opt/workerlet-providers/lib /opt/workerlet-providers/share; \
    curl -fsSL --retry 3 "https://nodejs.org/dist/v${NODE_BUILD_VERSION}/node-v${NODE_BUILD_VERSION}-linux-${NODE_ARCH}.tar.xz" \
      | tar -xJ --strip-components=1 -C /opt/node; \
    git config --global --add safe.directory "*"

# Layer 2: Qualified static native providers (OpenSSL, c-ares, Boost headers).
# Rebuilds only when provider versions, patches, or preparation scripts change.
COPY patches/native-providers/ /opt/provider-prep/patches/native-providers/
COPY tools/apply-native-provider-patches.py tools/record-native-provider-install.py /opt/provider-prep/tools/
RUN set -eux; \
    cd /tmp; \
    printf '%s  openssl-%s.tar.gz\n' "${OPENSSL_SHA256}" "${OPENSSL_VERSION}" > openssl.sha256; \
    curl -fsSL --retry 3 -o "openssl-${OPENSSL_VERSION}.tar.gz" \
      "https://www.openssl.org/source/openssl-${OPENSSL_VERSION}.tar.gz"; \
    sha256sum -c openssl.sha256; \
    tar -xzf "openssl-${OPENSSL_VERSION}.tar.gz"; \
    cd "openssl-${OPENSSL_VERSION}"; \
    python3 /opt/provider-prep/tools/apply-native-provider-patches.py \
      --provider openssl --source "$PWD" > /tmp/openssl-source.json; \
    ./config --prefix=/opt/workerlet-providers --openssldir=/opt/workerlet-providers --libdir=lib no-shared no-tests; \
    make -j"${BUILD_JOBS}"; \
    make install_sw; \
    python3 /opt/provider-prep/tools/record-native-provider-install.py \
      --provider openssl \
      --preparation-report /tmp/openssl-source.json \
      --prefix /opt/workerlet-providers \
      --output /opt/workerlet-providers/share/workerlet-provider-openssl.json; \
    cd /tmp; \
    printf '%s  workerlet-cares.tar.gz\n' "${CARES_SHA256}" > cares.sha256; \
    curl -fsSL --retry 3 -o workerlet-cares.tar.gz \
      "https://codeload.github.com/c-ares/c-ares/tar.gz/${CARES_COMMIT}"; \
    sha256sum -c cares.sha256; \
    tar -xzf workerlet-cares.tar.gz; \
    python3 /opt/provider-prep/tools/apply-native-provider-patches.py \
      --provider cares --source "/tmp/c-ares-${CARES_COMMIT}" > /tmp/cares-source.json; \
    cmake -S "/tmp/c-ares-${CARES_COMMIT}" -B /tmp/cares-build -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX=/opt/workerlet-providers \
      -DCMAKE_INSTALL_LIBDIR=lib \
      -DCARES_STATIC=ON -DCARES_SHARED=OFF \
      -DCARES_BUILD_TESTS=OFF -DCARES_BUILD_TOOLS=OFF; \
    cmake --build /tmp/cares-build --parallel "${BUILD_JOBS}"; \
    cmake --install /tmp/cares-build; \
    python3 /opt/provider-prep/tools/record-native-provider-install.py \
      --provider cares \
      --preparation-report /tmp/cares-source.json \
      --prefix /opt/workerlet-providers \
      --output /opt/workerlet-providers/share/workerlet-provider-cares.json; \
    cd /tmp; \
    printf '%s  %s.tar.gz\n' "${BOOST_SHA256}" "${BOOST_TAG}" > boost.sha256; \
    curl -fsSL --retry 3 -o "${BOOST_TAG}.tar.gz" \
      "https://archives.boost.io/release/${BOOST_VERSION}/source/${BOOST_TAG}.tar.gz"; \
    sha256sum -c boost.sha256; \
    tar -xzf "${BOOST_TAG}.tar.gz" "${BOOST_TAG}/boost"; \
    rm -rf /opt/workerlet-providers/include/boost; \
    mv "${BOOST_TAG}/boost" /opt/workerlet-providers/include/boost; \
    mkdir -p "/opt/workerlet-providers/lib/cmake/Boost-${BOOST_VERSION}"; \
    printf 'set(PACKAGE_VERSION "%s")\nif(PACKAGE_VERSION VERSION_LESS PACKAGE_FIND_VERSION)\n  set(PACKAGE_VERSION_COMPATIBLE FALSE)\nelse()\n  set(PACKAGE_VERSION_COMPATIBLE TRUE)\nendif()\n' "${BOOST_VERSION}" \
      > "/opt/workerlet-providers/lib/cmake/Boost-${BOOST_VERSION}/BoostConfigVersion.cmake"; \
    printf 'set(Boost_VERSION "%s")\nset(Boost_VERSION_STRING "%s")\nset(Boost_INCLUDE_DIRS "/opt/workerlet-providers/include")\nif(NOT TARGET Boost::headers)\n  add_library(Boost::headers INTERFACE IMPORTED)\n  set_target_properties(Boost::headers PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "/opt/workerlet-providers/include")\nendif()\nif(NOT TARGET Boost::system)\n  add_library(Boost::system INTERFACE IMPORTED)\n  set_target_properties(Boost::system PROPERTIES INTERFACE_LINK_LIBRARIES Boost::headers INTERFACE_INCLUDE_DIRECTORIES "/opt/workerlet-providers/include")\nendif()\nset(Boost_FOUND TRUE)\nset(Boost_system_FOUND TRUE)\n' "${BOOST_VERSION}" "${BOOST_VERSION}" \
      > "/opt/workerlet-providers/lib/cmake/Boost-${BOOST_VERSION}/BoostConfig.cmake"; \
    rm -rf /tmp/openssl* /tmp/c-ares* /tmp/cares* /tmp/workerlet-cares* /tmp/boost* "/tmp/${BOOST_TAG}"* /opt/provider-prep

# Layer 3: JS bundling dependencies (rebuilds only when package*.json changes).
WORKDIR /src
COPY package.json package-lock.json /src/
RUN set -eux; \
    npm ci --ignore-scripts; \
    npm cache clean --force

# Layer 4: workerlet source checkout and CMake/Ninja build.
COPY . /src
RUN set -eux; \
    cmake -S . -B /tmp/workerlet-build -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DWORKERLET_BUILD_HOST=ON \
      -DWORKERLET_BUILD_WORKER=ON \
      -DWORKERLET_ENABLE_DEBUGGER=ON \
      -DWORKERLET_BUILD_BENCH_TOOLS=OFF \
      -DBUILD_TESTING=OFF \
      -DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ -static-libgcc" \
      -DCMAKE_PREFIX_PATH=/opt/workerlet-providers \
      -DWORKERLET_OPENSSL_PROVIDER_REPORT=/opt/workerlet-providers/share/workerlet-provider-openssl.json \
      -DWORKERLET_CARES_PROVIDER_REPORT=/opt/workerlet-providers/share/workerlet-provider-cares.json; \
    cmake --build /tmp/workerlet-build --parallel "${BUILD_JOBS}"; \
    mkdir -p /out; \
    cp /tmp/workerlet-build/workerlet \
       /tmp/workerlet-build/workerlet-core \
       /tmp/workerlet-build/workerlet-compile \
       /out/; \
    chmod 0755 /out/workerlet /out/workerlet-core /out/workerlet-compile; \
    rm -rf /tmp/workerlet-build

FROM ubuntu:22.04 AS runtime

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
         ca-certificates curl iproute2 socat \
    && rm -rf /var/lib/apt/lists/* \
    && if [ ! -s /etc/machine-id ]; then \
         printf '00000000000000000000000000000000\n' > /etc/machine-id; \
       fi

COPY --from=builder /out/workerlet /out/workerlet-core /out/workerlet-compile /usr/local/bin/
COPY docker/workerlet-entrypoint.sh /usr/local/bin/workerlet-entrypoint.sh
RUN chmod 0755 /usr/local/bin/workerlet-entrypoint.sh \
    && workerlet --version \
    && workerlet-compile --print-compatibility-id

WORKDIR /app
EXPOSE 8080 9229

LABEL org.opencontainers.image.source="https://github.com/rowanellis-113/workerlet" \
      org.opencontainers.image.description="workerlet Ubuntu 22.04 multi-arch developer & CDP debugger image (manylinux_2_28 glibc binaries, WORKERLET_ENABLE_DEBUGGER=ON)" \
      org.opencontainers.image.licenses="Apache-2.0"

ENTRYPOINT ["/usr/local/bin/workerlet-entrypoint.sh"]
CMD ["--help"]
