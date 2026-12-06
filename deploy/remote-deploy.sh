#!/usr/bin/env bash
set -euo pipefail
source /etc/tcp-lb.env
key=${1:?release object key required}
sha=${2:?sha256 required}
[[ "$sha" =~ ^[a-f0-9]{64}$ && "$key" == "releases/$sha.tgz" ]] || exit 2
exec 9>/var/lock/tcp-lb-deploy.lock
flock -w 900 9
archive=$(mktemp /tmp/tcp-lb-release.XXXXXX.tgz)
trap 'rm -f "$archive"' EXIT
aws s3 cp "s3://$RELEASE_BUCKET/$key" "$archive" --region "$AWS_REGION"
printf '%s  %s\n' "$sha" "$archive" | sha256sum -c -
release_dir="/opt/tcp-lb/releases/$sha"
mkdir -p "$release_dir"
tar -xzf "$archive" -C "$release_dir" --no-same-owner
export RELEASE_SHA="$sha"
bash "$release_dir/deploy/install.sh"
