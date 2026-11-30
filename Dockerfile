FROM golang:1.22-alpine AS build
ARG VERSION=0.1.0
WORKDIR /src
COPY go.mod ./
COPY . .
RUN CGO_ENABLED=0 go build -trimpath -ldflags "-s -w -X main.version=${VERSION}" -o /out/cadicont ./cmd/cadicont \
 && mkdir -p /out/data

FROM scratch
COPY --from=build /out/cadicont /cadicont
COPY --from=build --chown=65532:65532 /out/data /data
USER 65532:65532
ENV CADICONT_ADDR=:7070 CADICONT_DATA=/data
VOLUME /data
EXPOSE 7070
HEALTHCHECK --interval=10s --timeout=3s --start-period=5s --retries=3 CMD ["/cadicont", "-healthcheck"]
ENTRYPOINT ["/cadicont"]
