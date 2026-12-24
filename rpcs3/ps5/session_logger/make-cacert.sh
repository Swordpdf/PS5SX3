#!/usr/bin/env bash
# RPCS3-PS5 (m80): makes lg_cacert.pem, the CA list the session logger checks its relay against: Mozilla's list (from NSS)
# as Debian and Ubuntu ship it in the ca-certificates package (/etc/ssl/certs/ca-certificates.crt), with nothing added.
#
#   rpcs3/ps5/session_logger/make-cacert.sh [bundle]
#
# Copyright (C) 2026 swordpdf
# SPDX-License-Identifier: GPL-2.0-only

set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")"
src=${1:-/etc/ssl/certs/ca-certificates.crt}
version=$(dpkg-query -W -f='${Version}' ca-certificates 2>/dev/null || echo unknown)
count=$(grep -c 'BEGIN CERTIFICATE' "$src")
{
	echo "# Mozilla's CA certificates (from NSS) as in the ca-certificates package $version, $count certificates."
	echo "# Made by make-cacert.sh on $(date -u +%Y-%m-%d). Licence of the list: MPL-2.0."
	cat "$src"
} > lg_cacert.pem
echo "lg_cacert.pem: $count certificates"
