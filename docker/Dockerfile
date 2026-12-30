# FIDENNE Core headless image (linux/amd64, linux/arm64). Build with docker/build-image.sh.
# No "# syntax=" line on purpose: the built-in BuildKit frontend is enough, and it
# avoids pulling docker/dockerfile from Docker Hub (rate-limited for anonymous pulls).
ARG BASE_IMAGE=ubuntu:24.04

FROM ${BASE_IMAGE} AS build
ARG DEBIAN_FRONTEND=noninteractive
ARG APT_SNAPSHOT=
RUN if [ -n "$APT_SNAPSHOT" ]; then rm -f /etc/apt/sources.list.d/ubuntu.sources; for suite in noble noble-updates noble-security; do echo "deb [signed-by=/usr/share/keyrings/ubuntu-archive-keyring.gpg] https://snapshot.ubuntu.com/ubuntu/${APT_SNAPSHOT}/ $suite main universe"; done > /etc/apt/sources.list; fi && apt-get update && apt-get install -y --no-install-recommends \
      build-essential cmake pkg-config ca-certificates \
      libssl-dev libsqlite3-dev zlib1g-dev libflac-dev libopus-dev libogg-dev libopusenc-dev libopusfile-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY src ./src
COPY client ./client
COPY clientlib ./clientlib
COPY tests ./tests
COPY third_party ./third_party
ARG FIDENNE_TEST_HOOKS=OFF
RUN cmake -S . -B /build -DCMAKE_BUILD_TYPE=Release -DFIDENNE_TEST_HOOKS=${FIDENNE_TEST_HOOKS} -DFIDENNE_BUILD_TESTS=ON \
    && cmake --build /build -j"$(nproc)" \
    && /build/fidenne-unit-tests \
    && strip /build/fidenne-cored /build/fidenne-scan-worker /build/fidenne-core

FROM ${BASE_IMAGE}
ARG DEBIAN_FRONTEND=noninteractive
ARG APT_SNAPSHOT=
ARG SOURCE_URL=
ARG VERSION=0.2.0
ARG REVISION=
LABEL org.opencontainers.image.title="FIDENNE Core" \
      org.opencontainers.image.version="${VERSION}" \
      org.opencontainers.image.revision="${REVISION}" \
      org.opencontainers.image.licenses="GPL-3.0-only" \
      org.opencontainers.image.source="${SOURCE_URL}"
RUN if [ -n "$APT_SNAPSHOT" ]; then rm -f /etc/apt/sources.list.d/ubuntu.sources; for suite in noble noble-updates noble-security; do echo "deb [signed-by=/usr/share/keyrings/ubuntu-archive-keyring.gpg] https://snapshot.ubuntu.com/ubuntu/${APT_SNAPSHOT}/ $suite main universe"; done > /etc/apt/sources.list; fi && apt-get update && apt-get install -y --no-install-recommends \
      libssl3t64 libsqlite3-0 zlib1g libflac12t64 libopus0 libogg0 libopusenc0 \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /build/fidenne-cored /build/fidenne-scan-worker /build/fidenne-core /usr/local/bin/
COPY docker/entrypoint.sh /usr/local/bin/fidenne-entrypoint
COPY LICENSE NOTICE LICENSING.md CONTRIBUTING.md THIRD_PARTY_NOTICES.md /usr/share/doc/fidenne-core/
COPY LICENSES/Apache-2.0.txt LICENSES/GPL-3.0-only.txt /usr/share/doc/fidenne-core/LICENSES/
ENV FIDENNE_CONFIG_DIR=/config \
    FIDENNE_HOST_TYPE=docker \
    FIDENNE_LOG_STDERR=1
VOLUME ["/config"]
# Host networking is recommended so the core can see LAN and Tailscale
# interfaces; with bridge networking publish FIDENNE_PORT (default 19420).
EXPOSE 19420/tcp
HEALTHCHECK --interval=30s --timeout=5s --start-period=20s --retries=3 CMD ["fidenne-core", "status", "--quiet"]
ENTRYPOINT ["/usr/local/bin/fidenne-entrypoint"]
CMD ["fidenne-cored"]
