#!/bin/bash
set -ex
export DEBIAN_FRONTEND=noninteractive
sudo apt-get update
sudo -E apt-get install -y --no-install-recommends build-essential cmake ninja-build git pkg-config curl zip unzip tar ca-certificates \
  bison flex autoconf automake libtool nlohmann-json3-dev libssl-dev uuid-dev tzdata libcurl4-openssl-dev libwebp-dev \
  libavcodec-dev libavformat-dev libavutil-dev ffmpeg python3-pip python3-venv python3-gi gir1.2-gstreamer-1.0 gir1.2-gst-plugins-bad-1.0 gir1.2-gst-plugins-base-1.0 \
  gstreamer1.0-tools gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly gstreamer1.0-nice gstreamer1.0-libav \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev sysstat linux-tools-common nodejs npm fonts-dejavu-core
curl -fsSL -o /tmp/chrome.deb https://dl.google.com/linux/direct/google-chrome-stable_current_amd64.deb
sudo -E apt-get install -y /tmp/chrome.deb
[ -d /opt/vcpkg ] || sudo git clone --depth 1 https://github.com/microsoft/vcpkg /opt/vcpkg
sudo chown -R ubuntu /opt/vcpkg; /opt/vcpkg/bootstrap-vcpkg.sh -disableMetrics
export VCPKG_ROOT=/opt/vcpkg
MXL_REF=218ddaa0a08c12ffe75fc475ae65aa3d9eef16d7
rm -rf ~/mxl; git init ~/mxl; git -C ~/mxl remote add origin https://github.com/dmf-mxl/mxl.git
git -C ~/mxl fetch --depth 1 origin $MXL_REF; git -C ~/mxl checkout FETCH_HEAD
mkdir -p ~/mxl-manifest; cp ~/mxl-vcpkg.json ~/mxl-manifest/vcpkg.json
BASELINE="$(git -C /opt/vcpkg rev-parse HEAD)"; sed -i "1a\\  \"builtin-baseline\": \"${BASELINE}\"," ~/mxl-manifest/vcpkg.json
cmake -S ~/mxl -B ~/mxl/build -G Ninja -DCMAKE_TOOLCHAIN_FILE=/opt/vcpkg/scripts/buildsystems/vcpkg.cmake -DVCPKG_MANIFEST_DIR=$HOME/mxl-manifest \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=OFF -DBUILD_TOOLS=OFF -DBUILD_UTILS=OFF -DBUILD_DOCS=OFF -DMXL_ENABLE_FABRICS_OFI=OFF -DCMAKE_INSTALL_PREFIX=$HOME/mxl-install
cmake --build ~/mxl/build -j16
cmake --install ~/mxl/build
python3 -m venv ~/venv && ~/venv/bin/pip install -q playwright websockets numpy pillow
echo PROVISION_DONE
