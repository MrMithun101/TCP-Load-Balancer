#!/usr/bin/env bash
set -euo pipefail
# Local development only. Never overwrite an existing key or certificate.
umask 077
destination="${1:-out/certs}"
mkdir -p "$destination"
if [[ -e "$destination/server.key" || -e "$destination/server.crt" ]]; then
  echo "Refusing to overwrite server.key or server.crt in $destination" >&2
  exit 1
fi
temporary="$(mktemp -d "$destination/.cert.XXXXXX")"
trap 'rm -rf "$temporary"' EXIT
openssl req -x509 -newkey rsa:2048 -sha256 -nodes -days 7 \
  -keyout "$temporary/server.key" -out "$temporary/server.crt" \
  -subj '/CN=localhost' \
  -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1,IP:::1' \
  -addext 'basicConstraints=critical,CA:FALSE' \
  -addext 'keyUsage=critical,digitalSignature,keyEncipherment' \
  -addext 'extendedKeyUsage=serverAuth'
chmod 600 "$temporary/server.key"
chmod 644 "$temporary/server.crt"
# Hard links fail if another invocation created either destination concurrently.
ln "$temporary/server.key" "$destination/server.key"
ln "$temporary/server.crt" "$destination/server.crt"
echo "Created $destination/server.crt and $destination/server.key (valid for 7 days)."
