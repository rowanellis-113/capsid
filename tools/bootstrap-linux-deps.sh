#!/usr/bin/env bash
# Build and install pinned native Host dependencies (static OpenSSL 3.5.10,
# static c-ares 1.34+, and header-only Boost 1.87.0 for Asio/Beast/System)
# into a self-contained prefix so Ubuntu 20.04 / 22.04 and other older Linux
# distributions can build workerlet from source without modifying system packages.
#
# Usage:
#   tools/bootstrap-linux-deps.sh --prefix "$HOME/.local/workerlet-deps"
#   cmake -S . -B build -G Ninja \
#     -DCMAKE_BUILD_TYPE=Release \
#     -DWORKERLET_BUILD_HOST=ON \
#     -DCMAKE_PREFIX_PATH="$HOME/.local/workerlet-deps"

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

OPENSSL_VERSION="3.5.10"
OPENSSL_URL="https://www.openssl.org/source/openssl-${OPENSSL_VERSION}.tar.gz"
OPENSSL_SHA256="809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03"

CARES_COMMIT="bc91829cce983a35ec01f5dbc05465858a3df469"
CARES_URL="https://codeload.github.com/c-ares/c-ares/tar.gz/${CARES_COMMIT}"
CARES_SHA256="35a5dea65375c6050695cbea5c670f13f215af13c06b9d3918b99ac7a8ea9fa7"

BOOST_VERSION="1.87.0"
BOOST_TAG="boost_1_87_0"
BOOST_URL="https://archives.boost.io/release/${BOOST_VERSION}/source/${BOOST_TAG}.tar.gz"
BOOST_SHA256="f55c340aa49763b1925ccf02b2e83f35fdcf634c9d5164a2acb87540173c741d"

PREFIX="${HOME}/.local/workerlet-deps"
JOBS="$(nproc 2>/dev/null || echo 2)"
WITH_BOOST=1
WITH_OPENSSL=1
WITH_CARES=1
WORK_DIR=""

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]

Builds and installs workerlet's pinned native C/C++ Host dependencies into a local
prefix (for Ubuntu 20.04, Ubuntu 22.04, Debian 11/12, or any distro whose
system OpenSSL, Boost, or c-ares packages are older than workerlet's minimums).

Options:
  --prefix DIR     Install prefix (default: \$HOME/.local/workerlet-deps)
  --jobs N         Parallel build jobs (default: nproc = ${JOBS})
  --skip-boost     Do not install Boost ${BOOST_VERSION} headers
  --skip-openssl   Do not build static OpenSSL ${OPENSSL_VERSION}
  --skip-cares     Do not build static c-ares (${CARES_COMMIT:0:12})
  -h, --help       Show this help text
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --prefix)
            PREFIX="$2"
            shift 2
            ;;
        --jobs)
            JOBS="$2"
            shift 2
            ;;
        --skip-boost)
            WITH_BOOST=0
            shift
            ;;
        --skip-openssl)
            WITH_OPENSSL=0
            shift
            ;;
        --skip-cares)
            WITH_CARES=0
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

for cmd in curl tar sha256sum cmake perl python3 make; do
    if ! command -v "${cmd}" >/dev/null 2>&1; then
        echo "Missing required host tool: ${cmd}" >&2
        exit 1
    fi
done

mkdir -p "${PREFIX}/include" "${PREFIX}/lib" "${PREFIX}/share"
PREFIX="$(cd "${PREFIX}" && pwd)"

WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/workerlet-deps-XXXXXX")"
trap 'rm -rf "${WORK_DIR}"' EXIT

download_and_verify() {
    local url="$1"
    local sha="$2"
    local dest="$3"
    echo "== Downloading $(basename "${dest}")"
    curl -fsSL --retry 3 --retry-delay 2 -o "${dest}" "${url}"
    printf '%s  %s\n' "${sha}" "${dest}" | sha256sum -c -
}

if [[ "${WITH_OPENSSL}" -eq 1 ]]; then
    if [[ -f "${PREFIX}/share/workerlet-provider-openssl.json" && -f "${PREFIX}/lib/libssl.a" ]] || \
       [[ -f "${PREFIX}/share/workerlet-provider-openssl.json" && -f "${PREFIX}/lib64/libssl.a" ]]; then
        echo "== OpenSSL ${OPENSSL_VERSION} already present in ${PREFIX}, skipping"
    else
        download_and_verify "${OPENSSL_URL}" "${OPENSSL_SHA256}" \
            "${WORK_DIR}/openssl-${OPENSSL_VERSION}.tar.gz"
        tar -xzf "${WORK_DIR}/openssl-${OPENSSL_VERSION}.tar.gz" -C "${WORK_DIR}"
        pushd "${WORK_DIR}/openssl-${OPENSSL_VERSION}" >/dev/null
        python3 "${REPO_ROOT}/tools/apply-native-provider-patches.py" \
            --provider openssl --source "${PWD}" > "${WORK_DIR}/openssl-source.json"
        ./config --prefix="${PREFIX}" --openssldir="${PREFIX}/ssl" --libdir=lib no-shared no-tests
        make -j"${JOBS}"
        make install_sw
        python3 "${REPO_ROOT}/tools/record-native-provider-install.py" \
            --provider openssl \
            --preparation-report "${WORK_DIR}/openssl-source.json" \
            --prefix "${PREFIX}" \
            --output "${PREFIX}/share/workerlet-provider-openssl.json"
        popd >/dev/null
    fi
fi

if [[ "${WITH_CARES}" -eq 1 ]]; then
    if [[ -f "${PREFIX}/share/workerlet-provider-cares.json" && -f "${PREFIX}/lib/libcares.a" ]]; then
        echo "== c-ares already present in ${PREFIX}, skipping"
    else
        download_and_verify "${CARES_URL}" "${CARES_SHA256}" "${WORK_DIR}/workerlet-cares.tar.gz"
        tar -xzf "${WORK_DIR}/workerlet-cares.tar.gz" -C "${WORK_DIR}"
        CARES_SRC="${WORK_DIR}/c-ares-${CARES_COMMIT}"
        python3 "${REPO_ROOT}/tools/apply-native-provider-patches.py" \
            --provider cares --source "${CARES_SRC}" > "${WORK_DIR}/cares-source.json"
        CARES_GEN_ARGS=()
        if command -v ninja >/dev/null 2>&1; then
            CARES_GEN_ARGS=(-G Ninja)
        fi
        cmake -S "${CARES_SRC}" -B "${WORK_DIR}/cares-build" "${CARES_GEN_ARGS[@]}" \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_INSTALL_PREFIX="${PREFIX}" \
            -DCMAKE_INSTALL_LIBDIR=lib \
            -DCARES_STATIC=ON -DCARES_SHARED=OFF \
            -DCARES_BUILD_TESTS=OFF -DCARES_BUILD_TOOLS=OFF
        cmake --build "${WORK_DIR}/cares-build" --parallel "${JOBS}"
        cmake --install "${WORK_DIR}/cares-build"
        python3 "${REPO_ROOT}/tools/record-native-provider-install.py" \
            --provider cares \
            --preparation-report "${WORK_DIR}/cares-source.json" \
            --prefix "${PREFIX}" \
            --output "${PREFIX}/share/workerlet-provider-cares.json"
    fi
fi

if [[ "${WITH_BOOST}" -eq 1 ]]; then
    if [[ -f "${PREFIX}/include/boost/beast/http.hpp" && -f "${PREFIX}/lib/cmake/Boost-${BOOST_VERSION}/BoostConfig.cmake" ]]; then
        echo "== Boost ${BOOST_VERSION} headers already present in ${PREFIX}, skipping"
    else
        download_and_verify "${BOOST_URL}" "${BOOST_SHA256}" "${WORK_DIR}/${BOOST_TAG}.tar.gz"
        echo "== Installing header-only Boost ${BOOST_VERSION} (Asio/Beast/System)"
        tar -xzf "${WORK_DIR}/${BOOST_TAG}.tar.gz" -C "${WORK_DIR}" "${BOOST_TAG}/boost"
        rm -rf "${PREFIX}/include/boost"
        mv "${WORK_DIR}/${BOOST_TAG}/boost" "${PREFIX}/include/boost"
        mkdir -p "${PREFIX}/lib/cmake/Boost-${BOOST_VERSION}"
        cat > "${PREFIX}/lib/cmake/Boost-${BOOST_VERSION}/BoostConfigVersion.cmake" <<EOF
set(PACKAGE_VERSION "${BOOST_VERSION}")
if(PACKAGE_VERSION VERSION_LESS PACKAGE_FIND_VERSION)
    set(PACKAGE_VERSION_COMPATIBLE FALSE)
else()
    set(PACKAGE_VERSION_COMPATIBLE TRUE)
    if(PACKAGE_FIND_VERSION STREQUAL PACKAGE_VERSION)
        set(PACKAGE_VERSION_EXACT TRUE)
    endif()
endif()
EOF
        cat > "${PREFIX}/lib/cmake/Boost-${BOOST_VERSION}/BoostConfig.cmake" <<'EOF'
set(Boost_VERSION "1.87.0")
set(Boost_VERSION_STRING "1.87.0")
set(Boost_VERSION_MAJOR 1)
set(Boost_VERSION_MINOR 87)
set(Boost_VERSION_PATCH 0)
get_filename_component(_workerlet_boost_prefix "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(Boost_INCLUDE_DIRS "${_workerlet_boost_prefix}/include")
if(NOT TARGET Boost::headers)
    add_library(Boost::headers INTERFACE IMPORTED)
    set_target_properties(Boost::headers PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${Boost_INCLUDE_DIRS}")
endif()
if(NOT TARGET Boost::system)
    add_library(Boost::system INTERFACE IMPORTED)
    set_target_properties(Boost::system PROPERTIES
        INTERFACE_LINK_LIBRARIES Boost::headers
        INTERFACE_INCLUDE_DIRECTORIES "${Boost_INCLUDE_DIRS}")
endif()
set(Boost_FOUND TRUE)
set(Boost_system_FOUND TRUE)
unset(_workerlet_boost_prefix)
EOF
    fi
fi

cat <<EOF

workerlet Linux native dependencies installed under: ${PREFIX}

Configure workerlet with:
  cmake -S . -B build-release -G Ninja \\
    -DCMAKE_BUILD_TYPE=Release \\
    -DWORKERLET_BUILD_HOST=ON \\
    -DBUILD_TESTING=OFF \\
    -DCMAKE_PREFIX_PATH="${PREFIX}"
EOF
