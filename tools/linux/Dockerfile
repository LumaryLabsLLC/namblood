# The Linux build environment: Ubuntu 24.04 (glibc 2.39), so the app runs there and on
# anything newer. tools/build_linux.sh builds the image and runs the build in it. wgpu-native
# (v29, static) is put in the build context's wgpu/ folder from its release zip.
FROM ubuntu:24.04
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      clang-19 lld-19 make cmake git pkg-config ca-certificates file zip xz-utils \
      libwayland-dev libxkbcommon-dev libxkbcommon-x11-dev libxcb1-dev libxcb-xkb-dev libxcb-randr0-dev libx11-dev libxtst-dev \
      libfreetype-dev libharfbuzz-dev libfontconfig-dev libvulkan-dev libdbus-1-dev \
      libasound2-dev libcurl4-openssl-dev libsecret-1-dev libjpeg-turbo8-dev libpng-dev libssl-dev \
 && rm -rf /var/lib/apt/lists/* \
 && ln -s /usr/bin/clang-19 /usr/local/bin/clang && ln -s /usr/bin/clang++-19 /usr/local/bin/clang++ \
 && ln -s /usr/bin/ld.lld-19 /usr/local/bin/ld.lld && ln -s /usr/bin/lld-19 /usr/local/bin/lld
# Only the static library, so the app needs no libwgpu_native.so beside it.
COPY wgpu/include/webgpu /usr/local/include/webgpu
COPY wgpu/lib/libwgpu_native.a /usr/local/lib/libwgpu_native.a
