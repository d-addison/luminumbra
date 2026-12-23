# Build from the repository root on linux/amd64. The Python floor differs from
# Noble's system interpreter. Both base manifests are pinned for that platform.
FROM python:3.10-slim-bookworm@sha256:db6ee5170ebce0f4d165af242e8e77addc08bd9ffc37e8b1815752cf027aa4f8 AS bootstrap
# Keep the hosted runner's PowerShell-dependent CTest registrations without
# adding a third-party apt source. The package version is also in apt.lock.
ADD --checksum=sha256:81a5a944702b116ea74c88b01ba5f1f46b1cd7c42c36d85e1bae90de1230b4d1 --chmod=0644 \
    https://github.com/PowerShell/PowerShell/releases/download/v7.6.10/powershell_7.6.10-1.deb_amd64.deb /powershell.deb

FROM ubuntu:24.04@sha256:2cdbdced2e493da98397988c0b9d4da21e8d4e4294a9bda51ee17d2df95e246a

WORKDIR /opt/ci
COPY tools/ci/image/ubuntu.list tools/ci/image/apt.lock ./
# The minimal Ubuntu rootfs has the archive keyring but no TLS root bundle.
RUN --mount=type=bind,from=bootstrap,source=/etc/ssl/certs/ca-certificates.crt,target=/tmp/roots.crt \
    --mount=type=bind,from=bootstrap,source=/powershell.deb,target=/tmp/powershell.deb \
    set -eu; \
    apt_snapshot() { apt-get -o Dir::Etc::sourcelist=/opt/ci/ubuntu.list \
        -o Dir::Etc::sourceparts=- -o Acquire::https::CaInfo=/tmp/roots.crt \
        -o Acquire::Retries=3 -o APT::Update::Error-Mode=any "$@"; }; \
    apt_snapshot update; \
    DEBIAN_FRONTEND=noninteractive apt_snapshot install -y --no-install-recommends $(cat apt.lock) /tmp/powershell.deb; \
    rm -rf /var/lib/apt/lists/*

COPY --from=bootstrap /usr/local/ /opt/floor/
COPY tools/ci/packages/pip/ pip/
RUN set -eu; \
    for env in contracts requirements-sbom floor; do \
        if [ "$env" != floor ]; then python3 -m venv "/opt/$env"; fi; \
        "/opt/$env/bin/python" -I -B -m pip --disable-pip-version-check --no-cache-dir \
            install --only-binary=:all: --require-hashes -r "pip/$env.txt"; \
    done

# One snapshot covers core, GNS/Tracy and Diligent. Keep the Git metadata
# required by offline_deps.verify and the separately verified source packs.
COPY tools/ci/offline_deps.py tools/ci/path_safety.py tools/ci/jolt_startup.py tools/ci/dependency_outage.py tools/ci/
COPY tools/ci/dependency_source.py tools/ci/
COPY vendor/CMakeLists.txt vendor/
COPY vendor/basisu/basisu-v1_60-source.json vendor/basisu/
COPY vendor/rmlui/rmlui-6.1-source.json vendor/rmlui/
COPY cmake/diligent.cmake cmake/tracy.cmake cmake/jolt_startup.cmake cmake/
COPY cmake/patches/jolt-startup.* cmake/patches/
COPY src/luminumbra_common/CMakeLists.txt src/luminumbra_common/
RUN python3 -I -B tools/ci/offline_deps.py snapshot --profile all --cache /opt/ci/sources --lock /opt/ci/lock.json
