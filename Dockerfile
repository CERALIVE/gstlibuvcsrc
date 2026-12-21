# Multi-architecture support (driven by buildx --platform; CI builds amd64 + arm64)
ARG TARGETARCH

# Base pinned to a digest (not the mutable :latest / floating :trixie tag) so the
# build is reproducible and verifiable offline. Refresh via:
#   docker buildx imagetools inspect debian:trixie-slim   (use the index Digest)
ARG BUILD_BASE=debian:trixie-slim@sha256:d7e12182ce18b85b93007c1dedf31f2d29e01ccf3182cc4017c709b6259bc132
FROM ${BUILD_BASE} AS build

ARG BUILD_SUITE=trixie
COPY scripts/check-build-suite.sh /usr/local/bin/check-build-suite
RUN bash /usr/local/bin/check-build-suite "${BUILD_SUITE}"

# Set the working directory inside the container
WORKDIR /app

# Install essential build tools, GStreamer dependencies, and libusb
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y \
	build-essential \
	cmake \
	git \
	meson \
	ninja-build \
	pkg-config \
	libgstreamer1.0-dev \
	libgstreamer-plugins-base1.0-dev \
	libjpeg-dev \
	libusb-1.0-0 \
	libusb-1.0-0-dev

COPY . /app
RUN bash scripts/build-libuvc.sh \
		--prefix=/usr/local \
		--src-dir=/app/libuvc-build \
		--ldconfig

# Build and install libuvch264src
WORKDIR /app
RUN meson setup build ./libuvch264src/
WORKDIR /app/build
RUN meson compile
RUN meson install --no-rebuild

# Stage the runtime payload — only the plugin .so + libuvc.so* — under /out,
# mirroring the on-device /usr layout. cp -a preserves the libuvc.so symlink
# chain; the libuvc.a/.pc are build-only and excluded. TARGETARCH is a
# buildx-predefined arg, re-declared here so the RUN can read it.
ARG TARGETARCH
RUN GNUARCH=$(case "${TARGETARCH}" in \
	"arm64") echo "aarch64-linux-gnu" ;; \
	"amd64") echo "x86_64-linux-gnu" ;; \
	*) echo "Unsupported architecture: '${TARGETARCH}' (expected arm64 or amd64)" >&2; exit 1 ;; \
	esac) && \
	mkdir -p /out/usr/lib/${GNUARCH}/gstreamer-1.0 && \
	cp -a /usr/local/lib/*/gstreamer-1.0/libgstlibuvch264src.so /out/usr/lib/${GNUARCH}/gstreamer-1.0/ && \
	cp -a /usr/local/lib/libuvc.so* /out/usr/lib/${GNUARCH}/

# Runtime stage MUST stay `FROM scratch`. The release workflow exports this final
# stage wholesale (`buildx --output type=local,dest=build` → `scripts/build-deb.sh`).
# A distro stage here exported the entire distro /usr, producing a ~56 MB .deb
# that dpkg-file-conflicts with coreutils/libc on install. GStreamer/libusb/libjpeg
# are runtime deps from the target system (see package Depends), not bundled.
FROM scratch AS runtime
COPY --from=build /out/ /
