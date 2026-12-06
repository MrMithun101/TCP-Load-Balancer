#!/usr/bin/env bash
# Invoked as root by the checksum-verified SSM/bootstrap deployer.
set -euo pipefail
source /etc/tcp-lb.env
release_dir=$(cd "$(dirname "$0")/.." && pwd)
cd "$release_dir"
if [[ "$ROLE" == backend ]]; then
    docker build --target backend -t "tcp-lb-backend:$RELEASE_SHA" .
    docker rm -f tcp-lb-backend 2>/dev/null || true
    docker run -d --name tcp-lb-backend --restart unless-stopped --init \
        --read-only --cap-drop ALL --security-opt no-new-privileges \
        -p 8081:8081 -e "BACKEND_ID=$BACKEND_ID" \
        --log-driver awslogs --log-opt "awslogs-region=$AWS_REGION" \
        --log-opt "awslogs-group=$LOG_GROUP" --log-opt "awslogs-stream=$BACKEND_ID" \
        "tcp-lb-backend:$RELEASE_SHA"
    for attempt in $(seq 1 30); do
        if curl -fsS http://127.0.0.1:8081/; then exit 0; fi
        sleep 1
    done
    exit 1
fi
export LB_BACKENDS AWS_REGION LOG_GROUP RELEASE_SHA
docker build --target runtime -t "tcp-lb-proxy:$RELEASE_SHA" .
docker compose -f deploy/compose.aws.yaml up -d --no-build
for attempt in $(seq 1 120); do
    if curl -fsS http://127.0.0.1:9090/readyz; then
        ln -sfn "$release_dir" /opt/tcp-lb/current
        exit 0
    fi
    sleep 1
done
echo 'Proxy has no healthy backend after deployment' >&2
exit 1
