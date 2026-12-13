# Multi-stage production build for Dibyt Server Daemon
# Stage 1: Build environment
FROM ubuntu:22.04 AS builder

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    cmake \
    ninja-build \
    gcc-12 \
    g++-12 \
    ca-certificates \
    libssl-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /build

COPY . .

RUN cmake -B build -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=gcc-12 \
    -DCMAKE_CXX_COMPILER=g++-12 \
    -DDIBYT_BUILD_TESTS=OFF \
    -DDIBYT_REQUIRE_TLS=ON \
    -DDIBYT_VERSION_SUFFIX= \
    && cmake --build build --target dibyt-server dibyt

# Stage 2: Runtime environment
FROM ubuntu:22.04 AS runtime

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    libssl3 \
    && rm -rf /var/lib/apt/lists/*

# Create dedicated non-root system user and group (UID 10001)
RUN groupadd --system --gid 10001 dibyt && \
    useradd --system --uid 10001 --gid dibyt --create-home --home-dir /var/lib/dibyt dibyt

# Prepare persistent state directories with non-root ownership
RUN mkdir -p /var/lib/dibyt/data /var/lib/dibyt/staging /etc/dibyt /srv/files && \
    chown -R dibyt:dibyt /var/lib/dibyt

# Copy compiled binaries from builder stage
COPY --from=builder /build/build/dibyt-server /usr/local/bin/dibyt-server
COPY --from=builder /build/build/dibyt /usr/local/bin/dibyt

USER dibyt:dibyt
WORKDIR /var/lib/dibyt

# Data plane (DFP/1 inside TLS 1.3). The TLS key and certificate are created on first
# start next to the database (data/tls/) and kept in the volume.
EXPOSE 9080

VOLUME ["/var/lib/dibyt"]

# Inside a container the server must listen on all interfaces; publish the port
# only where it is needed. An access token is required (DIBYT_ACCESS_TOKEN or
# DIBYT_TOKEN_FILE), otherwise the server refuses to start.
ENV DIBYT_DATA_BIND_ADDRESS=0.0.0.0 \
    DIBYT_DATA_PORT=9080 \
    DIBYT_DB_PATH=/var/lib/dibyt/data/state.db

# Healthy when the data port accepts a TCP connection.
HEALTHCHECK --interval=10s --timeout=3s --start-period=10s --retries=3 \
    CMD ["bash", "-c", "exec 3<>/dev/tcp/127.0.0.1/${DIBYT_DATA_PORT}"]

ENTRYPOINT ["/usr/local/bin/dibyt-server"]
