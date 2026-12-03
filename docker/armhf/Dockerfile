FROM debian:trixie

RUN dpkg --add-architecture armhf \
    && apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
       ca-certificates git cmake make g++-arm-linux-gnueabihf libc6-dev-armhf-cross \
       zlib1g-dev:armhf libgles-dev:armhf libsdl2-dev:armhf \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
