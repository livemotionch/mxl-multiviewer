# syntax=docker/dockerfile:1
# Pins: IMPLEMENTATION_PLAN.md. MXL_REF is the single MXL pin.
# The build stage has the CUDA toolkit so the published binary contains the GPU
# compositor. libcudart is linked statically. The runtime stage does not ship a
# driver: on a GPU host, the NVIDIA container toolkit injects libcuda when the
# container is started with `--gpus all` (or a Kubernetes nvidia runtime).
# Without that device, MV_BACKEND=auto stays on the CPU path and the process still starts.

# This ARG must precede the first FROM. An ARG placed after the webui stage is
# scoped to that stage, and BuildKit then expands the next FROM to a blank name.
ARG CUDA_IMAGE=nvidia/cuda:12.8.2-devel-ubuntu24.04
# The built-in MediaMTX of the WebRTC preview (own mode) is the official image's static binary (MIT).
ARG MEDIAMTX_VERSION=1.20.1

FROM bluenviron/mediamtx:${MEDIAMTX_VERSION} AS mediamtx

FROM node:22-bookworm AS webui
WORKDIR /web
COPY web/package.json web/package-lock.json ./
RUN npm ci --no-fund --no-audit
COPY web/ ./
RUN npm run build

FROM ${CUDA_IMAGE} AS build
ARG MXL_REF=218ddaa0a08c12ffe75fc475ae65aa3d9eef16d7
ARG NMOS_CPP_REF=fe303849527394b03bdedc8f161f377fe458bb62

RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        build-essential cmake ninja-build git pkg-config curl zip unzip tar ca-certificates \
        bison flex autoconf automake libtool \
        libboost-system-dev libboost-thread-dev libboost-chrono-dev \
        libboost-date-time-dev libboost-regex-dev libboost-random-dev \
        libboost-filesystem-dev libcpprest-dev nlohmann-json3-dev \
        libssl-dev uuid-dev libavahi-compat-libdnssd-dev tzdata \
        libcurl4-openssl-dev libwebp-dev \
        libavcodec-dev libavformat-dev libavutil-dev \
    && rm -rf /var/lib/apt/lists/*

RUN git clone --depth 1 https://github.com/microsoft/vcpkg /opt/vcpkg \
    && /opt/vcpkg/bootstrap-vcpkg.sh -disableMetrics
ENV VCPKG_ROOT=/opt/vcpkg

RUN git init /tmp/mxl \
    && git -C /tmp/mxl remote add origin https://github.com/dmf-mxl/mxl.git \
    && git -C /tmp/mxl fetch --depth 1 origin "${MXL_REF}" \
    && git -C /tmp/mxl checkout FETCH_HEAD
COPY docker/mxl-vcpkg.json /tmp/mxl-manifest/vcpkg.json
RUN BASELINE="$(git -C /opt/vcpkg rev-parse HEAD)" \
    && sed -i "1a\\  \"builtin-baseline\": \"${BASELINE}\"," /tmp/mxl-manifest/vcpkg.json
RUN cmake -S /tmp/mxl -B /tmp/mxl/build -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE=/opt/vcpkg/scripts/buildsystems/vcpkg.cmake \
        -DVCPKG_MANIFEST_DIR=/tmp/mxl-manifest \
        -DCMAKE_BUILD_TYPE=Release \
        -DBUILD_TESTS=OFF -DBUILD_TOOLS=OFF -DBUILD_UTILS=OFF -DBUILD_DOCS=OFF \
        -DMXL_ENABLE_FABRICS_OFI=OFF \
        -DCMAKE_INSTALL_PREFIX=/opt/mxl \
    && cmake --build /tmp/mxl/build -j"$(nproc)" \
    && cmake --install /tmp/mxl/build

RUN git init /opt/nmos-cpp \
    && git -C /opt/nmos-cpp remote add origin https://github.com/sony/nmos-cpp.git \
    && git -C /opt/nmos-cpp fetch --depth 1 origin "${NMOS_CPP_REF}" \
    && git -C /opt/nmos-cpp checkout FETCH_HEAD

# Livemotion: libmxl-gpu (GPU copies of MXL flows, MV_GPU_FLOWS). No link dependencies of its own:
# it loads libmxl and libcuda at run time.
ARG MXL_GPU_REF=v0.1.0
RUN git clone --depth 1 --branch "${MXL_GPU_REF}" https://github.com/livemotionch/mxl-gpu.git /tmp/mxl-gpu \
    && cmake -S /tmp/mxl-gpu -B /tmp/mxl-gpu/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DMXL_GPU_BUILD_AGENT=OFF -DMXL_GPU_BUILD_TESTS=OFF -DCMAKE_INSTALL_PREFIX=/opt/mxl-gpu \
    && cmake --build /tmp/mxl-gpu/build \
    && cmake --install /tmp/mxl-gpu/build

COPY . /src
COPY --from=webui /web/dist /src/web/dist
# UNIT_TESTS=0 skips the unit tests (Livemotion's image builds: build and a smoke test only).
ARG UNIT_TESTS=1
RUN cmake -S /src -B /src/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_PREFIX_PATH="/opt/mxl;/opt/mxl-gpu;/tmp/mxl/build/vcpkg_installed/x64-linux" \
        -DMV_WITH_NMOS=ON -DNMOS_CPP_DIR=/opt/nmos-cpp/Development \
    && cmake --build /src/build -j"$(nproc)" \
    && if [ "${UNIT_TESTS}" = 1 ]; then /src/build/unit-tests; fi

FROM ubuntu:24.04 AS runtime
ARG MXL_REF=218ddaa0a08c12ffe75fc475ae65aa3d9eef16d7
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        ca-certificates curl \
        libcpprest2.10 libboost-chrono1.83.0t64 libboost-thread1.83.0 \
        libssl3t64 libavahi-compat-libdnssd1 tzdata \
        libcurl4t64 libwebp7 libwebpdemux2 \
        libavcodec60 libavformat60 libavutil58 \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /opt/mxl/lib/ /usr/local/lib/
COPY --from=build /tmp/mxl/build/vcpkg_installed/x64-linux/lib/ /usr/local/lib/
# The library under its SONAME only (it loads libmxl and libcuda at run time).
COPY --from=build /opt/mxl-gpu/lib/libmxl-gpu.so.0 /usr/local/lib/libmxl-gpu.so.0
COPY --from=build /src/build/mxl-multiviewer /usr/local/bin/mxl-multiviewer
COPY --from=build /src/build/mxl-mv-writer /usr/local/bin/mxl-mv-writer
COPY --from=build /src/build/mxl-mv-sample /usr/local/bin/mxl-mv-sample
COPY --from=build /src/build/mxl-mv-compare /usr/local/bin/mxl-mv-compare
COPY --from=build /src/build/mxl-mv-cuda-alarm-check /usr/local/bin/mxl-mv-cuda-alarm-check
COPY tests/integration/fake_registry.py /usr/local/share/mxl-multiviewer/fake_registry.py
COPY --from=mediamtx /mediamtx /usr/local/bin/mediamtx
COPY --from=mediamtx /LICENSE /usr/share/doc/mediamtx/LICENSE
LABEL io.dmf.mxl.revision="${MXL_REF}"
RUN ldconfig \
    && if ! getent passwd 1000 >/dev/null; then \
         useradd --uid 1000 --no-create-home --shell /usr/sbin/nologin mxl; \
       fi
USER 1000:1000
# NVENC (WebRTC preview) needs the driver's video libraries next to CUDA.
ENV NVIDIA_DRIVER_CAPABILITIES=compute,video,utility
# Web, NMOS; the built-in MediaMTX (MV_PREVIEW_MODE=webrtc, own mode): WHEP, HLS, ICE.
EXPOSE 8110 3262 3263 8789 8788 8389/tcp 8389/udp
ENTRYPOINT ["/usr/local/bin/mxl-multiviewer"]
