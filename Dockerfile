# syntax=docker/dockerfile:1

ARG WASMTIME_VERSION=v50.0.1

# -----------------------------------------------------------------------------
# Stage 1: Build whiskdb server & whisk CLI
# -----------------------------------------------------------------------------
FROM ubuntu:24.04 AS builder

ARG WASMTIME_VERSION
ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    cmake \
    curl \
    g++-14 \
    gcc-14 \
    git \
    libasio-dev \
    libsqlite3-dev \
    ninja-build \
    tar \
    xz-utils \
    && rm -rf /var/lib/apt/lists/*

# Install Wasmtime C API
RUN mkdir -p /opt/wasmtime \
    && curl -fsSL "https://github.com/bytecodealliance/wasmtime/releases/download/${WASMTIME_VERSION}/wasmtime-${WASMTIME_VERSION}-x86_64-linux-c-api.tar.xz" \
    | tar -xJ --strip-components=1 -C /opt/wasmtime

WORKDIR /src
COPY . .

RUN cmake -S . -B build/release -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=gcc-14 \
    -DCMAKE_CXX_COMPILER=g++-14 \
    -DWASMTIME_ROOT=/opt/wasmtime \
    && cmake --build build/release --target whiskdb whisk -j"$(nproc)" \
    && cmake --install build/release --prefix /usr/local

# -----------------------------------------------------------------------------
# Stage 2: Minimal runtime image
# -----------------------------------------------------------------------------
FROM ubuntu:24.04 AS runtime

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    libsqlite3-0 \
    && rm -rf /var/lib/apt/lists/*

# Copy binaries and shared Wasmtime library
COPY --from=builder /usr/local/bin/whiskdb /usr/local/bin/whiskdb
COPY --from=builder /usr/local/bin/whisk /usr/local/bin/whisk
COPY --from=builder /opt/wasmtime/lib/libwasmtime.so* /usr/local/lib/
RUN ldconfig

# Default configuration & non-root user
RUN useradd --system --home-dir /var/lib/whiskdb --create-home --shell /usr/sbin/nologin whiskdb \
    && mkdir -p /etc/whiskdb /var/lib/whiskdb/data \
    && chown -R whiskdb:whiskdb /var/lib/whiskdb

COPY --chown=whiskdb:whiskdb config.toml /etc/whiskdb/config.toml

USER whiskdb
WORKDIR /var/lib/whiskdb

EXPOSE 8080

VOLUME ["/var/lib/whiskdb/data"]

HEALTHCHECK --interval=10s --timeout=3s --start-period=5s --retries=3 \
    CMD ["whisk", "--host", "127.0.0.1", "--port", "8080", "ping"]

ENTRYPOINT ["whiskdb"]
CMD ["--config", "/etc/whiskdb/config.toml", "--host", "0.0.0.0", "--port", "8080", "--data-dir", "/var/lib/whiskdb/data"]
