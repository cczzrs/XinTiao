#!/bin/zsh
set -euo pipefail

script_dir="${0:A:h}"
cert_dir="$script_dir/certs"
config_file="$script_dir/openssl-device.cnf"
public_ca="$script_dir/xintiao_device_ca.pem"
firmware_header="$script_dir/../src/device_tls_credentials.h"

mkdir -p "$cert_dir"

openssl req -x509 -newkey rsa:2048 -nodes -sha256 -days 3650 \
    -keyout "$cert_dir/device_ca.key" \
    -out "$cert_dir/device_ca.pem" \
    -config "$config_file" \
    -subj "/CN=XINTIAO Development CA/O=XINTIAO Development" \
    -extensions v3_ca

openssl req -newkey rsa:2048 -nodes -sha256 \
    -keyout "$cert_dir/device_server.key" \
    -out "$cert_dir/device_server.csr" \
    -config "$config_file"

openssl x509 -req -sha256 -days 825 \
    -in "$cert_dir/device_server.csr" \
    -CA "$cert_dir/device_ca.pem" \
    -CAkey "$cert_dir/device_ca.key" \
    -CAcreateserial \
    -out "$cert_dir/device_server.pem" \
    -extfile "$config_file" \
    -extensions server_ext

openssl verify -CAfile "$cert_dir/device_ca.pem" "$cert_dir/device_server.pem"
cp "$cert_dir/device_ca.pem" "$public_ca"
python3 "$script_dir/pem_to_device_header.py" \
    "$cert_dir/device_server.pem" \
    "$cert_dir/device_server.key" \
    "$firmware_header"

chmod 600 "$cert_dir/device_ca.key" "$cert_dir/device_server.key"

print "XINTIAO device TLS credentials generated."
print "Install this CA on the phone if desired: $public_ca"
print "Firmware credentials header: $firmware_header"
print "Certificate names: xintiao.local and 192.168.4.1"

