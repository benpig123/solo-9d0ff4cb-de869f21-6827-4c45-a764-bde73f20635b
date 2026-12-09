# Water-hammer service: dependency-free C++17 solver + HTTP server.
# Multi-stage build; the runtime image only carries a statically linked binary.

FROM gcc:12-bookworm AS builder
WORKDIR /build

# The solver core, JSON toolkit, HTTP server, CLI, tests and C link check.
COPY cpp/ ./cpp/

# Build all targets and run the 79 native acceptance checks at image build time.
RUN make -C cpp clean all && make -C cpp test

# Produce a fully static server (no runtime shared-library dependencies).
RUN make -C cpp static

FROM debian:bookworm-slim
WORKDIR /app

COPY --from=builder /build/cpp/water-hammer-server /app/water-hammer-server
RUN chmod 0755 /app/water-hammer-server

EXPOSE 8000

# The binary implements its own liveness probe (no curl/python needed in image).
HEALTHCHECK --interval=10s --timeout=3s --retries=5 --start-period=5s \
    CMD ["/app/water-hammer-server", "--healthcheck"]

CMD ["/app/water-hammer-server"]
