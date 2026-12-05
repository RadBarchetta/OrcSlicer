FROM ubuntu:24.04 AS system
ENV LANG=C.UTF-8 SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    ca-certificates curl sudo

FROM system AS build
WORKDIR /src
COPY build_linux.sh ./
COPY scripts/linux.d/debian scripts/linux.d/debian
RUN sed -i 's/\r$//' scripts/linux.d/debian \
    && DEBIAN_FRONTEND=noninteractive bash build_linux.sh -u
COPY . .
ARG BUILD_JOBS=2
ARG DEPS_BUILD_JOBS=3
RUN sed -i 's/\r$//' scripts/linux.d/debian src/dev-utils/platform/unix/*.sh.in \
    && find deps -type f -name '*.patch' -exec sed -i 's/\r$//' {} +
RUN --mount=type=cache,id=orc-slicer-253-deps,target=/src/deps/build,sharing=locked \
    --mount=type=cache,id=orc-slicer-app-clang,target=/src/build,sharing=locked \
    bash build_linux.sh -dr -j "${DEPS_BUILD_JOBS}" \
    && bash build_linux.sh -srlL -j "${BUILD_JOBS}" \
    && cp -a build/package /package && cp LICENSE.txt /package/

FROM system AS desktop
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    dbus-x11 fonts-dejavu-core gstreamer1.0-gtk3 gstreamer1.0-libav gstreamer1.0-plugins-bad \
    gstreamer1.0-plugins-good libcurl4t64 libegl1 libgl1 libgl1-mesa-dri libglu1-mesa \
    libgstreamerd-3-0 libmspack0t64 libopengl0 libsecret-1-0 libspnav0 libwebkit2gtk-4.1-0 \
    novnc openbox tini websockify x11vnc xauth xserver-xorg-core xvfb \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --create-home --shell /bin/bash slicer \
    && mkdir -p /projects && chown slicer:slicer /projects
COPY --from=build --chown=slicer:slicer /package/ /opt/orc-slicer/
COPY scripts/docker/start.sh /usr/local/bin/orc-desktop
ENV HOME=/home/slicer LIBGL_ALWAYS_SOFTWARE=1 GDK_BACKEND=x11
USER slicer
WORKDIR /projects
EXPOSE 6080
ENTRYPOINT ["/usr/bin/tini", "--", "bash", "/usr/local/bin/orc-desktop"]
