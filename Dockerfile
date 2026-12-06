FROM debian:bookworm-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends g++ cmake make python3 libssl-dev openssl \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt *.cpp *.h ./
COPY tests ./tests
COPY tools ./tools
RUN cmake -S . -B /build -DCMAKE_BUILD_TYPE=Release && cmake --build /build -j2

FROM build AS test
RUN ctest --test-dir /build --output-on-failure

FROM build AS sanitize-test
RUN ctest --test-dir /build --output-on-failure \
    && cmake -S . -B /build-sanitize -DCMAKE_BUILD_TYPE=Debug -DTCP_LB_ENABLE_SANITIZERS=ON \
    && cmake --build /build-sanitize -j2 \
    && ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
       ctest --test-dir /build-sanitize --output-on-failure

FROM python:3.12-slim-bookworm AS backend
WORKDIR /app
COPY tools/backend.py ./backend.py
USER 10001:10001
EXPOSE 8081
ENTRYPOINT ["python3", "/app/backend.py", "--bind", "0.0.0.0", "--port", "8081"]

FROM debian:bookworm-slim AS runtime
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates curl libssl3 \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /build/proxy /usr/local/bin/proxy
USER 10001:10001
EXPOSE 8080 9090
HEALTHCHECK --interval=5s --timeout=2s --start-period=5s --retries=3 \
    CMD curl -fsS http://127.0.0.1:9090/healthz || exit 1
ENTRYPOINT ["/usr/local/bin/proxy"]
CMD ["--bind", "0.0.0.0", "--metrics-bind", "0.0.0.0"]
