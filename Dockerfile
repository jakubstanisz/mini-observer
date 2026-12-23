# syntax=docker/dockerfile:1
FROM ubuntu:24.04 AS builder
RUN apt-get update \
 && apt-get install -y --no-install-recommends build-essential ca-certificates cmake git libsimdjson-dev libzstd-dev \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY cmake cmake
COPY patches patches
COPY src src
COPY tools tools
COPY web web
RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DMOBS_BUILD_TESTS=OFF \
 && cmake --build build --parallel --target miniobserver loadgen

FROM ubuntu:24.04
RUN apt-get update \
 && apt-get install -y --no-install-recommends libsimdjson-dev libzstd1 \
 && rm -rf /var/lib/apt/lists/* \
 && useradd --system --no-create-home miniobserver \
 && install -d -o miniobserver /data
COPY --from=builder /src/build/miniobserver /src/build/loadgen /usr/local/bin/
USER miniobserver
VOLUME /data
EXPOSE 8088 8089
# The token comes from MINIOBSERVER_TOKEN.
ENTRYPOINT ["miniobserver"]
CMD ["serve", "--data", "/data", "--bind", "0.0.0.0"]
