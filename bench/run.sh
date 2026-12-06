#!/usr/bin/env bash
set -euo pipefail
if (( $# < 2 )); then
  echo 'usage: bash bench/run.sh LABEL IMAGE [run.py arguments]' >&2
  exit 2
fi
label=$1
image=$2
shift 2
if [[ ! "$label" =~ ^[a-z0-9][a-z0-9_.-]*$ ]]; then
  echo 'label must be a lowercase filename/container-name component' >&2
  exit 2
fi
repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
program=${BENCH_PROGRAM:-run.py}
if [[ "$program" != run.py && "$program" != fairness.py ]]; then
  echo "BENCH_PROGRAM must be run.py or fairness.py" >&2
  exit 2
fi
command=(docker run --rm --entrypoint python3 --name "tcp-lb-bench-$label"
  --cpus "${BENCH_CPUS:-4}" --memory "${BENCH_MEMORY:-1536m}" --pids-limit 512
  --cpuset-cpus "${BENCH_CPUSET:-0-3}"
  --ulimit nofile=131072:131072
  --sysctl net.core.somaxconn=32768
  --sysctl 'net.ipv4.ip_local_port_range=10240 65535')
for argument in "$@"; do
  if [[ "$argument" == --profile ]]; then
    command+=(--cap-add PERFMON --security-opt seccomp=unconfined)
  fi
done
if [[ -n "${BENCH_BASELINE_BINARY:-}" ]]; then
  command+=(-v "$BENCH_BASELINE_BINARY:/baseline/proxy:ro")
fi
command+=(-v "$repo_root/bench:/bench:ro" -v "$repo_root/bench/results:/results"
  "$image" "/bench/$program" --output "/results/$label" "$@")
"${command[@]}"
