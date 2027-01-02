# Multi-stage build producing one small image per gateway component.
#
#   docker build --target core      -t otgate/core .
#   docker build --target connector -t otgate/connector .
#
# One image per component rather than one fat image: a Connector is meant to be
# deployed next to the endpoint, often on constrained plant hardware, and it has
# no business carrying the OPC UA server or the web UI.

# ---------------------------------------------------------------------------
# Build
# ---------------------------------------------------------------------------
FROM ubuntu:24.04 AS build

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \
        build-essential \
        cmake \
        ninja-build \
        git \
        pkg-config \
        python3 \
        libspdlog-dev \
        libfmt-dev \
        nlohmann-json3-dev \
        libyaml-cpp-dev \
        libssl-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src

# Copy the build system first so dependency resolution is cached independently
# of source edits.
COPY CMakeLists.txt CMakePresets.json VERSION vcpkg.json ./
COPY cmake/ ./cmake/
COPY tools/ ./tools/
COPY third_party/ ./third_party/

COPY libs/ ./libs/
COPY apps/ ./apps/
COPY drivers/ ./drivers/

RUN cmake -S . -B build -G Ninja \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DCMAKE_INSTALL_PREFIX=/opt/otgate \
        -DOTGATE_BUILD_TESTS=OFF \
        -DOTGATE_WARNINGS_AS_ERRORS=ON \
 && cmake --build build -j"$(nproc)" \
 && cmake --install build

# ---------------------------------------------------------------------------
# Runtime base
# ---------------------------------------------------------------------------
FROM ubuntu:24.04 AS runtime-base

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends \
        libspdlog1.12 \
        libfmt9 \
        libyaml-cpp0.8 \
        ca-certificates \
    && rm -rf /var/lib/apt/lists/*

# Unprivileged by default. A gateway that can write to plant equipment is not a
# thing to run as root; the discovery sweep is the one feature that wants extra
# capability, and it asks for CAP_NET_RAW explicitly rather than running as root.
RUN useradd --system --create-home --shell /usr/sbin/nologin otgate

COPY --from=build /opt/otgate /opt/otgate
ENV PATH="/opt/otgate/bin:${PATH}"

USER otgate
WORKDIR /home/otgate

# ---------------------------------------------------------------------------
# Per-component images
# ---------------------------------------------------------------------------
FROM runtime-base AS core
ENTRYPOINT ["otgate-core"]

FROM runtime-base AS connector
ENTRYPOINT ["otgate-connector"]

FROM runtime-base AS relay
ENTRYPOINT ["otgate-relay"]

FROM runtime-base AS server
EXPOSE 4841
ENTRYPOINT ["otgate-server"]

FROM runtime-base AS webapi
EXPOSE 8080
ENTRYPOINT ["otgate-webapi"]

FROM runtime-base AS cli
ENTRYPOINT ["otgate"]
