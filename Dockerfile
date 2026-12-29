FROM debian:trixie AS build
ARG VERSION=0.1.0
RUN apt-get update \
 && apt-get install -y --no-install-recommends g++ cmake ninja-build libboost1.88-dev libboost-json1.88-dev \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCADICONT_VERSION=${VERSION} -DCADICONT_TESTS=OFF -DBoost_USE_STATIC_LIBS=ON \
 && cmake --build /build --target cadicont \
 && strip /build/cadicont \
 && mkdir -p /out/data && cp /build/cadicont /out/cadicont

FROM debian:trixie-slim
COPY --from=build /out/cadicont /usr/local/bin/cadicont
COPY --from=build --chown=65532:65532 /out/data /data
USER 65532:65532
ENV CADICONT_ADDR=:7070 CADICONT_DATA=/data
VOLUME /data
EXPOSE 7070
HEALTHCHECK --interval=10s --timeout=3s --start-period=5s --retries=3 CMD ["/usr/local/bin/cadicont", "-healthcheck"]
ENTRYPOINT ["/usr/local/bin/cadicont"]
