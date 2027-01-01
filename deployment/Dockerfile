# syntax=docker/dockerfile:1
# DS923+ target: linux/amd64. Pin the reviewed bookworm-slim AMD64 manifest.
ARG DEBIAN_BASE=debian:bookworm-slim@sha256:a3bba7dc7dbcc1f37c2856c51fc9a7fac96608f50cb87b1b4e4d8b8c85ae988e

FROM ${DEBIAN_BASE} AS build
ARG DEBIAN_FRONTEND=noninteractive
ARG BUILD_JOBS=2
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    ca-certificates \
    cmake \
    liblmdb-dev \
    nlohmann-json3-dev \
    libssl-dev \
    pkg-config \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
# Use an out-of-context build tree so legacy builders that ignore
# Dockerfile.dockerignore cannot reuse a host's build/ CMake cache.
RUN cmake -S . -B /tmp/filededup-build \
      -DCMAKE_BUILD_TYPE=Release \
      -DBUILD_TESTING=OFF \
    && cmake --build /tmp/filededup-build --parallel "${BUILD_JOBS}" \
    && cmake --install /tmp/filededup-build --prefix /usr/local --strip

FROM ${DEBIAN_BASE} AS runtime
ARG DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    ffmpeg \
    libimage-exiftool-perl \
    liblmdb0 \
    libssl3 \
    lmdb-utils \
    python3 \
    python3-lmdb \
    python3-pil \
    python3-tabulate \
    tzdata \
    util-linux \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /usr/local/ /usr/local/
COPY deployment/filededup-entrypoint.sh /usr/local/bin/filededup-entrypoint
COPY deployment/backup_catalog.sh /usr/local/bin/filededup-backup-catalog
RUN chmod 0755 \
      /usr/local/bin/filededup-entrypoint \
      /usr/local/bin/filededup-backup-catalog \
    && filededup --help >/dev/null \
    && display_metadata.py --help >/dev/null \
    && list_duplicates.py --help >/dev/null \
    && progress_server.py --help >/dev/null
ENV HOME=/tmp \
    PYTHONDONTWRITEBYTECODE=1 \
    PYTHONUNBUFFERED=1 \
    TMPDIR=/tmp
WORKDIR /work
USER 65532:65532
ENTRYPOINT ["/usr/local/bin/filededup-entrypoint"]
CMD ["filededup", "--help"]
