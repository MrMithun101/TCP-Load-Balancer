FROM ubuntu:22.04

RUN apt-get update && apt-get install -y \
    g++ \
    cmake \
    netcat-openbsd \
    python3 \
    nginx \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app

COPY . .

RUN cmake -B build && cmake --build build

# Use our nginx config (listens on 9091, 9092, 9093)
COPY nginx.conf /etc/nginx/nginx.conf

EXPOSE 8080

# Start nginx backends, then run the proxy
CMD nginx && ./build/proxy