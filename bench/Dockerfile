FROM debian:bookworm-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends g++ cmake make python3 libssl-dev openssl \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt *.cpp *.h ./
RUN cmake -S . -B /build -DBUILD_TESTING=OFF -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_CXX_FLAGS_RELWITHDEBINFO='-O2 -g -DNDEBUG -fno-omit-frame-pointer' && cmake --build /build -j2

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends nginx-light wrk linux-perf strace python3 libssl3 ca-certificates \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /build/proxy /usr/local/bin/proxy
COPY bench /bench
WORKDIR /bench
ENTRYPOINT ["python3", "/bench/run.py"]
