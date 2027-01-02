# syntax=docker/dockerfile:1
#
# The vnet relay as a small container: one static binary, nothing else.
#
#   docker build -t vnet-relay relay/
#   docker run --rm -p 7777:7777/udp -p 8080:8080 vnet-relay
#
# Native clients use UDP port 7777; browsers connect to ws://HOST:8080/vnet
# (put TLS in front for wss://, see relay/README.md). Flags and VNET_RELAY_*
# environment variables are described there too, e.g.
#   docker run ... -e VNET_RELAY_MAX_MEMBERS=4 vnet-relay
#
# WebTransport (HTTP/3 over UDP, off unless -wt is given) needs a certificate
# the image does not contain: mount one, or use -dev-cert for local trials:
#   docker run --rm -p 7777:7777/udp -p 8080:8080 -p 4433:4433/udp \
#       -v /etc/letsencrypt/live/relay.example.org:/certs:ro vnet-relay \
#       -wt :4433 -wt-cert /certs/fullchain.pem -wt-key /certs/privkey.pem
#
# A ban list (-ban-file, see relay/README.md) is read again when it changes:
# mount its directory, as a mounted single file does not follow a rename:
#   docker run ... -v /etc/vnet-relay:/etc/vnet-relay:ro vnet-relay \
#       -ban-file /etc/vnet-relay/banned

FROM golang:1.24-alpine AS build
WORKDIR /src
# go.mod replaces quic-go with the patched copy in third_party/, which must be
# there before the modules are downloaded.
COPY go.mod go.sum ./
COPY third_party ./third_party
RUN go mod download
COPY . .
RUN CGO_ENABLED=0 go build -trimpath -ldflags="-s -w" -o /out/vnet-relay ./cmd/vnet-relay

FROM scratch
COPY --from=build /out/vnet-relay /vnet-relay
EXPOSE 7777/udp 8080/tcp 4433/udp 3478/udp
USER 65534:65534
ENTRYPOINT ["/vnet-relay"]
