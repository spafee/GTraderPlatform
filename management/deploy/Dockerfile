FROM node:24-bookworm-slim AS ui
WORKDIR /ui
COPY web/package.json web/package-lock.json ./
RUN npm ci
COPY web/ .
RUN npm run build

FROM golang:1.26-bookworm AS build
WORKDIR /src
COPY server/go.mod server/go.sum ./
RUN go mod download
COPY server/ .
RUN CGO_ENABLED=0 go build -trimpath -ldflags='-s -w' -o /manager .

FROM gcr.io/distroless/static-debian12:nonroot
WORKDIR /app/server
COPY --from=build /manager /app/server/manager
COPY --from=ui /ui/dist/ /app/web/dist/
USER 65532:65532
ENTRYPOINT ["/app/server/manager"]
